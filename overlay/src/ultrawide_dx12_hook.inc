#ifdef CG_ULTRAWIDE
#include "ultrawide_dx12_shaders.inc"

VSlot g_ultrawidePipeline;
using CreatePipelineFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*,
    const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);

bool Dx12WideTestEnabled()
{
    wchar_t value[2]{};
    const DWORD length = GetEnvironmentVariableW(L"CHAOSGATE_DX12_WIDE_TEST", value, 2);
#ifdef CG_ULTRAWIDE
    if (length == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
        return ultrawide::PluginEnabledAtLaunch();
#endif
    return length == 1 && value[0] == L'1';
}

template<class T>
struct alignas(void*) PipelinePart {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T value;
};

size_t PipelinePartSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type)
{
    switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return sizeof(PipelinePart<ID3D12RootSignature*>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return sizeof(PipelinePart<D3D12_SHADER_BYTECODE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return sizeof(PipelinePart<D3D12_STREAM_OUTPUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return sizeof(PipelinePart<D3D12_BLEND_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return sizeof(PipelinePart<D3D12_RASTERIZER_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return sizeof(PipelinePart<D3D12_DEPTH_STENCIL_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return sizeof(PipelinePart<D3D12_DEPTH_STENCIL_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return sizeof(PipelinePart<D3D12_INPUT_LAYOUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return sizeof(PipelinePart<D3D12_RT_FORMAT_ARRAY>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return sizeof(PipelinePart<DXGI_SAMPLE_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return sizeof(PipelinePart<D3D12_CACHED_PIPELINE_STATE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return sizeof(PipelinePart<D3D12_VIEW_INSTANCING_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return sizeof(PipelinePart<UINT>);
    default: return 0;
    }
}

bool MatchesShader(const D3D12_SHADER_BYTECODE& shader, size_t size, uint64_t expected)
{
    if (shader.BytecodeLength != size || !shader.pShaderBytecode)
        return false;
    uint64_t hash = 0xcbf29ce484222325ULL;
    const auto* bytes = static_cast<const unsigned char*>(shader.pShaderBytecode);
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 0x100000001b3ULL;
    return hash == expected;
}

// Insert a coordinate remap into the hash-verified presentation DXBC.
constexpr size_t presentWideSize = presentStockSize + 60;
void PatchPresentationShader(const void* source, unsigned char* output)
{
    constexpr size_t insertOffset = 1084 + 67 * 4;
    constexpr uint32_t remap[] = {
        0x0f000032, 0x100032, 13, 0x101046, 1, 0x4002, 0x3f400000,
        0x3f800000, 0x3f800000, 0x3f800000, 0x4002, 0x43a00000, 0, 0, 0
    };
    const auto* bytes = static_cast<const unsigned char*>(source);
    std::memcpy(output, bytes, insertOffset);
    std::memcpy(output + insertOffset, remap, sizeof(remap));
    std::memcpy(output + insertOffset + sizeof(remap), bytes + insertOffset, presentStockSize - insertOffset);
    // Update the DXBC checksum, container and chunk lengths, and the sample operand.
    const unsigned char patch4[] = {0x06, 0x4b, 0xc6, 0x9d, 0xe3, 0x40, 0x9f, 0x50, 0x9b, 0x79, 0xb2, 0x2e, 0x96, 0xd6, 0x98, 0x6a};
    std::memcpy(output + 4, patch4, sizeof(patch4));
    const unsigned char patch24[] = {0x30, 0x2f, 0x00, 0x00};
    std::memcpy(output + 24, patch24, sizeof(patch24));
    const unsigned char patch48[] = {0x94, 0x2e, 0x00, 0x00};
    std::memcpy(output + 48, patch48, sizeof(patch48));
    const unsigned char patch1080[] = {0x58, 0x2a, 0x00, 0x00};
    std::memcpy(output + 1080, patch1080, sizeof(patch1080));
    const unsigned char patch1088[] = {0x96, 0x0a, 0x00, 0x00};
    std::memcpy(output + 1088, patch1088, sizeof(patch1088));
    const unsigned char patch1292[] = {0x0e, 0x00, 0x00, 0x00};
    std::memcpy(output + 1292, patch1292, sizeof(patch1292));
    const unsigned char patch1424[] = {0x06, 0x01, 0x10, 0x00, 0x0d, 0x00, 0x00, 0x00};
    std::memcpy(output + 1424, patch1424, sizeof(patch1424));
}

HRESULT STDMETHODCALLTYPE HkUltrawideCreatePipeline(ID3D12Device2* device,
    const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid, void** out)
{
    const auto create = reinterpret_cast<CreatePipelineFn>(g_ultrawidePipeline.orig);
    alignas(void*) unsigned char stream[4096];
    if (!desc || !desc->pPipelineStateSubobjectStream || desc->SizeInBytes > sizeof(stream))
        return create(device, desc, iid, out);

    std::memcpy(stream, desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
    unsigned char presentation[presentWideSize];
    const char* changed = nullptr;
    bool cached = false;
    for (size_t offset = 0; offset < desc->SizeInBytes;) {
        const size_t remaining = desc->SizeInBytes - offset;
        if (remaining < sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE))
            return create(device, desc, iid, out);
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        std::memcpy(&type, stream + offset, sizeof(type));
        const size_t step = PipelinePartSize(type);
        if (!step || step > remaining)
            return create(device, desc, iid, out);
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) {
            PipelinePart<D3D12_CACHED_PIPELINE_STATE> subobject;
            std::memcpy(&subobject, stream + offset, sizeof(subobject));
            cached = subobject.value.CachedBlobSizeInBytes != 0;
        }
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) {
            PipelinePart<D3D12_SHADER_BYTECODE> subobject;
            std::memcpy(&subobject, stream + offset, sizeof(subobject));
            auto& shader = subobject.value;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS && MatchesShader(shader, worldStockSize, worldStockHash)) {
                shader = {worldWide, sizeof(worldWide)};
                changed = "projection";
            } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS && MatchesShader(shader, presentStockSize, presentStockHash)) {
                PatchPresentationShader(shader.pShaderBytecode, presentation);
                shader = {presentation, sizeof(presentation)};
                changed = "presentation";
            }
            std::memcpy(stream + offset, &subobject, sizeof(subobject));
        }
        offset += step;
    }
    if (!changed || cached)
        return create(device, desc, iid, out);

    const D3D12_PIPELINE_STATE_STREAM_DESC patched{desc->SizeInBytes, stream};
    const HRESULT hr = create(device, &patched, iid, out);
    if (SUCCEEDED(hr)) {
        Log("dx12 ultrawide: %s pipeline accepted", changed);
        return hr;
    }
    Log("dx12 ultrawide: %s pipeline declined (0x%08lX)", changed, (unsigned long)hr);
    return create(device, desc, iid, out);
}

void InstallUltrawidePipelineHook(ID3D12Device* device)
{
    if (!Dx12WideTestEnabled())
        return;
    ID3D12Device2* device2 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device2))))
        return;
    constexpr int createPipelineIndex = 47; // ID3D12Device2::CreatePipelineState
    auto** vtable = *reinterpret_cast<void***>(device2);
    Patch(g_ultrawidePipeline, "CreatePipelineState", &vtable[createPipelineIndex],
          reinterpret_cast<void*>(&HkUltrawideCreatePipeline));
    device2->Release();
}
#endif
#ifdef CG_ULTRAWIDE
VSlot g_ultrawideViewport, g_ultrawideScissor, g_ultrawideClose;
using ViewportFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using ScissorFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*);
using CloseListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);

std::mutex g_ultrawideListLock;
std::unordered_map<ID3D12GraphicsCommandList*, int> g_ultrawideViewports;
std::atomic<uint32_t> g_dx12ChatControls{};

void PublishDx12ChatFrame()
{
    if (g_ultrawideScissor.active)
        ultrawide::SetDx12ChatControls(g_dx12ChatControls.exchange(0));
}

void STDMETHODCALLTYPE HkUltrawideViewports(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* viewports)
{
    {
        std::lock_guard lock(g_ultrawideListLock);
        g_ultrawideViewports.erase(list);
        if (count == 1 && viewports && viewports[0].TopLeftX == 0 && viewports[0].TopLeftY == 0 &&
            viewports[0].Width == 4096 && viewports[0].Height == 3584 &&
            viewports[0].MinDepth == 0 && viewports[0].MaxDepth == 1) {
            try {
                g_ultrawideViewports.try_emplace(list, 0);
            } catch (...) {
                // Preserve the unmodified viewport if tracking is unavailable.
            }
        }
    }
    reinterpret_cast<ViewportFn>(g_ultrawideViewport.orig)(list, count, viewports);
}

HRESULT STDMETHODCALLTYPE HkUltrawideClose(ID3D12GraphicsCommandList* list)
{
    {
        std::lock_guard lock(g_ultrawideListLock);
        g_ultrawideViewports.erase(list);
    }
    return reinterpret_cast<CloseListFn>(g_ultrawideClose.orig)(list);
}

void STDMETHODCALLTYPE HkUltrawideScissors(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects)
{
    const auto original = reinterpret_cast<ScissorFn>(g_ultrawideScissor.orig);
    if (count != 1 || !rects)
        return original(list, count, rects);
    auto rect = rects[0];
    {
        std::lock_guard lock(g_ultrawideListLock);
        if (auto it = g_ultrawideViewports.find(list); it != g_ultrawideViewports.end()) {
            const auto chat = ultrawide::ClassifyChatClip(rect.left, rect.top,
                rect.right - rect.left, rect.bottom - rect.top);
            const bool map = rect.left == 3472 && (rect.top == 152 || rect.top == 200) &&
                rect.right == 4056 && rect.bottom == rect.top + 904;
            const bool mapIcons = rect.left == 2248 && rect.top == 0 && rect.right == 4096 && rect.bottom == 2152;
            const bool status = rect.left == 0 && rect.top == 1608 && rect.right == 1696 && rect.bottom == 3584;
            const bool prompts = rect.left == 2248 && rect.top == 1432 && rect.right == 4096 && rect.bottom == 3584;
            const int shift = chat.matched || status ? -512 : (map || mapIcons || prompts ? 512 : 0);
            if (it->second != shift) {
                const D3D12_VIEWPORT viewport{float(shift), 0, 4096, 3584, 0, 1};
                reinterpret_cast<ViewportFn>(g_ultrawideViewport.orig)(list, 1, &viewport);
                it->second = shift;
            }
            if (shift) {
                rect.left = rect.left * 3 / 4 + 512 + shift;
                rect.right = rect.right * 3 / 4 + 512 + shift;
            }
            if (chat.controls)
                g_dx12ChatControls.fetch_or(chat.controls);
        }
    }
    original(list, 1, &rect);
}

void InstallUltrawideHudHook(ID3D12Device* device)
{
    if (!g_ultrawidePipeline.active)
        return;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    if (SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)))) {
        auto** vtable = *reinterpret_cast<void***>(list);
        constexpr int close = 9, viewports = 21, scissors = 22;
        if (Patch(g_ultrawideClose, "Close (ultrawide)", &vtable[close], reinterpret_cast<void*>(&HkUltrawideClose)) &&
            Patch(g_ultrawideViewport, "RSSetViewports", &vtable[viewports], reinterpret_cast<void*>(&HkUltrawideViewports)) &&
            Patch(g_ultrawideScissor, "RSSetScissorRects", &vtable[scissors], reinterpret_cast<void*>(&HkUltrawideScissors))) {
            Log("dx12 ultrawide: edge HUD hooks installed");
        } else {
            Unpatch(g_ultrawideScissor);
            Unpatch(g_ultrawideViewport);
            Unpatch(g_ultrawideClose);
        }
        list->Release();
    }
    if (allocator)
        allocator->Release();
}
#endif
