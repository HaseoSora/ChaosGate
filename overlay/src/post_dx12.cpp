#include "post_dx12.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "dx12.h"
#include "log.h"
#include "perf.h"
#include "post.h"
#include "post_dxbc.h"
#include "post_preset.h"

namespace cg::post::dx12 {
namespace {

constexpr int kMaxRing = 8;
// Per slot: three for the filter, two for the glow.
constexpr UINT kQueries = 5, kGlowQuery = 3;
constexpr DXGI_FORMAT kGridFormat = DXGI_FORMAT_R16G16B16A16_FLOAT, kGlowMapFormat = DXGI_FORMAT_R8_UNORM;
// Preset input and output, as on Vulkan.
constexpr DXGI_FORMAT kPresetFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

enum : uint8_t { kJobRunning, kJobDone, kJobAbandoned };

// A librashader chain built on a detached worker thread, with its LUT uploads recorded into list. The job holds a
// device reference. RunJob or DropJob, whichever comes second, frees it; one still running at exit is leaked.
struct PresetJob {
    uint32_t gen = 0;
    std::string path, library, why;
    ID3D12Device* device = nullptr;
    const preset::Lib* lib = nullptr;
    libra_d3d12_filter_chain_t chain = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    std::atomic<uint8_t> state{kJobRunning};
};

// A chain dropped while its LUT upload was still on the GPU: freed once the fence passes value, leaked at exit.
struct Parked {
    const preset::Lib* lib;
    libra_d3d12_filter_chain_t chain;
    ID3D12GraphicsCommandList* list;
    ID3D12CommandAllocator* alloc;
    ID3D12Fence* fence;
    UINT64 value;
};
std::vector<Parked> g_parked;

struct PresetImage {
    ID3D12Resource* res = nullptr;
    UINT w = 0, h = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct Preset {
    PresetJob* job = nullptr;
    const preset::Lib* lib = nullptr;
    libra_d3d12_filter_chain_t chain = nullptr;
    uint32_t gen = 0, paramGen = 0;
    // The chain's LUT uploads until the fence passes uploadValue; fenceValue is the last value signalled.
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 uploadValue = 0, fenceValue = 0;
    ID3D12PipelineState* resize = nullptr;
    ID3D12PipelineState* show = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    PresetImage src, dst;
    bool dstSrv = false;
    D3D12_CPU_DESCRIPTOR_HANDLE dstSrvCpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE dstSrvGpu{};
    uint64_t frames = 0;
};

// The glow's images: the two small ones, where alpha is not 1, what each square needs, and the picture under the light.
enum : int { kA, kB, kMarked, kMap, kCopy, kGlowImages };
// Its images and pipelines; made when the glow is first on.
struct GlowPass {
    bool failed = false;
    // The first pass reads the back buffer itself, and only the squares with light are copied.
    bool direct = false;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* down = nullptr;
    ID3D12PipelineState* blur = nullptr;
    ID3D12PipelineState* tiles = nullptr;
    ID3D12PipelineState* lit = nullptr;
    ID3D12PipelineState* add = nullptr;
    ID3D12PipelineState* alpha = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    PresetImage img[kGlowImages];
    bool srv[kGlowImages] = {};
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu[kGlowImages]{}, rtv[kGlowImages]{};
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu[kGlowImages]{};
};

struct State {
    ID3D12Device* device = nullptr;
    DXGI_FORMAT rtvFormat = DXGI_FORMAT_UNKNOWN, copyFormat = DXGI_FORMAT_UNKNOWN;
    UINT width = 0, height = 0;
    bool failed = false, made = false;
    uint32_t gen = 0;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* scanlines = nullptr;
    ID3D12PipelineState* lottes = nullptr;
    ID3D12PipelineState* scanmul = nullptr;
    ID3D12PipelineState* gridPso = nullptr;
    ID3D12Resource* grid = nullptr;
    UINT gridW = 0, gridH = 0;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    bool gridSrv = false;
    // Lottes reads the back buffer itself when it allows shader reads: one view per overlay slot.
    bool bbSrv[kMaxRing] = {};
    D3D12_CPU_DESCRIPTOR_HANDLE bbSrvCpu[kMaxRing]{};
    D3D12_GPU_DESCRIPTOR_HANDLE bbSrvGpu[kMaxRing]{};
    D3D12_CPU_DESCRIPTOR_HANDLE gridSrvCpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gridSrvGpu{};
    ID3D12Resource* copy = nullptr;
    D3D12_RESOURCE_STATES copyState = D3D12_RESOURCE_STATE_COMMON;
    bool srv = false;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu{};
    ID3D12QueryHeap* queries = nullptr;
    ID3D12Resource* readback = nullptr;
    const uint64_t* stamps = nullptr;
    double nsPerTick = 0;
    bool timingTried = false;
    bool timed[kMaxRing] = {};
    bool glowTimed[kMaxRing] = {};
    GlowPass glow;
    std::unique_ptr<Preset> preset;
};
State g;
// Bound in place of a chain's sampler heap: static samplers in later lists read the last sampler heap bound, and a
// freed chain's one removes the device. Kept across ReleaseAll, which can run while it is bound in the open list.
ID3D12DescriptorHeap* g_samplers = nullptr;
const void* g_samplerDevice = nullptr;
// The device a chain has drawn on, compared only.
const void* g_chainDrewOn = nullptr;
// Overlay frames, and the last one with a chain alive. Lists in flight then are done after the ring.
uint64_t g_frame = 0, g_chainFrame = 0;
constexpr uint64_t kBindMargin = 2;

template <class T> void SafeRelease(T*& p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

DXGI_FORMAT CopyFormat(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

void ReleaseCopy()
{
    SafeRelease(g.copy);
    g.copyState = D3D12_RESOURCE_STATE_COMMON;
}

void ReleasePreset();
void Bind(const Target& t, ID3D12GraphicsCommandList* list);
bool BindSamplers(const Target& t, ID3D12GraphicsCommandList* list);
void SetRoot(ID3D12GraphicsCommandList* list, ID3D12RootSignature* root = nullptr);

void ReleaseAll()
{
    ReleasePreset();
    ReleaseCopy();
    for (ID3D12PipelineState** x : {&g.glow.down, &g.glow.blur, &g.glow.tiles, &g.glow.lit, &g.glow.add, &g.glow.alpha})
        SafeRelease(*x);
    SafeRelease(g.glow.root);
    SafeRelease(g.glow.rtvHeap);
    for (int i = 0; i < kGlowImages; i++) {
        SafeRelease(g.glow.img[i].res);
        if (g.glow.srv[i])
            cg::dx12::SrvFree(g.glow.srvCpu[i]);
    }
    SafeRelease(g.grid);
    if (g.srv)
        cg::dx12::SrvFree(g.srvCpu);
    if (g.gridSrv)
        cg::dx12::SrvFree(g.gridSrvCpu);
    for (int i = 0; i < kMaxRing; i++)
        if (g.bbSrv[i])
            cg::dx12::SrvFree(g.bbSrvCpu[i]);
    SafeRelease(g.rtvHeap);
    SafeRelease(g.gridPso);
    if (g.readback && g.stamps)
        g.readback->Unmap(0, nullptr);
    SafeRelease(g.readback);
    SafeRelease(g.queries);
    SafeRelease(g.scanlines);
    SafeRelease(g.lottes);
    SafeRelease(g.scanmul);
    SafeRelease(g.root);
    g = State{};
}

void Fail(const char* why)
{
    g.failed = true;
    post::BackendFailed(why);
}

// glow: one more texture, for the vertex shader of its squares.
bool MakeRoot(ID3D12RootSignature** out, bool glow)
{
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    auto serialize = d3d12 ? (SerializeFn)(void*)GetProcAddress(d3d12, "D3D12SerializeRootSignature") : nullptr;
    if (!serialize)
        return false;
    D3D12_DESCRIPTOR_RANGE range[4]{};
    for (UINT i = 0; i < 2; i++) {
        range[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range[i].NumDescriptors = 1;
        range[i].BaseShaderRegister = i;
    }
    range[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    range[2].NumDescriptors = 2;
    range[3] = range[0];
    range[3].BaseShaderRegister = 2;
    D3D12_ROOT_PARAMETER params[5]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = sizeof(Constants) / 4;
    params[0].ShaderVisibility = glow ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range[0];
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[2] = params[1];
    params[2].DescriptorTable.pDescriptorRanges = &range[1];
    params[3] = params[1];
    params[3].DescriptorTable.pDescriptorRanges = &range[2];
    params[4] = params[1];
    params[4].DescriptorTable.pDescriptorRanges = &range[3];
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = glow ? 5 : 4;
    desc.pParameters = params;
    ID3DBlob* blob = nullptr;
    if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) || !blob)
        return false;
    const bool ok = SUCCEEDED(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(out)));
    blob->Release();
    return ok;
}

struct GlowStage {
    bool tiles = false; // draws squares (post_glow_tile.vert) instead of the whole area
    bool alpha = false; // writes alpha only
    bool marks = false; // writes kGlowMapFormat beside it
};

ID3D12PipelineState* MakePipeline(const unsigned char* ps, size_t psSize, bool multiply, DXGI_FORMAT format, const GlowStage* glow = nullptr)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = glow ? g.glow.root : g.root;
    d.VS = {kPostVs, sizeof(kPostVs)};
    if (glow && glow->tiles)
        d.VS = {kPostGlowTileVs, sizeof(kPostGlowTileVs)};
    d.PS = {ps, psSize};
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.RenderTargetWriteMask = glow && glow->alpha ? D3D12_COLOR_WRITE_ENABLE_ALPHA : D3D12_COLOR_WRITE_ENABLE_ALL;
    b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
    b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
    b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.LogicOp = D3D12_LOGIC_OP_NOOP;
    if (multiply) {
        b.BlendEnable = TRUE;
        b.SrcBlend = D3D12_BLEND_ZERO;
        b.DestBlend = D3D12_BLEND_SRC_COLOR;
        b.SrcBlendAlpha = D3D12_BLEND_ZERO;
        b.DestBlendAlpha = D3D12_BLEND_ONE;
    }
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = format;
    if (glow && glow->marks) {
        d.NumRenderTargets = 2;
        d.RTVFormats[1] = kGlowMapFormat;
    }
    d.SampleDesc.Count = 1;
    ID3D12PipelineState* out = nullptr;
    if (FAILED(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out))))
        out = nullptr;
    return out;
}

void WriteSrv()
{
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = g.copyFormat;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    g.device->CreateShaderResourceView(g.copy, &v, g.srvCpu);
}

void WriteGridSrv()
{
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = kGridFormat;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    g.device->CreateShaderResourceView(g.grid, &v, g.gridSrvCpu);
}

bool MakeObjects()
{
    if (!MakeRoot(&g.root, false))
        return false;
    g.scanlines = MakePipeline(kPostScanlinesPs, sizeof(kPostScanlinesPs), false, g.rtvFormat);
    g.lottes = MakePipeline(kPostLottesPs, sizeof(kPostLottesPs), false, g.rtvFormat);
    g.scanmul = MakePipeline(kPostScanMulPs, sizeof(kPostScanMulPs), true, g.rtvFormat);
    g.gridPso = MakePipeline(kPostGridPs, sizeof(kPostGridPs), false, kGridFormat);
    if (!g.scanlines || !g.lottes || !g.scanmul || !g.gridPso)
        return false;
    if (!cg::dx12::SrvAlloc(&g.srvCpu, &g.srvGpu, false))
        return false;
    g.srv = true;
    WriteSrv();
    if (!cg::dx12::SrvAlloc(&g.gridSrvCpu, &g.gridSrvGpu, false))
        return false;
    g.gridSrv = true;
    WriteGridSrv();
    D3D12_DESCRIPTOR_HEAP_DESC rd{};
    rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rd.NumDescriptors = 1;
    return SUCCEEDED(g.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g.rtvHeap)));
}

bool MakeCopy()
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = g.width;
    d.Height = g.height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = g.copyFormat;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&g.copy))))
        return false;
    g.copyState = D3D12_RESOURCE_STATE_COPY_DEST;
    WriteSrv();
    return true;
}

void MakeQueries(const Target& t)
{
    g.timingTried = true;
    UINT64 freq = 0;
    if (FAILED(t.queue->GetTimestampFrequency(&freq)) || !freq) {
        Log("post filter: the queue has no timestamps; GPU times are not measured");
        return;
    }
    D3D12_QUERY_HEAP_DESC q{};
    q.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    q.Count = kMaxRing * kQueries;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = kMaxRing * kQueries * sizeof(uint64_t);
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    if (FAILED(g.device->CreateQueryHeap(&q, IID_PPV_ARGS(&g.queries))) ||
        FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&g.readback))) ||
        FAILED(g.readback->Map(0, nullptr, &mapped)) || !mapped) {
        SafeRelease(g.readback);
        SafeRelease(g.queries);
        Log("post filter: no timestamp heap; GPU times are not measured");
        return;
    }
    g.stamps = (const uint64_t*)mapped;
    g.nsPerTick = 1e9 / (double)freq;
}

#ifdef CG_TEST
// CHAOSGATE_TEST_POST_REMAKE=sec: once, the objects are remade as for a new back buffer format.
bool TestRemake()
{
    static double at = -1;
    static ULONGLONG start = 0;
    if (at < 0) {
        char v[32] = "";
        at = GetEnvironmentVariableA("CHAOSGATE_TEST_POST_REMAKE", v, sizeof(v)) ? atof(v) : 1e30;
        start = GetTickCount64();
    }
    if ((double)(GetTickCount64() - start) / 1000.0 < at)
        return false;
    at = 1e30;
    Log("post: test: remaking the DX12 objects as for a format change");
    return true;
}
#endif

bool Ensure(const Target& t)
{
    if (g.device && g.device != t.device) {
        // Release() runs on device changes; a different device here means it was skipped.
        Fail("the device changed under it");
        return false;
    }
    bool remake = g.made && !g.failed && g.rtvFormat != t.rtvFormat;
#ifdef CG_TEST
    remake = remake || (g.made && !g.failed && TestRemake());
#endif
    if ((g.failed && g.gen != post::Generation()) || remake) {
        // A retry or a new back buffer format: earlier overlay lists finish before the objects go.
        if (!t.waitIdle(1000))
            return false;
        ReleaseAll();
    }
    if (g.failed)
        return false;
    if (!g.made) {
        g.made = true;
        g.gen = post::Generation();
        g.device = t.device;
        g.rtvFormat = t.rtvFormat;
        g.copyFormat = CopyFormat(t.rtvFormat);
        if (g.copyFormat == DXGI_FORMAT_UNKNOWN || t.ring > kMaxRing) {
            g.failed = true;
            post::BackendUnsupported("the back buffer format is not supported");
            return false;
        }
        const ULONGLONG t0 = GetTickCount64();
        if (!MakeObjects()) {
            Fail("its DX12 resources could not be made");
            return false;
        }
        Log("post filter: DX12 objects made in %llu ms", GetTickCount64() - t0);
    }
    if (!g.timingTried)
        MakeQueries(t);
    return true;
}

bool EnsureCopy(const Target& t)
{
    if (g.copy && g.width == t.width && g.height == t.height)
        return true;
    if (g.copy) {
        // Earlier overlay lists may still read the old copy.
        if (!t.waitIdle(1000))
            return false;
        ReleaseCopy();
    }
    g.width = t.width;
    g.height = t.height;
    if (!MakeCopy()) {
        ReleaseCopy();
        Fail("its copy texture could not be made");
        return false;
    }
    return true;
}

// The grid of exactly w x h: the Lottes pass addresses it in its own texels.
bool EnsureGrid(const Target& t, UINT w, UINT h)
{
    if (g.grid && g.gridW == w && g.gridH == h)
        return true;
    if (g.grid) {
        // Earlier overlay lists may still read the old grid.
        if (!t.waitIdle(1000))
            return false;
        SafeRelease(g.grid);
    }
    g.gridW = w;
    g.gridH = h;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = g.gridW;
    d.Height = g.gridH;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = kGridFormat;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                 nullptr, IID_PPV_ARGS(&g.grid)))) {
        g.grid = nullptr;
        Fail("its Lottes grid could not be made");
        return false;
    }
    g.device->CreateRenderTargetView(g.grid, nullptr, g.rtvHeap->GetCPUDescriptorHandleForHeapStart());
    WriteGridSrv();
    return true;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

bool CopyPicture(const Target& t, ID3D12GraphicsCommandList* list, ID3D12Resource* bb, const Plan& plan)
{
    const LONG W = (LONG)t.width, H = (LONG)t.height;
    // Only the picture is copied, with a pixel of margin for the bilinear taps at its edge.
    const LONG x0 = std::clamp((LONG)std::floor(std::min(plan.px, plan.sx)) - 1, 0L, W);
    const LONG y0 = std::clamp((LONG)std::floor(std::min(plan.py, plan.sy)) - 1, 0L, H);
    const LONG x1 = std::clamp((LONG)std::ceil(std::max(plan.px + plan.pw, plan.sx + plan.sw)) + 1, 0L, W);
    const LONG y1 = std::clamp((LONG)std::ceil(std::max(plan.py + plan.ph, plan.sy + plan.sh)) + 1, 0L, H);
    if (x1 <= x0 || y1 <= y0)
        return false;
    D3D12_RESOURCE_BARRIER b[2] = {
        Transition(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(g.copy, g.copyState, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    list->ResourceBarrier(g.copyState == D3D12_RESOURCE_STATE_COPY_DEST ? 1 : 2, b);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = g.copy;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const D3D12_BOX box{(UINT)x0, (UINT)y0, 0, (UINT)x1, (UINT)y1, 1};
    list->CopyTextureRegion(&dst, (UINT)x0, (UINT)y0, 0, &src, &box);
    b[0] = Transition(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    b[1] = Transition(g.copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(2, b);
    g.copyState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    return true;
}

// ---------------------------------------------------------------- presets (post_preset.h)

// Any thread. The job's chain is never used: its upload was not executed.
void FreeJob(PresetJob* j)
{
    if (j->chain)
        j->lib->dxFree(&j->chain);
    SafeRelease(j->list);
    SafeRelease(j->alloc);
    SafeRelease(j->device);
    delete j;
}

void RunJob(PresetJob* j)
{
    std::string why;
    j->lib = preset::Load(j->library, true, &why);
    libra_shader_preset_t pre = nullptr;
    // librashader's DX12 runtime calls dxcompiler.dll on its HLSL pipeline too; a missing one kills the process.
    if (j->lib && !j->lib->dxil)
        why = "DX12 presets need dxcompiler.dll beside librashader.dll.";
    else if (j->lib && preset::Parse(*j->lib, j->path, &pre, &why)) {
        if (FAILED(j->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&j->alloc))) ||
            FAILED(j->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, j->alloc, nullptr, IID_PPV_ARGS(&j->list)))) {
            why = "A command list for the preset could not be made.";
        } else {
            filter_chain_d3d12_opt_t o{};
            o.version = j->lib->api;
            o.force_hlsl_pipeline = false;
            o.frames_in_flight = kMaxRing;
            const ULONGLONG t0 = GetTickCount64();
            if (preset::Ok(*j->lib, j->lib->dxCreate(&pre, j->device, j->list, &o, &j->chain), &why)) {
                if (FAILED(j->list->Close())) {
                    j->lib->dxFree(&j->chain);
                    why = "The preset's command list could not be closed.";
                } else
                    Log("post filter: preset compiled for DX12 in %llu ms", GetTickCount64() - t0);
            }
        }
        if (pre)
            j->lib->presetFree(&pre);
    }
    if (!j->chain)
        j->why = why;
    if (j->state.exchange(kJobDone, std::memory_order_acq_rel) == kJobAbandoned)
        FreeJob(j);
}

bool JobDone(const PresetJob* j) { return j && j->state.load(std::memory_order_acquire) == kJobDone; }

// Render thread. Frees a finished job; a running one frees itself when it ends.
void DropJob(PresetJob*& j)
{
    if (j && j->state.exchange(kJobAbandoned, std::memory_order_acq_rel) == kJobDone)
        FreeJob(j);
    j = nullptr;
}

// Render thread.
void FreeParked()
{
    for (size_t i = 0; i < g_parked.size();) {
        Parked& k = g_parked[i];
        if (k.fence->GetCompletedValue() < k.value) {
            i++;
            continue;
        }
        if (k.chain)
            k.lib->dxFree(&k.chain);
        SafeRelease(k.list);
        SafeRelease(k.alloc);
        SafeRelease(k.fence);
        g_parked[i] = g_parked.back();
        g_parked.pop_back();
    }
}

bool UploadDone(Preset& p) { return !p.list || (p.fence && p.uploadValue && p.fence->GetCompletedValue() >= p.uploadValue); }

// The GPU is done with the chain's frames; an upload still running parks the chain instead of waiting.
void DropChain(Preset& p)
{
    if (p.list && p.uploadValue && p.fence && p.fence->GetCompletedValue() < p.uploadValue) {
        try {
            g_parked.push_back({p.lib, p.chain, p.list, p.alloc, p.fence, p.uploadValue});
            p.fence->AddRef();
        } catch (...) {
            // Without memory to park it the chain leaks rather than go under the GPU.
        }
        p.chain = nullptr;
        p.list = nullptr;
        p.alloc = nullptr;
    }
    if (p.chain)
        p.lib->dxFree(&p.chain);
    SafeRelease(p.list);
    SafeRelease(p.alloc);
    p.uploadValue = 0;
}

void DropImages(Preset& p)
{
    SafeRelease(p.src.res);
    SafeRelease(p.dst.res);
    p.src = p.dst = PresetImage{};
}

bool MakeSamplers(ID3D12Device* d)
{
    if (g_samplers)
        return g_samplerDevice == d;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    hd.NumDescriptors = 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_samplers)))) {
        g_samplers = nullptr;
        return false;
    }
    g_samplerDevice = d;
    // s0 for the copy, s1 for the grid (black border), as spirv-cross names them.
    D3D12_CPU_DESCRIPTOR_HANDLE at = g_samplers->GetCPUDescriptorHandleForHeapStart();
    for (int i = 0; i < 2; i++) {
        D3D12_SAMPLER_DESC sd{};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = i == 0 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        sd.MaxLOD = D3D12_FLOAT32_MAX;
        d->CreateSampler(&sd, at);
        at.ptr += d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }
    return true;
}

// Device or swapchain teardown: all overlay GPU work is done.
void ReleasePreset()
{
    if (!g.preset)
        return;
    Preset& p = *g.preset;
    DropJob(p.job);
    FreeParked();
    DropChain(p);
    DropImages(p);
    if (p.dstSrv)
        cg::dx12::SrvFree(p.dstSrvCpu);
    SafeRelease(p.fence);
    SafeRelease(p.rtvHeap);
    SafeRelease(p.resize);
    SafeRelease(p.show);
    g.preset.reset();
}

// The filter is off or another kind: the chain and images go once the GPU is done with them.
void DropPresetWork(const Target& t)
{
    Preset& p = *g.preset;
    if (JobDone(p.job))
        DropJob(p.job);
    FreeParked();
    if ((p.chain || p.src.res) && t.waitIdle(1000)) {
        DropChain(p);
        DropImages(p);
    }
}

void Start(Preset& p, const Target& t, const preset::Request& req)
{
    PresetJob* j = new (std::nothrow) PresetJob();
    if (!j) {
        preset::Report(req.gen, preset::kFailed, "No memory for the preset compile.");
        return;
    }
    j->gen = req.gen;
    j->path = req.path;
    j->library = req.library;
    j->device = t.device;
    j->device->AddRef();
    preset::Report(req.gen, preset::kLoading, "Loading the preset.");
    try {
        std::thread(RunJob, j).detach();
    } catch (...) {
        FreeJob(j);
        preset::Report(req.gen, preset::kFailed, "No thread for the preset compile.");
        return;
    }
    p.job = j;
}

// The chain for the current request once its uploads have finished, else false (building or failed).
bool ReadyChain(const Target& t)
{
    if (!g.preset)
        g.preset = std::make_unique<Preset>();
    Preset& p = *g.preset;
    const preset::Request& req = preset::Current();
    FreeParked();
    if (JobDone(p.job)) {
        PresetJob& j = *p.job;
        if (j.chain && j.gen == req.gen && !p.chain) {
            p.chain = j.chain;
            p.lib = j.lib;
            p.gen = j.gen;
            p.paramGen = req.paramGen - 1;
            p.alloc = j.alloc;
            p.list = j.list;
            j.chain = nullptr;
            j.alloc = nullptr;
            j.list = nullptr;
        } else if (!j.chain)
            preset::Report(j.gen, preset::kFailed, j.why.c_str());
        DropJob(p.job);
    }
    if (p.chain && p.gen != req.gen) {
        if (!t.waitIdle(1000))
            return false;
        DropChain(p);
    }
    if (!p.chain) {
        if (!p.job && preset::State() != preset::kFailed && preset::MayCompile(req.gen))
            Start(p, t, req);
        return false;
    }
    if (!MakeSamplers(t.device)) {
        preset::Report(p.gen, preset::kFailed, "The preset's sampler heap could not be made.");
        DropChain(p);
        return false;
    }
    if (p.list) {
        if (!p.uploadValue) {
            if (!p.fence && FAILED(t.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.fence)))) {
                p.fence = nullptr;
                preset::Report(p.gen, preset::kFailed, "The preset's textures could not be uploaded.");
                DropChain(p);
                return false;
            }
            ID3D12CommandList* lists[] = {p.list};
            t.queue->ExecuteCommandLists(1, lists);
            p.uploadValue = ++p.fenceValue;
            t.queue->Signal(p.fence, p.uploadValue);
            return false;
        }
        if (!UploadDone(p))
            return false;
        SafeRelease(p.list);
        SafeRelease(p.alloc);
        p.uploadValue = 0;
        preset::Report(p.gen, preset::kReady, nullptr);
    }
    if (p.paramGen != req.paramGen) {
        p.paramGen = req.paramGen;
        preset::ApplyParams(*p.lib, &p.chain, p.lib->dxSetParam, req);
    }
    return true;
}

bool EnsureImage(const Target& t, PresetImage& img, UINT w, UINT h, DXGI_FORMAT format = kPresetFormat)
{
    if (img.res && img.w == w && img.h == h)
        return true;
    if (img.res) {
        if (!t.waitIdle(1000))
            return false;
        SafeRelease(img.res);
    }
    img.w = w;
    img.h = h;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    img.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, img.state, nullptr, IID_PPV_ARGS(&img.res)))) {
        img = PresetImage{};
        return false;
    }
    return true;
}

void Move(ID3D12GraphicsCommandList* list, PresetImage& img, D3D12_RESOURCE_STATES to)
{
    if (img.state == to)
        return;
    const D3D12_RESOURCE_BARRIER b = Transition(img.res, img.state, to);
    list->ResourceBarrier(1, &b);
    img.state = to;
}

// Resize the picture into the chain's input, run the chain into its output, and draw that over the output area.
void RecordPreset(const Target& t, ID3D12GraphicsCommandList* list, ID3D12Resource* bb, D3D12_CPU_DESCRIPTOR_HANDLE rtv, int slot,
                  const Plan& plan)
{
    if (!ReadyChain(t))
        return;
    perf::Scoped recorded{perf::presetRecord};
    Preset& p = *g.preset;
    if (!p.resize) {
        p.resize = MakePipeline(kPostResizePs, sizeof(kPostResizePs), false, kPresetFormat);
        p.show = MakePipeline(kPostShowPs, sizeof(kPostShowPs), false, t.rtvFormat);
        D3D12_DESCRIPTOR_HEAP_DESC rd{};
        rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rd.NumDescriptors = 1;
        if (!p.resize || !p.show || FAILED(g.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&p.rtvHeap))) ||
            !(p.dstSrv = cg::dx12::SrvAlloc(&p.dstSrvCpu, &p.dstSrvGpu, false))) {
            Fail("its preset objects could not be made");
            return;
        }
    }
    const UINT outW = (UINT)plan.pw, outH = (UINT)plan.ph;
    const bool resized = p.src.res && p.dst.res && (p.src.w != plan.gridW || p.src.h != plan.gridH || p.dst.w != outW || p.dst.h != outH);
    // The chain remakes its own targets when a size changes; earlier lists finish with them first.
    if (resized && !t.waitIdle(1000))
        return;
    const bool newDst = !p.dst.res || p.dst.w != outW || p.dst.h != outH;
    if (!EnsureImage(t, p.src, plan.gridW, plan.gridH) || !EnsureImage(t, p.dst, outW, outH)) {
        Fail("its preset images could not be made");
        return;
    }
    if (newDst) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = kPresetFormat;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        g.device->CreateShaderResourceView(p.dst.res, &v, p.dstSrvCpu);
    }
    const D3D12_RESOURCE_DESC bd = bb->GetDesc();
    const bool direct = !(bd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) && bd.Format == g.copyFormat &&
                        (g.bbSrv[slot] || (g.bbSrv[slot] = cg::dx12::SrvAlloc(&g.bbSrvCpu[slot], &g.bbSrvGpu[slot], false)));
    if (!direct && !EnsureCopy(t))
        return;
    const bool timing = g.queries != nullptr;
    const UINT q = (UINT)slot * kQueries;
    if (timing)
        list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q);
    if (!direct && !CopyPicture(t, list, bb, plan)) {
        if (timing)
            list->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q, 1, g.readback, (UINT64)q * sizeof(uint64_t));
        return;
    }
    Constants c;
    Fill(c, plan, t.width, t.height);
    SetRoot(list);
    list->SetGraphicsRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    list->SetGraphicsRootDescriptorTable(2, g.gridSrvGpu);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (direct) {
        // The slot's earlier list has finished, so its view can be rewritten.
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = g.copyFormat;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        g.device->CreateShaderResourceView(bb, &v, g.bbSrvCpu[slot]);
        const D3D12_RESOURCE_BARRIER b = Transition(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &b);
    }
    list->SetGraphicsRootDescriptorTable(1, direct ? g.bbSrvGpu[slot] : g.srvGpu);
    Move(list, p.src, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE srtv = p.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(p.src.res, nullptr, srtv);
    list->SetPipelineState(p.resize);
    const D3D12_VIEWPORT gvp{0.0f, 0.0f, (float)p.src.w, (float)p.src.h, 0.0f, 1.0f};
    list->RSSetViewports(1, &gvp);
    const D3D12_RECT gsc{0, 0, (LONG)p.src.w, (LONG)p.src.h};
    list->RSSetScissorRects(1, &gsc);
    list->OMSetRenderTargets(1, &srtv, FALSE, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    if (direct) {
        const D3D12_RESOURCE_BARRIER b = Transition(bb, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &b);
    }
    Move(list, p.src, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (timing)
        list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q + 1);

    Move(list, p.dst, D3D12_RESOURCE_STATE_RENDER_TARGET);
    libra_image_d3d12_t in{};
    in.image_type = LIBRA_D3D12_IMAGE_TYPE_RESOURCE;
    in.handle.resource = p.src.res;
    libra_image_d3d12_t out{};
    out.image_type = LIBRA_D3D12_IMAGE_TYPE_RESOURCE;
    out.handle.resource = p.dst.res;
    const frame_d3d12_opt_t opt = preset::DxFrameOptions(*p.lib, plan.sh > 0 ? plan.sw / plan.sh : 0.0f);
    std::string why;
    g_chainDrewOn = t.device;
    g_chainFrame = g_frame;
    const int64_t frameStart = perf::Now();
    const libra_error_t framed = p.lib->dxFrame(&p.chain, list, (size_t)p.frames, in, out, nullptr, nullptr, &opt);
    const uint64_t frameUs = perf::Since(frameStart);
    perf::chainFrame.Add(frameUs);
    const bool ran = preset::Ok(*p.lib, framed, &why);
    // The chain binds its own heaps and root signature.
    Bind(t, list);
    if (!ran) {
        preset::Report(p.gen, preset::kFailed, why.c_str());
        Move(list, p.dst, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        if (timing)
            list->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q, 2, g.readback, (UINT64)q * sizeof(uint64_t));
        return;
    }
    if (p.frames == 0)
        Log("post filter: first preset frame recorded in %llu us", (unsigned long long)frameUs);
    p.frames++;
    Move(list, p.dst, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    SetRoot(list);
    list->SetGraphicsRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    list->SetGraphicsRootDescriptorTable(1, p.dstSrvGpu);
    list->SetGraphicsRootDescriptorTable(2, g.gridSrvGpu);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetPipelineState(p.show);
    const LONG W = (LONG)t.width, H = (LONG)t.height;
    const D3D12_RECT sc{std::clamp((LONG)plan.px, 0L, W), std::clamp((LONG)plan.py, 0L, H), std::clamp((LONG)(plan.px + plan.pw), 0L, W),
                        std::clamp((LONG)(plan.py + plan.ph), 0L, H)};
    const D3D12_VIEWPORT vp{(float)sc.left, (float)sc.top, (float)(sc.right - sc.left), (float)(sc.bottom - sc.top), 0.0f, 1.0f};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    if (timing) {
        list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q + 2);
        list->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q, kGlowQuery, g.readback, (UINT64)q * sizeof(uint64_t));
        g.timed[slot] = true;
    }
}

bool BindSamplers(const Target& t, ID3D12GraphicsCommandList* list)
{
    if (!MakeSamplers(t.device))
        return false;
    ID3D12DescriptorHeap* heaps[] = {t.srvHeap, g_samplers};
    list->SetDescriptorHeaps(2, heaps);
    return true;
}

void Bind(const Target& t, ID3D12GraphicsCommandList* list)
{
    if (t.device != g_chainDrewOn || g_frame - g_chainFrame > (uint64_t)t.ring + kBindMargin || !BindSamplers(t, list))
        list->SetDescriptorHeaps(1, &t.srvHeap);
}

void SetRoot(ID3D12GraphicsCommandList* list, ID3D12RootSignature* root)
{
    list->SetGraphicsRootSignature(root ? root : g.root);
    list->SetGraphicsRootDescriptorTable(3, g_samplers->GetGPUDescriptorHandleForHeapStart());
}

bool MakeGlow(const Target& t, const GlowPlan& plan)
{
    GlowPass& p = g.glow;
    if (!p.root) {
        const GlowStage plain{}, two{false, false, true}, squares{true}, alpha{true, true};
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = kGlowImages;
        if (!MakeRoot(&p.root, true) || FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p.rtvHeap))))
            return false;
        p.down = MakePipeline(kPostGlowDownPs, sizeof(kPostGlowDownPs), false, kGridFormat, &two);
        p.blur = MakePipeline(kPostGlowBlurPs, sizeof(kPostGlowBlurPs), false, kGridFormat, &plain);
        p.tiles = MakePipeline(kPostGlowTilesPs, sizeof(kPostGlowTilesPs), false, kGlowMapFormat, &plain);
        p.lit = MakePipeline(kPostGlowLitPs, sizeof(kPostGlowLitPs), false, g.copyFormat, &squares);
        p.add = MakePipeline(kPostGlowAddPs, sizeof(kPostGlowAddPs), false, g.rtvFormat, &squares);
        p.alpha = MakePipeline(kPostGlowAlphaPs, sizeof(kPostGlowAlphaPs), false, g.rtvFormat, &alpha);
        if (!p.down || !p.blur || !p.tiles || !p.lit || !p.add || !p.alpha)
            return false;
        for (int i = 0; i < kGlowImages; i++) {
            p.rtv[i] = p.rtvHeap->GetCPUDescriptorHandleForHeapStart();
            p.rtv[i].ptr += (SIZE_T)i * g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            if (!(p.srv[i] = cg::dx12::SrvAlloc(&p.srvCpu[i], &p.srvGpu[i], false)))
                return false;
        }
        Log("glow: DX12 passes made, %ux%u (%s read)", plan.w, plan.h, p.direct ? "direct" : "copy");
    }
    const struct {
        UINT w, h;
        DXGI_FORMAT format;
    } want[kGlowImages] = {{plan.w, plan.h, kGridFormat},
                           {plan.w, plan.h, kGridFormat},
                           {plan.w, plan.h, kGlowMapFormat},
                           {plan.tilesW, plan.tilesH, kGlowMapFormat},
                           {t.width, t.height, g.copyFormat}};
    for (int i = 0; i < (p.direct ? kGlowImages : kCopy); i++) {
        if (p.img[i].res && p.img[i].w == want[i].w && p.img[i].h == want[i].h)
            continue;
        if (!EnsureImage(t, p.img[i], want[i].w, want[i].h, want[i].format))
            return false;
        g.device->CreateRenderTargetView(p.img[i].res, nullptr, p.rtv[i]);
        g.device->CreateShaderResourceView(p.img[i].res, nullptr, p.srvCpu[i]);
    }
    return true;
}

// The back buffer as a texture, when it allows that in its stored format.
bool GlowSource(ID3D12Resource* bb, int slot)
{
    const D3D12_RESOURCE_DESC d = bb->GetDesc();
    if ((d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || d.Format != g.copyFormat)
        return false;
    if (!g.bbSrv[slot] && !(g.bbSrv[slot] = cg::dx12::SrvAlloc(&g.bbSrvCpu[slot], &g.bbSrvGpu[slot], false)))
        return false;
    // The slot's earlier list has finished, so its view can be rewritten.
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = g.copyFormat;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    g.device->CreateShaderResourceView(bb, &v, g.bbSrvCpu[slot]);
    return true;
}

void DrawInto(ID3D12GraphicsCommandList* list, const D3D12_RECT& area, ID3D12PipelineState* pipeline, D3D12_GPU_DESCRIPTOR_HANDLE first,
              const Constants& c, UINT vertices = 3)
{
    const D3D12_VIEWPORT vp{(float)area.left, (float)area.top, (float)(area.right - area.left), (float)(area.bottom - area.top), 0.0f, 1.0f};
    list->SetGraphicsRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    list->SetGraphicsRootDescriptorTable(1, first);
    list->SetPipelineState(pipeline);
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &area);
    list->DrawInstanced(vertices, 1, 0, 0);
}

// Bright parts into a, blurred across into b and down into a, then over the squares of the scene that get light.
void RecordGlow(const Target& t, ID3D12GraphicsCommandList* list, ID3D12Resource* bb, D3D12_CPU_DESCRIPTOR_HANDLE rtv, int slot,
                const GlowPlan& plan)
{
    constexpr D3D12_RESOURCE_STATES draw = D3D12_RESOURCE_STATE_RENDER_TARGET, read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                    readInVertex = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    GlowPass& p = g.glow;
    if (p.failed)
        return;
    p.direct = GlowSource(bb, slot);
    if (!p.direct && !EnsureCopy(t))
        return;
    if (!MakeGlow(t, plan)) {
        p.failed = true;
        Log("glow: off, its DX12 objects could not be made");
        return;
    }
    const UINT q = (UINT)slot * kQueries + kGlowQuery;
    if (g.queries)
        list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q);
    if (p.direct || CopyPicture(t, list, bb, plan.Picture())) {
        const D3D12_RECT all{0, 0, (LONG)plan.w, (LONG)plan.h}, map{0, 0, (LONG)plan.tilesW, (LONG)plan.tilesH},
            picture{(LONG)plan.px, (LONG)plan.py, (LONG)(plan.px + plan.pw), (LONG)(plan.py + plan.ph)};
        const D3D12_GPU_DESCRIPTOR_HANDLE frame = p.direct ? g.bbSrvGpu[slot] : g.srvGpu;
        const UINT squares = plan.tilesW * plan.tilesH * 6;
        const float window = WindowAlpha(g.copyFormat == DXGI_FORMAT_R10G10B10A2_UNORM);
        D3D12_RESOURCE_BARRIER b[4];
        UINT n = 0;
        const auto move = [&](int i, D3D12_RESOURCE_STATES to) {
            if (p.img[i].state != to)
                b[n++] = Transition(p.img[i].res, p.img[i].state, to);
            p.img[i].state = to;
        };
        const auto flush = [&] {
            if (n)
                list->ResourceBarrier(n, b);
            n = 0;
        };
        Constants c;
        SetRoot(list, p.root);
        list->SetGraphicsRootDescriptorTable(2, p.srvGpu[kMarked]);
        list->SetGraphicsRootDescriptorTable(4, p.srvGpu[kMap]);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        if (p.direct)
            b[n++] = Transition(bb, draw, read);
        move(kA, draw);
        move(kMarked, draw);
        flush();
        const D3D12_CPU_DESCRIPTOR_HANDLE both[2] = {p.rtv[kA], p.rtv[kMarked]};
        list->OMSetRenderTargets(2, both, FALSE, nullptr);
        Fill(c, plan, t.width, t.height, window, 0.0f, 0.0f);
        DrawInto(list, all, p.down, frame, c);

        move(kA, read);
        move(kMarked, read);
        move(kB, draw);
        flush();
        list->OMSetRenderTargets(1, &p.rtv[kB], FALSE, nullptr);
        Fill(c, plan, t.width, t.height, window, 1.0f, 0.0f);
        DrawInto(list, all, p.blur, p.srvGpu[kA], c);

        move(kB, read);
        move(kA, draw);
        flush();
        list->OMSetRenderTargets(1, &p.rtv[kA], FALSE, nullptr);
        Fill(c, plan, t.width, t.height, window, 0.0f, 1.0f);
        DrawInto(list, all, p.blur, p.srvGpu[kB], c);

        move(kA, read);
        move(kMap, draw);
        flush();
        list->OMSetRenderTargets(1, &p.rtv[kMap], FALSE, nullptr);
        DrawInto(list, map, p.tiles, p.srvGpu[kA], c);

        move(kMap, readInVertex);
        FillTiles(c, plan, kGlowLight);
        if (p.direct) {
            move(kCopy, draw);
            flush();
            list->OMSetRenderTargets(1, &p.rtv[kCopy], FALSE, nullptr);
            DrawInto(list, picture, p.lit, frame, c, squares);
            move(kCopy, read);
            b[n++] = Transition(bb, read, draw);
        }
        flush();
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        list->SetGraphicsRootDescriptorTable(2, p.srvGpu[kA]);
        const D3D12_GPU_DESCRIPTOR_HANDLE under = p.direct ? p.srvGpu[kCopy] : g.srvGpu;
        DrawInto(list, picture, p.add, under, c, squares);
        FillTiles(c, plan, kGlowAlpha);
        DrawInto(list, picture, p.alpha, under, c, squares);
    }
    if (g.queries) {
        list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q + 1);
        list->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q, 2, g.readback, (UINT64)q * sizeof(uint64_t));
        g.glowTimed[slot] = true;
    }
}

} // namespace

void BindHeaps(const Target& t, ID3D12GraphicsCommandList* list)
{
    g_frame++;
    if ((g.preset && g.preset->chain) || !g_parked.empty())
        g_chainFrame = g_frame;
    Bind(t, list);
}

void Record(const Target& t, ID3D12GraphicsCommandList* list, ID3D12Resource* bb, D3D12_CPU_DESCRIPTOR_HANDLE rtv, int slot)
{
    const Plan& plan = post::Current();
    if (g.preset && !(plan.active && plan.kind == kPreset) && (g.preset->chain || g.preset->job || g.preset->src.res || !g_parked.empty()))
        DropPresetWork(t);
    const GlowPlan& glow = post::Glow();
    if ((!plan.active && !glow.active) || slot < 0 || slot >= kMaxRing)
        return;
    if (!Ensure(t))
        return;
    if (!BindSamplers(t, list)) {
        Fail("The DX12 sampler heap could not be made.");
        return;
    }
    if (glow.active)
        RecordGlow(t, list, bb, rtv, slot, glow);
    if (!plan.active)
        return;
    if (plan.kind == kPreset) {
        RecordPreset(t, list, bb, rtv, slot, plan);
        return;
    }
    bool direct = false;
    if (plan.kind == kLottes) {
        const D3D12_RESOURCE_DESC bd = bb->GetDesc();
        direct = !(bd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) && bd.Format == g.copyFormat &&
                 (g.bbSrv[slot] || (g.bbSrv[slot] = cg::dx12::SrvAlloc(&g.bbSrvCpu[slot], &g.bbSrvGpu[slot], false)));
    }
    if (!plan.multiply && !direct && !EnsureCopy(t))
        return;
    if (plan.kind == kLottes && !EnsureGrid(t, plan.gridW, plan.gridH))
        return;
    const bool timing = g.queries != nullptr;
    const UINT q = (UINT)slot * kQueries;
    if (timing)
        list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q);
    if (!plan.multiply && !direct && !CopyPicture(t, list, bb, plan)) {
        if (timing)
            list->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q, 1, g.readback, (UINT64)q * sizeof(uint64_t));
        return;
    }
    if (timing)
        list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q + 1);
    Constants c;
    Fill(c, plan, t.width, t.height);
    SetRoot(list);
    list->SetGraphicsRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    list->SetGraphicsRootDescriptorTable(1, g.srvGpu);
    list->SetGraphicsRootDescriptorTable(2, g.gridSrvGpu);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (plan.kind == kLottes) {
        D3D12_RESOURCE_BARRIER gb[2] = {
            Transition(g.grid, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            Transition(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        };
        list->ResourceBarrier(direct ? 2 : 1, gb);
        if (direct) {
            // The slot's earlier list has finished, so its view can be rewritten.
            D3D12_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = g.copyFormat;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Texture2D.MipLevels = 1;
            g.device->CreateShaderResourceView(bb, &v, g.bbSrvCpu[slot]);
            list->SetGraphicsRootDescriptorTable(1, g.bbSrvGpu[slot]);
        }
        list->SetPipelineState(g.gridPso);
        const D3D12_VIEWPORT gvp{0.0f, 0.0f, (float)plan.gridW, (float)plan.gridH, 0.0f, 1.0f};
        list->RSSetViewports(1, &gvp);
        const D3D12_RECT gsc{0, 0, (LONG)plan.gridW, (LONG)plan.gridH};
        list->RSSetScissorRects(1, &gsc);
        const D3D12_CPU_DESCRIPTOR_HANDLE grtv = g.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        list->OMSetRenderTargets(1, &grtv, FALSE, nullptr);
        list->DrawInstanced(3, 1, 0, 0);
        gb[0] = Transition(g.grid, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        gb[1] = Transition(bb, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(direct ? 2 : 1, gb);
        if (direct)
            list->SetGraphicsRootDescriptorTable(1, g.srvGpu);
    }
    list->SetPipelineState(plan.multiply ? g.scanmul : plan.kind == kLottes ? g.lottes : g.scanlines);
    const LONG W = (LONG)t.width, H = (LONG)t.height;
    const D3D12_RECT sc{std::clamp((LONG)std::floor(plan.px), 0L, W), std::clamp((LONG)std::floor(plan.py), 0L, H),
                        std::clamp((LONG)std::ceil(plan.px + plan.pw), 0L, W), std::clamp((LONG)std::ceil(plan.py + plan.ph), 0L, H)};
    // Whole pixels around the picture; the shaders place themselves from the pixel position and leave out what lies outside.
    const D3D12_VIEWPORT vp{(float)sc.left, (float)sc.top, (float)(sc.right - sc.left), (float)(sc.bottom - sc.top), 0.0f, 1.0f};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    if (timing) {
        list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q + 2);
        list->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q, kGlowQuery, g.readback, (UINT64)q * sizeof(uint64_t));
        g.timed[slot] = true;
    }
}

#ifdef CG_TEST
namespace {
void DrainMessages()
{
    static int lines = 0;
    ID3D12InfoQueue* iq = nullptr;
    if (!g.device || lines > 50 || FAILED(g.device->QueryInterface(IID_PPV_ARGS(&iq))) || !iq)
        return;
    if (lines == 0)
        Log("post: test: D3D12 debug layer messages are read"), lines = 1;
    const UINT64 n = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < n && lines <= 50; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0 || len > 65536)
            continue;
        std::vector<uint8_t> buf(len);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (SUCCEEDED(iq->GetMessage(i, m, &len)) && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && m->ID != 820 && m->ID != 1361)
            Log("post: test: d3d12 %s #%d: %.*s", m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "ERROR" : "WARNING", (int)m->ID,
                (int)m->DescriptionByteLength, m->pDescription), lines++;
    }
    iq->ClearStoredMessages();
    iq->Release();
}
} // namespace
#endif

void SlotDone(int slot)
{
#ifdef CG_TEST
    DrainMessages();
#endif
    if (slot < 0 || slot >= kMaxRing || !g.stamps)
        return;
    const uint64_t* s = g.stamps + (size_t)slot * kQueries;
    auto ns = [](uint64_t a, uint64_t b) { return b >= a ? (uint64_t)((double)(b - a) * g.nsPerTick) : 0; };
    if (g.glowTimed[slot])
        perf::glowNs.Add(ns(s[kGlowQuery], s[kGlowQuery + 1]));
    g.glowTimed[slot] = false;
    if (!g.timed[slot])
        return;
    g.timed[slot] = false;
    perf::postCopyNs.Add(ns(s[0], s[1]));
    perf::postFilterNs.Add(ns(s[1], s[2]));
    perf::postTotalNs.Add(ns(s[0], s[2]));
}

void Release()
{
    ReleaseAll();
    SafeRelease(g_samplers);
    g_samplerDevice = nullptr;
    g_chainDrewOn = nullptr;
    post::BackendReset();
}

} // namespace cg::post::dx12
