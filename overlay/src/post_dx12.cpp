#include "post_dx12.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "dx12.h"
#include "log.h"
#include "perf.h"
#include "post.h"
#include "post_hlsl.h"

extern "C" HRESULT WINAPI cg_D3DCompile(const void* data, SIZE_T size, const char* name, const D3D_SHADER_MACRO* defines,
                                        ID3DInclude* include, const char* entry, const char* target, UINT flags1, UINT flags2,
                                        ID3DBlob** code, ID3DBlob** errors);

namespace cg::post::dx12 {
namespace {

constexpr int kMaxRing = 8;
constexpr UINT kQueries = 3;
constexpr DXGI_FORMAT kGridFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

// post.vert: a triangle over the viewport.
const char kVs[] = "float4 main(uint id : SV_VertexID) : SV_Position\n"
                   "{ return float4(float((id & 1) * 4) - 1.0, float((id >> 1) * 4) - 1.0, 0.0, 1.0); }\n";

struct State {
    ID3D12Device* device = nullptr;
    DXGI_FORMAT rtvFormat = DXGI_FORMAT_UNKNOWN, copyFormat = DXGI_FORMAT_UNKNOWN;
    UINT width = 0, height = 0;
    bool failed = false, made = false;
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
};
State g;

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

void ReleaseAll()
{
    ReleaseCopy();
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

ID3DBlob* Compile(const char* src, size_t size, const char* target)
{
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT r = cg_D3DCompile(src, size, nullptr, nullptr, nullptr, "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                    &code, &errors);
    if (FAILED(r) || !code) {
        Log("post filter: %s shader did not compile (0x%08lX): %.300s", target, (unsigned long)r,
            errors ? (const char*)errors->GetBufferPointer() : "no message");
        SafeRelease(code);
    }
    SafeRelease(errors);
    return code;
}

bool MakeRoot()
{
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    auto serialize = d3d12 ? (SerializeFn)(void*)GetProcAddress(d3d12, "D3D12SerializeRootSignature") : nullptr;
    if (!serialize)
        return false;
    D3D12_DESCRIPTOR_RANGE range[2]{};
    for (UINT i = 0; i < 2; i++) {
        range[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range[i].NumDescriptors = 1;
        range[i].BaseShaderRegister = i;
    }
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = sizeof(Constants) / 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range[0];
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[2] = params[1];
    params[2].DescriptorTable.pDescriptorRanges = &range[1];
    // s0 for the copy, s1 for the grid (black border), as spirv-cross names them.
    D3D12_STATIC_SAMPLER_DESC sampler[2]{};
    for (UINT i = 0; i < 2; i++) {
        sampler[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler[i].AddressU = sampler[i].AddressV = sampler[i].AddressW = i == 0 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        sampler[i].BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        sampler[i].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler[i].MaxLOD = 0.0f;
        sampler[i].ShaderRegister = i;
        sampler[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 3;
    desc.pParameters = params;
    desc.NumStaticSamplers = 2;
    desc.pStaticSamplers = sampler;
    ID3DBlob* blob = nullptr;
    if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) || !blob)
        return false;
    const bool ok = SUCCEEDED(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root)));
    blob->Release();
    return ok;
}

ID3D12PipelineState* MakePipeline(ID3DBlob* vs, const char* ps, size_t psSize, bool multiply, DXGI_FORMAT format)
{
    ID3DBlob* code = Compile(ps, psSize, "ps_5_0");
    if (!code)
        return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g.root;
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {code->GetBufferPointer(), code->GetBufferSize()};
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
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
    d.SampleDesc.Count = 1;
    ID3D12PipelineState* out = nullptr;
    if (FAILED(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out))))
        out = nullptr;
    code->Release();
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
    if (!MakeRoot())
        return false;
    ID3DBlob* vs = Compile(kVs, sizeof(kVs) - 1, "vs_5_0");
    if (!vs)
        return false;
    g.scanlines = MakePipeline(vs, kPostScanlinesPs, sizeof(kPostScanlinesPs) - 1, false, g.rtvFormat);
    g.lottes = MakePipeline(vs, kPostLottesPs, sizeof(kPostLottesPs) - 1, false, g.rtvFormat);
    g.scanmul = MakePipeline(vs, kPostScanMulPs, sizeof(kPostScanMulPs) - 1, true, g.rtvFormat);
    g.gridPso = MakePipeline(vs, kPostGridPs, sizeof(kPostGridPs) - 1, false, kGridFormat);
    vs->Release();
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

bool Ensure(const Target& t)
{
    if (g.device && g.device != t.device) {
        // Release() runs on device changes; a different device here means it was skipped.
        Fail("the device changed under it");
        return false;
    }
    if (g.failed)
        return false;
    if (!g.made) {
        g.made = true;
        g.device = t.device;
        g.rtvFormat = t.rtvFormat;
        g.copyFormat = CopyFormat(t.rtvFormat);
        if (g.copyFormat == DXGI_FORMAT_UNKNOWN || t.ring > kMaxRing) {
            Fail("the back buffer format is not supported");
            return false;
        }
        if (!MakeObjects()) {
            Fail("its DX12 resources could not be made");
            return false;
        }
    }
    if (g.rtvFormat != t.rtvFormat) {
        Fail("the back buffer format changed");
        return false;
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

// A grid of at least w x h.
bool EnsureGrid(const Target& t, UINT w, UINT h)
{
    if (g.grid && g.gridW >= w && g.gridH >= h)
        return true;
    if (g.grid) {
        // Earlier overlay lists may still read the old grid.
        if (!t.waitIdle(1000))
            return false;
        SafeRelease(g.grid);
    }
    g.gridW = std::max(w, g.gridW);
    g.gridH = std::max(h, g.gridH);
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

} // namespace

void Record(const Target& t, ID3D12GraphicsCommandList* list, ID3D12Resource* bb, D3D12_CPU_DESCRIPTOR_HANDLE rtv, int slot)
{
    const Plan& plan = post::Current();
    if (!plan.active || slot < 0 || slot >= kMaxRing)
        return;
    if (!Ensure(t))
        return;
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
    list->SetGraphicsRootSignature(g.root);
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
        list->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, q, kQueries, g.readback, (UINT64)q * sizeof(uint64_t));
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
    if (slot < 0 || slot >= kMaxRing || !g.timed[slot] || !g.stamps)
        return;
    g.timed[slot] = false;
    const uint64_t* s = g.stamps + (size_t)slot * kQueries;
    auto ns = [](uint64_t a, uint64_t b) { return b >= a ? (uint64_t)((double)(b - a) * g.nsPerTick) : 0; };
    perf::postCopyNs.Add(ns(s[0], s[1]));
    perf::postFilterNs.Add(ns(s[1], s[2]));
    perf::postTotalNs.Add(ns(s[0], s[2]));
}

void Release() { ReleaseAll(); }

} // namespace cg::post::dx12
