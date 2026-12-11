#include "textures_dx12.h"

#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "dx12.h"
#include "imgui.h"
#include "log.h"
#include "perf.h"
#include "textures.h"

namespace cg::textures::dx12 {
namespace {

constexpr size_t kMaxBytes = size_t(64) << 20;
constexpr UINT64 kBatchBytes = UINT64(16) << 20;
// Images alive on the GPU, retired ones included.
constexpr uint32_t kImageBudget = kMaxTextures + 48;
constexpr int kSlots = 4;
constexpr int kMaxRefusalLogs = 8;
constexpr UINT64 kMinStaging = UINT64(1) << 20;
// Larger staging buffers (a whole atlas on create) are freed once their upload is done.
constexpr UINT64 kKeepStaging = UINT64(8) << 20;

// Same members and order as ImGui_ImplDX12_Texture in imgui_impl_dx12.cpp, allocated with IM_NEW, so the backend can
// free one at shutdown.
struct GpuTex {
    ID3D12Resource* res;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu;
};
static_assert(sizeof(GpuTex) == 3 * sizeof(uint64_t), "GpuTex must match ImGui_ImplDX12_Texture");
static_assert(IMGUI_VERSION_NUM == 19310, "check GpuTex member order against ImGui_ImplDX12_Texture");

struct Tex {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> pixels;
    bool dirty = true;
    // A copy into the image has been submitted, so it is in PIXEL_SHADER_RESOURCE and drawable.
    bool submitted = false;
    GpuTex gpu{};
};

struct Slot {
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Resource* staging = nullptr;
    uint8_t* map = nullptr;
    UINT64 capacity = 0;
    UINT64 fence = 0;
    std::vector<GpuTex> retired;
    std::vector<GpuTex> uiRetired;
    bool busy = false;
};

// Guards the table; Create/Update/Destroy may come from any thread.
std::mutex g_lock;
std::unordered_map<uint32_t, std::unique_ptr<Tex>> g_tex;
std::vector<GpuTex> g_retire;
uint32_t g_next = 1;
size_t g_bytes = 0;
std::atomic<int> g_refusals{0};

// Render thread only.
ID3D12Device* g_device = nullptr;
ID3D12CommandQueue* g_queue = nullptr;
ID3D12Fence* g_fence = nullptr;
UINT64 g_fenceValue = 0;
bool g_ready = false;
bool g_failed = false;
DXGI_FORMAT g_format = DXGI_FORMAT_R8G8B8A8_UNORM;
Slot g_slots[kSlots];
uint32_t g_images = 0;

std::vector<GpuTex> g_uiRetire;
std::vector<ImTextureData*> g_uiBatch;
bool g_uiUsed = false;
bool g_uiFailed = false;
bool g_uiBusyLogged = false;

template <class T>
void SafeRelease(T*& p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

uint32_t Refuse(const char* why, uint32_t w, uint32_t h)
{
    if (g_refusals.fetch_add(1) < kMaxRefusalLogs)
        Log("textures: refused %ux%u (%s)", w, h, why);
    return 0;
}

bool Fail(const char* why, HRESULT hr = S_OK)
{
    if (!g_failed)
        Log("textures: %s (0x%08lX); plugin images stay off until the device is recreated", why, (unsigned long)hr);
    g_failed = true;
    return false;
}

void UiFail(const char* why, HRESULT hr = S_OK)
{
    if (!g_uiFailed)
        Log("textures: ImGui texture pass off (%s, 0x%08lX); the backend uploads them and waits for the queue", why,
            (unsigned long)hr);
    g_uiFailed = true;
}

bool CopyRows(std::vector<uint8_t>& dst, uint32_t w, uint32_t h, const void* rgba, uint32_t stride)
{
    const size_t row = size_t(w) * 4;
    const size_t pitch = stride ? stride : row;
    if (pitch < row)
        return false;
    dst.resize(row * h);
    const auto* src = static_cast<const uint8_t*>(rgba);
    if (pitch == row) {
        memcpy(dst.data(), src, dst.size());
        return true;
    }
    for (uint32_t y = 0; y < h; ++y)
        memcpy(dst.data() + row * y, src + pitch * y, row);
    return true;
}

UINT Pitch(uint32_t w) { return (w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1); }

UINT64 UploadBytes(uint32_t w, uint32_t h)
{
    const UINT64 a = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    return (UINT64(Pitch(w)) * h + a - 1) & ~(a - 1);
}

void FreeGpu(GpuTex& g, bool plugin)
{
    if (g.cpu.ptr)
        cg::dx12::SrvFree(g.cpu);
    if (g.res) {
        g.res->Release();
        if (plugin)
            --g_images;
    }
    g = GpuTex{};
}

void FreeStaging(Slot& s)
{
    if (s.staging && s.map)
        s.staging->Unmap(0, nullptr);
    SafeRelease(s.staging);
    s.map = nullptr;
    s.capacity = 0;
}

bool Done(const Slot& s) { return g_fence->GetCompletedValue() >= s.fence; }

void Reclaim(Slot& s)
{
    for (GpuTex& g : s.retired)
        FreeGpu(g, true);
    s.retired.clear();
    for (GpuTex& g : s.uiRetired)
        FreeGpu(g, false);
    perf::texFreedTotal.fetch_add(s.uiRetired.size(), std::memory_order_relaxed);
    s.uiRetired.clear();
    if (s.capacity > kKeepStaging)
        FreeStaging(s);
    s.busy = false;
}

void ReclaimDone()
{
    if (!g_ready)
        return;
    for (Slot& s : g_slots)
        if (s.busy && Done(s))
            Reclaim(s);
}

Slot* FreeSlot()
{
    for (Slot& s : g_slots)
        if (!s.busy)
            return &s;
    return nullptr;
}

// Shared by plugin images and the ImGui texture pass.
bool Init(const Target& t)
{
    g_device = t.device;
    g_queue = t.queue;
    // Sampling an _SRGB image yields linear values, which is what a linear render target expects.
    g_format = t.linear ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    HRESULT hr = g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
    for (int i = 0; SUCCEEDED(hr) && i < kSlots; ++i) {
        Slot& s = g_slots[i];
        hr = g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc));
        if (SUCCEEDED(hr))
            hr = g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.alloc, nullptr, IID_PPV_ARGS(&s.list));
        if (SUCCEEDED(hr))
            hr = s.list->Close();
    }
    if (FAILED(hr)) {
        for (Slot& s : g_slots) {
            SafeRelease(s.list);
            SafeRelease(s.alloc);
        }
        SafeRelease(g_fence);
        Fail("upload setup", hr);
        UiFail("upload setup", hr);
        return false;
    }
    g_fenceValue = 0;
    g_ready = true;
    Log("textures: DX12 uploads ready (%s images)", g_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? "sRGB" : "UNORM");
    return true;
}

bool EnsureStaging(Slot& s, UINT64 need)
{
    if (s.capacity >= need)
        return true;
    FreeStaging(s);
    UINT64 size = kMinStaging;
    while (size < need)
        size *= 2;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&s.staging));
    if (SUCCEEDED(hr)) {
        const D3D12_RANGE none{0, 0};
        hr = s.staging->Map(0, &none, (void**)&s.map);
    }
    if (FAILED(hr)) {
        s.map = nullptr;
        SafeRelease(s.staging);
        Log("textures: staging buffer of %llu bytes refused (0x%08lX)", (unsigned long long)size, (unsigned long)hr);
        return false;
    }
    s.capacity = size;
    return true;
}

HRESULT CreateTexture(uint32_t w, uint32_t h, DXGI_FORMAT fmt, GpuTex& out, bool plugin)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    HRESULT hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&out.res));
    if (FAILED(hr)) {
        out.res = nullptr;
        return hr;
    }
    if (plugin)
        ++g_images;
    if (!cg::dx12::SrvAlloc(&out.cpu, &out.gpu, plugin))
        return E_OUTOFMEMORY;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = fmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    g_device->CreateShaderResourceView(out.res, &sd, out.cpu);
    return S_OK;
}

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    list->ResourceBarrier(1, &b);
}

// A fresh image is still in COPY_DEST; one that was drawn may be sampled by earlier overlay frames on this queue.
void RecordCopy(Slot& s, UINT64 offset, ID3D12Resource* res, DXGI_FORMAT fmt, UINT x, UINT y, UINT w, UINT h, bool fresh)
{
    if (!fresh)
        Barrier(s.list, res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = s.staging;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = offset;
    src.PlacedFootprint.Footprint.Format = fmt;
    src.PlacedFootprint.Footprint.Width = w;
    src.PlacedFootprint.Footprint.Height = h;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = Pitch(w);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = res;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    s.list->CopyTextureRegion(&dst, x, y, 0, &src, nullptr);
    Barrier(s.list, res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

HRESULT BeginList(Slot& s)
{
    HRESULT hr = s.alloc->Reset();
    if (SUCCEEDED(hr))
        hr = s.list->Reset(s.alloc, nullptr);
    return hr;
}

HRESULT Execute(Slot& s)
{
    HRESULT hr = s.list->Close();
    if (SUCCEEDED(hr)) {
        ID3D12CommandList* lists[] = {s.list};
        g_queue->ExecuteCommandLists(1, lists);
    }
    return hr;
}

// ---------------------------------------------------------------- ImGui textures

struct UiRect {
    int x, y, w, h;
};

UiRect UploadRect(const ImTextureData* tex)
{
    const UiRect full{0, 0, tex->Width, tex->Height};
    if (tex->Status == ImTextureStatus_WantCreate)
        return full;
    const ImTextureRect& u = tex->UpdateRect;
    if (u.w == 0 || u.h == 0 || u.x + u.w > tex->Width || u.y + u.h > tex->Height)
        return full;
    return {u.x, u.y, u.w, u.h};
}

// RGBA8 UNORM like the backend's.
GpuTex* CreateUiTex(ImTextureData* tex)
{
    GpuTex x{};
    const HRESULT hr = CreateTexture((uint32_t)tex->Width, (uint32_t)tex->Height, DXGI_FORMAT_R8G8B8A8_UNORM, x, false);
    if (FAILED(hr)) {
        FreeGpu(x, false);
        Log("textures: ImGui texture %dx%d not created here (0x%08lX); the backend tries", tex->Width, tex->Height,
            (unsigned long)hr);
        return nullptr;
    }
    GpuTex* out = IM_NEW(GpuTex)();
    *out = x;
    return out;
}

// Never sampled once ImGui asks for its destroy; the next fence of this pass covers every earlier frame that drew it.
void RetireUiTex(ImTextureData* tex)
{
    if (auto* x = static_cast<GpuTex*>(tex->BackendUserData)) {
        g_uiRetire.push_back(*x);
        IM_DELETE(x);
    }
    tex->SetTexID(ImTextureID_Invalid);
    tex->BackendUserData = nullptr;
    tex->SetStatus(ImTextureStatus_Destroyed);
}

void UndoCreates()
{
    for (ImTextureData* tex : g_uiBatch) {
        if (tex->Status != ImTextureStatus_WantCreate)
            continue;
        if (auto* x = static_cast<GpuTex*>(tex->BackendUserData)) {
            FreeGpu(*x, false);
            IM_DELETE(x);
        }
        tex->BackendUserData = nullptr;
        tex->SetTexID(ImTextureID_Invalid);
    }
}

} // namespace

uint32_t Create(uint32_t w, uint32_t h, const void* rgba, uint32_t stride)
{
    if (!rgba || w == 0 || h == 0 || w > kMaxSize || h > kMaxSize)
        return Refuse("size", w, h);
    auto x = std::make_unique<Tex>();
    x->w = w;
    x->h = h;
    if (!CopyRows(x->pixels, w, h, rgba, stride))
        return Refuse("stride", w, h);
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_tex.size() >= kMaxTextures)
        return Refuse("texture limit", w, h);
    if (g_bytes + x->pixels.size() > kMaxBytes)
        return Refuse("memory limit", w, h);
    while (g_next == 0 || g_tex.count(g_next))
        ++g_next;
    const uint32_t handle = g_next++;
    g_bytes += x->pixels.size();
    g_tex.emplace(handle, std::move(x));
    return handle;
}

uint8_t Update(uint32_t handle, const void* rgba, uint32_t stride)
{
    if (!rgba)
        return 0;
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_tex.find(handle);
    if (it == g_tex.end())
        return 0;
    Tex& x = *it->second;
    if (!CopyRows(x.pixels, x.w, x.h, rgba, stride))
        return 0;
    x.dirty = true;
    return 1;
}

void Destroy(uint32_t handle)
{
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_tex.find(handle);
    if (it == g_tex.end())
        return;
    Tex& x = *it->second;
    if (x.gpu.res || x.gpu.cpu.ptr)
        g_retire.push_back(x.gpu);
    g_bytes -= x.pixels.size();
    g_tex.erase(it);
}

uint64_t TexId(uint32_t handle)
{
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_tex.find(handle);
    if (it == g_tex.end() || !it->second->submitted)
        return 0;
    return it->second->gpu.gpu.ptr;
}

void Process(const Target& t)
{
    if (g_failed)
        return;
    ReclaimDone();

    std::lock_guard<std::mutex> lk(g_lock);
    bool work = !g_retire.empty();
    for (auto it = g_tex.begin(); !work && it != g_tex.end(); ++it)
        work = it->second->dirty;
    if (!work)
        return;
    if (!g_ready && !Init(t))
        return;
    Slot* slot = FreeSlot();
    if (!slot)
        return;

    std::vector<Tex*> batch;
    UINT64 total = 0;
    for (auto& [handle, x] : g_tex) {
        if (!x->dirty)
            continue;
        const UINT64 bytes = UploadBytes(x->w, x->h);
        if (!batch.empty() && total + bytes > kBatchBytes)
            break;
        if (!x->gpu.res) {
            if (g_images >= kImageBudget)
                continue;
            if (const HRESULT hr = CreateTexture(x->w, x->h, g_format, x->gpu, true); FAILED(hr)) {
                FreeGpu(x->gpu, true);
                Fail("image", hr);
                return;
            }
        }
        batch.push_back(x.get());
        total += bytes;
    }
    if (batch.empty() && g_retire.empty())
        return;
    HRESULT hr = S_OK;
    if (!batch.empty()) {
        if (!EnsureStaging(*slot, total))
            return;
        if (hr = BeginList(*slot); FAILED(hr)) {
            Fail("upload list", hr);
            return;
        }
        UINT64 offset = 0;
        for (Tex* x : batch) {
            const UINT pitch = Pitch(x->w);
            const size_t row = size_t(x->w) * 4;
            for (uint32_t y = 0; y < x->h; ++y)
                memcpy(slot->map + offset + UINT64(pitch) * y, x->pixels.data() + row * y, row);
            RecordCopy(*slot, offset, x->gpu.res, g_format, 0, 0, x->w, x->h, !x->submitted);
            offset += UploadBytes(x->w, x->h);
        }
        if (hr = Execute(*slot); FAILED(hr)) {
            Fail("upload close", hr);
            return;
        }
    }
    // Overlay frames that drew a retired image were submitted earlier on this queue, so this fence covers them.
    if (hr = g_queue->Signal(g_fence, ++g_fenceValue); FAILED(hr)) {
        Fail("upload signal", hr);
        return;
    }
    slot->fence = g_fenceValue;
    slot->busy = true;
    slot->retired = std::move(g_retire);
    g_retire.clear();
    for (Tex* x : batch) {
        x->dirty = false;
        x->submitted = true;
    }
}

void ProcessImGui(const Target& t, uint32_t framesInFlight)
{
#ifdef CG_TEST
    // Control for the harness: the backend uploads, so its queue waits must be counted.
    static const bool backendOnly = GetEnvironmentVariableW(L"CHAOSGATE_TEST_BACKEND_UPLOADS", nullptr, 0) > 0;
    if (backendOnly) {
        g_uiFailed = true;
        return;
    }
#endif
    ReclaimDone();
    ImVector<ImTextureData*>& list = ImGui::GetPlatformIO().Textures;
    bool work = false;
    for (ImTextureData* tex : list)
        work = work || (tex->Status != ImTextureStatus_OK && tex->Status != ImTextureStatus_Destroyed);
    if (!work || g_uiFailed || (!g_ready && !Init(t)))
        return;
    g_uiUsed = true;
    const int64_t t0 = perf::Now();

    Slot* slot = FreeSlot();
    g_uiBatch.clear();
    UINT64 total = 0;
    for (ImTextureData* tex : list) {
        if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames >= (int)framesInFlight && slot) {
            RetireUiTex(tex);
            continue;
        }
        const bool create = tex->Status == ImTextureStatus_WantCreate;
        if (!create && tex->Status != ImTextureStatus_WantUpdates)
            continue;
        if (tex->Format != ImTextureFormat_RGBA32 || tex->Width <= 0 || tex->Height <= 0 || (create == (tex->BackendUserData != nullptr)))
            continue;
        const UiRect r = UploadRect(tex);
        g_uiBatch.push_back(tex);
        total += UploadBytes((uint32_t)r.w, (uint32_t)r.h);
    }
    if (g_uiBatch.empty() && g_uiRetire.empty())
        return;
    // The backend then uploads these in RenderDrawData, with its wait.
    auto fallBack = [&](const char* why) {
        perf::texFallback.fetch_add(g_uiBatch.size(), std::memory_order_relaxed);
        perf::texFallbackTotal.fetch_add(g_uiBatch.size(), std::memory_order_relaxed);
        perf::queueWaits.fetch_add(g_uiBatch.size(), std::memory_order_relaxed);
        perf::queueWaitsTotal.fetch_add(g_uiBatch.size(), std::memory_order_relaxed);
        if (!g_uiBusyLogged && !g_uiBatch.empty()) {
            g_uiBusyLogged = true;
            Log("textures: ImGui upload left to the backend once (%s); it waits for the queue", why);
        }
    };
    if (!slot)
        return fallBack("all upload slots busy");
    if (total && !EnsureStaging(*slot, total))
        return fallBack("no staging memory");

    uint32_t created = 0;
    for (size_t i = 0; i < g_uiBatch.size();) {
        ImTextureData* tex = g_uiBatch[i];
        if (tex->Status == ImTextureStatus_WantCreate) {
            GpuTex* x = CreateUiTex(tex);
            if (!x) {
                g_uiBatch.erase(g_uiBatch.begin() + (ptrdiff_t)i);
                continue;
            }
            tex->BackendUserData = x;
            tex->SetTexID((ImTextureID)x->gpu.ptr);
            created++;
        }
        ++i;
    }

    HRESULT hr = S_OK;
    if (!g_uiBatch.empty()) {
        hr = BeginList(*slot);
        if (SUCCEEDED(hr)) {
            UINT64 offset = 0;
            for (ImTextureData* tex : g_uiBatch) {
                const UiRect r = UploadRect(tex);
                const auto* x = static_cast<const GpuTex*>(tex->BackendUserData);
                const UINT pitch = Pitch((uint32_t)r.w);
                const size_t row = size_t(r.w) * 4;
                for (int y = 0; y < r.h; ++y)
                    memcpy(slot->map + offset + UINT64(pitch) * y, tex->GetPixelsAt(r.x, r.y + y), row);
                RecordCopy(*slot, offset, x->res, DXGI_FORMAT_R8G8B8A8_UNORM, (UINT)r.x, (UINT)r.y, (UINT)r.w, (UINT)r.h,
                           tex->Status == ImTextureStatus_WantCreate);
                offset += UploadBytes((uint32_t)r.w, (uint32_t)r.h);
            }
            hr = Execute(*slot);
        }
    }
    // Same queue as the overlay's draw, so the copies land before any draw that samples them.
    if (SUCCEEDED(hr))
        hr = g_queue->Signal(g_fence, ++g_fenceValue);
    if (FAILED(hr)) {
        // Nothing reached the GPU: images made above are freed now and their textures stay WantCreate.
        UndoCreates();
        UiFail("upload submit", hr);
        return;
    }
    slot->fence = g_fenceValue;
    slot->busy = true;
    slot->uiRetired.swap(g_uiRetire);
    g_uiRetire.clear();
    for (ImTextureData* tex : g_uiBatch)
        tex->SetStatus(ImTextureStatus_OK);
    const uint64_t uploaded = g_uiBatch.size();
    perf::texUploads.fetch_add(uploaded, std::memory_order_relaxed);
    perf::texCreatedTotal.fetch_add(created, std::memory_order_relaxed);
    perf::texUpdatedTotal.fetch_add(uploaded - created, std::memory_order_relaxed);
    perf::texPasses.Add(perf::Since(t0));
}

void ReleaseGpu()
{
    // A removed device reports every fence value as complete.
    if (g_fence && g_fenceValue && g_fence->GetCompletedValue() < g_fenceValue) {
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (e && SUCCEEDED(g_fence->SetEventOnCompletion(g_fenceValue, e)))
            WaitForSingleObject(e, 2000);
        if (e)
            CloseHandle(e);
        if (g_fence->GetCompletedValue() < g_fenceValue)
            Log("textures: uploads not finished within 2 s before release");
    }
    for (Slot& s : g_slots) {
        for (GpuTex& g : s.retired)
            FreeGpu(g, true);
        for (GpuTex& g : s.uiRetired)
            FreeGpu(g, false);
        perf::texFreedTotal.fetch_add(s.uiRetired.size(), std::memory_order_relaxed);
        FreeStaging(s);
        SafeRelease(s.list);
        SafeRelease(s.alloc);
        s = Slot{};
    }
    for (GpuTex& g : g_uiRetire)
        FreeGpu(g, false);
    perf::texFreedTotal.fetch_add(g_uiRetire.size(), std::memory_order_relaxed);
    g_uiRetire.clear();
    SafeRelease(g_fence);
    g_fenceValue = 0;
    if (g_uiUsed || g_uiFailed)
        Log("textures: ImGui textures this session: %llu created, %llu updated, %llu freed, %llu left to the backend; %llu queue waits",
            (unsigned long long)perf::texCreatedTotal.load(), (unsigned long long)perf::texUpdatedTotal.load(),
            (unsigned long long)perf::texFreedTotal.load(), (unsigned long long)perf::texFallbackTotal.load(),
            (unsigned long long)perf::queueWaitsTotal.load());
    g_uiUsed = false;
    g_uiFailed = false;
    g_uiBusyLogged = false;

    std::lock_guard<std::mutex> lk(g_lock);
    for (GpuTex& g : g_retire)
        FreeGpu(g, true);
    g_retire.clear();
    for (auto& [handle, x] : g_tex) {
        FreeGpu(x->gpu, true);
        x->dirty = true;
        x->submitted = false;
    }
    g_images = 0;
    g_ready = false;
    g_failed = false;
    g_device = nullptr;
    g_queue = nullptr;
}

} // namespace cg::textures::dx12
