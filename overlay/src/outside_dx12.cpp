// ImGui's DX12 backend, with its functions for windows outside the game replaced. The library's own can wait on the
// present thread with no limit, and crash when a swapchain cannot be made.
#include "imgui_impl_dx12.cpp"

#include "log.h"
#include "outside_dx12.h"

namespace cg::dx12::outside {
namespace {

bool g_failed = false;
// This DXGI refused the preferred swapchain settings.
bool g_plain = false;
thread_local bool t_own = false;

constexpr double kRefresh = 0.1;
constexpr double kStuck = 0.5;
constexpr DWORD kResizeWaitMs = 2000;

struct Own {
    Own() { t_own = true; }
    ~Own() { t_own = false; }
};

// Freed by the backend as its base: the added members have no destructors.
struct WindowData : ImGui_ImplDX12_ViewportData {
    using ImGui_ImplDX12_ViewportData::ImGui_ImplDX12_ViewportData;
    uint64_t picture = 0;
    double drawnAt = -1.0;
    double waitingSince = -1.0;
    bool tearing = false;
};

uint64_t Mix(uint64_t h, const void* data, size_t size)
{
    const auto* p = static_cast<const unsigned char*>(data);
    uint64_t w = 0;
    for (; size >= 8; p += 8, size -= 8) {
        memcpy(&w, p, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    w = size;
    memcpy(reinterpret_cast<unsigned char*>(&w) + 1, p, size);
    h = (h ^ w) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 32);
}

uint64_t Picture(const ImDrawData* dd)
{
    uint64_t h = Mix(1, &dd->DisplayPos, sizeof(ImVec2) * 2);
    for (const ImDrawList* l : dd->CmdLists) {
        h = Mix(h, l->VtxBuffer.Data, l->VtxBuffer.size_in_bytes());
        h = Mix(h, l->IdxBuffer.Data, l->IdxBuffer.size_in_bytes());
        h = Mix(h, l->CmdBuffer.Data, l->CmdBuffer.size_in_bytes());
    }
    return h;
}

void Fail(const char* what, HRESULT hr)
{
    if (!g_failed)
        Log("dx12: windows outside the game are off for this session: %s failed (0x%08lX)", what, (unsigned long)hr);
    g_failed = true;
}

void DropTargets(ImGui_ImplDX12_ViewportData* vd)
{
    for (UINT i = 0; i < vd->NumFramesInFlight; i++)
        SafeRelease(vd->FrameCtx[i].RenderTarget);
}

bool MakeTargets(ImGui_ImplDX12_Data* bd, ImGui_ImplDX12_ViewportData* vd)
{
    for (UINT i = 0; i < vd->NumFramesInFlight; i++) {
        ID3D12Resource* buffer = nullptr;
        const HRESULT hr = vd->SwapChain->GetBuffer(i, IID_PPV_ARGS(&buffer));
        if (FAILED(hr) || !buffer) {
            Fail("GetBuffer", hr);
            return false;
        }
        bd->pd3dDevice->CreateRenderTargetView(buffer, nullptr, vd->FrameCtx[i].RenderTargetCpuDescriptors);
        vd->FrameCtx[i].RenderTarget = buffer;
    }
    return true;
}

// Without targets nothing is drawn or presented; the window goes once the overlay sees Usable() is false.
void DropSwapchain(ImGui_ImplDX12_ViewportData* vd)
{
    DropTargets(vd);
    SafeRelease(vd->SwapChain);
}

HRESULT CreateSwapchain(ImGui_ImplDX12_Data* bd, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1& sd, IDXGISwapChain1** sc)
{
#ifdef CG_TEST
    wchar_t t[8] = L"";
    if (GetEnvironmentVariableW(L"CHAOSGATE_TEST_OUTSIDE_FAIL", t, 8) && (sd.Flags || wcscmp(t, L"first")))
        return E_FAIL;
#endif
    Own own;
    const HRESULT hr = bd->pdxgiFactory->CreateSwapChainForHwnd(bd->pCommandQueue, hwnd, &sd, nullptr, nullptr, sc);
    return SUCCEEDED(hr) && !*sc ? E_FAIL : hr;
}

bool MakeSwapchain(ImGui_ImplDX12_Data* bd, WindowData* vd, HWND hwnd, ImVec2 size)
{
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.BufferCount = vd->NumFramesInFlight;
    sd.Width = size.x < 1.0f ? 1 : (UINT)size.x;
    sd.Height = size.y < 1.0f ? 1 : (UINT)size.y;
    sd.Format = bd->RTVFormat;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.SampleDesc.Count = 1;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Scaling = DXGI_SCALING_NONE;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (bd->tearingSupport ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    IDXGISwapChain1* sc = nullptr;
    HRESULT hr = g_plain ? E_FAIL : CreateSwapchain(bd, hwnd, sd, &sc);
    if (FAILED(hr)) {
        if (!g_plain)
            Log("dx12: outside swapchain refused (0x%08lX); trying plain settings", (unsigned long)hr);
        g_plain = true;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.Flags = 0;
        hr = CreateSwapchain(bd, hwnd, sd, &sc);
    }
    if (FAILED(hr)) {
        Fail("CreateSwapChainForHwnd", hr);
        return false;
    }
    bd->pdxgiFactory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    hr = sc->QueryInterface(IID_PPV_ARGS(&vd->SwapChain));
    sc->Release();
    if (FAILED(hr) || !vd->SwapChain) {
        Fail("IDXGISwapChain3", hr);
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = vd->NumFramesInFlight;
    hr = bd->pd3dDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&vd->RtvDescHeap));
    if (FAILED(hr)) {
        Fail("CreateDescriptorHeap", hr);
        return false;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = vd->RtvDescHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < vd->NumFramesInFlight; i++) {
        vd->FrameCtx[i].RenderTargetCpuDescriptors = rtv;
        rtv.ptr += bd->pd3dDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    vd->tearing = (sd.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    if (sd.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
        vd->SwapChain->SetMaximumFrameLatency(vd->NumFramesInFlight);
        vd->SwapChainWaitableObject = vd->SwapChain->GetFrameLatencyWaitableObject();
    }
    return MakeTargets(bd, vd);
}

// False while the window's earlier frames are still queued. A Wine DXGI that never signals is not asked again.
bool ReadyForFrame(WindowData* vd, double now)
{
    if (!vd->SwapChainWaitableObject)
        return true;
    bool ready = WaitForSingleObject(vd->SwapChainWaitableObject, 0) == WAIT_OBJECT_0;
#ifdef CG_TEST
    static const bool stuck = GetEnvironmentVariableW(L"CHAOSGATE_TEST_OUTSIDE_STUCK", nullptr, 0) > 0;
    ready = ready && !stuck;
#endif
    if (ready) {
        vd->waitingSince = -1.0;
        return true;
    }
    if (vd->waitingSince < 0.0)
        vd->waitingSince = now;
    if (!RunningUnderWine() || now - vd->waitingSince < kStuck)
        return false;
    static bool logged = false;
    if (!logged)
        Log("dx12: outside swapchain never reported ready; drawing without asking it");
    logged = true;
    CloseHandle(vd->SwapChainWaitableObject);
    vd->SwapChainWaitableObject = nullptr;
    return true;
}

void CreateWindowData(ImGuiViewport* vp)
{
    ImGui_ImplDX12_Data* bd = ImGui_ImplDX12_GetBackendData();
    WindowData* vd = IM_NEW(WindowData)(bd->numFramesInFlight);
    vp->RendererUserData = vd;
    vd->CommandQueue = bd->pCommandQueue;
    if (g_failed)
        return;
    HRESULT hr = S_OK;
    for (UINT i = 0; i < vd->NumFramesInFlight && SUCCEEDED(hr); i++)
        hr = bd->pd3dDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&vd->FrameCtx[i].CommandAllocator));
    if (SUCCEEDED(hr))
        hr = bd->pd3dDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, vd->FrameCtx[0].CommandAllocator, nullptr,
                                               IID_PPV_ARGS(&vd->CommandList));
    if (FAILED(hr)) {
        Fail("CreateCommandList", hr);
        return;
    }
    vd->CommandList->Close();
    if (!MakeSwapchain(bd, vd, (HWND)vp->PlatformHandleRaw, vp->Size))
        DropSwapchain(vd);
}

// Waits for this window's own frames only, not for the whole queue.
bool WaitDrawn(ImGui_ImplDX12_Data* bd, ImGui_ImplDX12_ViewportData* vd)
{
    UINT64 last = 0;
    for (UINT i = 0; i < vd->NumFramesInFlight; i++)
        last = vd->FrameCtx[i].FenceValue > last ? vd->FrameCtx[i].FenceValue : last;
    if (bd->Fence->GetCompletedValue() >= last)
        return true;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done)
        return false;
    const bool ok = SUCCEEDED(bd->Fence->SetEventOnCompletion(last, done)) && WaitForSingleObject(done, kResizeWaitMs) == WAIT_OBJECT_0;
    CloseHandle(done);
    return ok;
}

void Resize(ImGuiViewport* vp, ImVec2 size)
{
    ImGui_ImplDX12_Data* bd = ImGui_ImplDX12_GetBackendData();
    auto* vd = static_cast<WindowData*>(static_cast<ImGui_ImplDX12_ViewportData*>(vp->RendererUserData));
    if (!vd || !vd->SwapChain || g_failed)
        return;
    if (!WaitDrawn(bd, vd))
        return Fail("waiting to resize", E_FAIL);
    DropTargets(vd);
    vd->drawnAt = -1.0;
    DXGI_SWAP_CHAIN_DESC1 d = {};
    vd->SwapChain->GetDesc1(&d);
    HRESULT hr;
    {
        Own own;
        hr = vd->SwapChain->ResizeBuffers(0, size.x < 1.0f ? 1 : (UINT)size.x, size.y < 1.0f ? 1 : (UINT)size.y, d.Format, d.Flags);
    }
    if (FAILED(hr))
        Fail("ResizeBuffers", hr);
    if (FAILED(hr) || !MakeTargets(bd, vd))
        DropSwapchain(vd);
}

// Draws and presents a changed picture. A window whose last frames are still queued keeps its picture, so the game's frame never waits.
void Render(ImGuiViewport* vp, void*)
{
    ImGui_ImplDX12_Data* bd = ImGui_ImplDX12_GetBackendData();
    auto* vd = static_cast<WindowData*>(static_cast<ImGui_ImplDX12_ViewportData*>(vp->RendererUserData));
    if (!vd || !vd->SwapChain || !vp->DrawData || g_failed)
        return;
    // Uploads and destroys belong to the game window's pass, which waits for its frames first.
    if (ImVector<ImTextureData*>* textures = vp->DrawData->Textures)
        for (const ImTextureData* tex : *textures)
            if (tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates)
                return;
    // An image can change with the same draw data, so a still window is refreshed now and then.
    const uint64_t picture = Picture(vp->DrawData);
    const double now = ImGui::GetTime();
    if (vd->drawnAt >= 0.0 && picture == vd->picture && now - vd->drawnAt < kRefresh)
        return;
    ImGui_ImplDX12_FrameContext& fc = vd->FrameCtx[vd->FrameIndex % vd->NumFramesInFlight];
    if (bd->Fence->GetCompletedValue() < fc.FenceValue)
        return;
    if (!ReadyForFrame(vd, now))
        return;
    ID3D12GraphicsCommandList* list = vd->CommandList;
    HRESULT hr = fc.CommandAllocator->Reset();
    if (SUCCEEDED(hr))
        hr = list->Reset(fc.CommandAllocator, nullptr);
    if (FAILED(hr))
        return Fail("command list Reset", hr);
    const ImGui_ImplDX12_FrameContext& bb = vd->FrameCtx[vd->SwapChain->GetCurrentBackBufferIndex()];
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = bb.RenderTarget;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    list->ResourceBarrier(1, &barrier);
    list->OMSetRenderTargets(1, &bb.RenderTargetCpuDescriptors, FALSE, nullptr);
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (!(vp->Flags & ImGuiViewportFlags_NoRendererClear))
        list->ClearRenderTargetView(bb.RenderTargetCpuDescriptors, black, 0, nullptr);
    list->SetDescriptorHeaps(1, &bd->pd3dSrvDescHeap);
    ImVector<ImTextureData*>* textures = vp->DrawData->Textures;
    vp->DrawData->Textures = nullptr;
    ImGui_ImplDX12_RenderDrawData(vp->DrawData, list);
    vp->DrawData->Textures = textures;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    list->ResourceBarrier(1, &barrier);
    hr = list->Close();
    if (FAILED(hr))
        return Fail("command list Close", hr);
    ID3D12CommandList* lists[] = {list};
    vd->CommandQueue->ExecuteCommandLists(1, lists);
    vd->CommandQueue->Signal(bd->Fence, ++bd->FenceLastSignaledValue);
    fc.FenceValue = bd->FenceLastSignaledValue;
    {
        Own own;
        hr = vd->SwapChain->Present(0, vd->tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    }
    if (FAILED(hr))
        return Fail("Present", hr);
    vd->picture = picture;
    vd->drawnAt = now;
    static bool logged = false;
    if (!logged)
        Log("dx12: first frame drawn outside the game%s", g_plain ? " (plain swapchain)" : "");
    logged = true;
}

} // namespace

void Install()
{
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    pio.Renderer_CreateWindow = &CreateWindowData;
    pio.Renderer_DestroyWindow = &ImGui_ImplDX12_DestroyWindow;
    pio.Renderer_SetWindowSize = &Resize;
    pio.Renderer_RenderWindow = &Render;
    pio.Renderer_SwapBuffers = nullptr;
}

bool Usable(DXGI_FORMAT fmt)
{
    if (g_failed)
        return false;
    // The formats a flip-model swapchain takes.
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_R10G10B10A2_UNORM
           || fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

bool OwnCall() { return t_own; }

void Reset() { g_failed = g_plain = false; }

} // namespace cg::dx12::outside
