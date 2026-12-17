VSlot g_shaderPipeline;

HRESULT STDMETHODCALLTYPE HkShaderPatchCreatePipeline(ID3D12Device2* device, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                                      REFIID iid, void** out)
{
    return shaderpatch::CreateDx(reinterpret_cast<shaderpatch::CreatePipelineFn>(g_shaderPipeline.orig), device, desc,
                                 iid, out);
}

void InstallShaderPatchHook(ID3D12Device* device)
{
    if (!shaderpatch::DxWanted())
        return;
    ID3D12Device2* device2 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device2))))
        return;
    constexpr int createPipelineIndex = 47; // ID3D12Device2::CreatePipelineState
    auto** vtable = *reinterpret_cast<void***>(device2);
    Patch(g_shaderPipeline, "CreatePipelineState", &vtable[createPipelineIndex],
          reinterpret_cast<void*>(&HkShaderPatchCreatePipeline));
    device2->Release();
}

VSlot g_ultrawideViewport, g_ultrawideScissor, g_ultrawideClose;
using ViewportFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using ScissorFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*);
using CloseListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);

void STDMETHODCALLTYPE HkUltrawideViewports(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* viewports)
{
    if (count && viewports) {
        const auto& v = viewports[0];
        ultrawide::HudViewport(list, count == 1 && v.TopLeftX == 0 && v.TopLeftY == 0 && v.Width == 4096 &&
                                         v.Height == 3584 && v.MinDepth == 0 && v.MaxDepth == 1);
    }
    reinterpret_cast<ViewportFn>(g_ultrawideViewport.orig)(list, count, viewports);
}

HRESULT STDMETHODCALLTYPE HkUltrawideClose(ID3D12GraphicsCommandList* list)
{
    ultrawide::HudReset(list);
    return reinterpret_cast<CloseListFn>(g_ultrawideClose.orig)(list);
}

void STDMETHODCALLTYPE HkUltrawideScissors(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects)
{
    const auto original = reinterpret_cast<ScissorFn>(g_ultrawideScissor.orig);
    ultrawide::HudScissor hud;
    if (count != 1 || !rects ||
        !ultrawide::Scissor(ultrawide::Dx, list, rects->left, rects->top, rects->right, rects->bottom, hud))
        return original(list, count, rects);
    if (hud.setViewport) {
        const D3D12_VIEWPORT viewport{hud.viewportX, 0, 4096, 3584, 0, 1};
        reinterpret_cast<ViewportFn>(g_ultrawideViewport.orig)(list, 1, &viewport);
    }
    D3D12_RECT rect = rects[0];
    if (hud.remap) {
        rect.left = hud.left;
        rect.right = hud.right;
    }
    original(list, 1, &rect);
}

// Only with the pipeline hook: the HUD moves must not run on an unpatched world.
void InstallUltrawideHudHook(ID3D12Device* device)
{
    if (!ultrawide::Enabled() || !g_shaderPipeline.active)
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
            Log("ultrawide: DX12 HUD hooks installed");
        } else {
            Unpatch(g_ultrawideScissor);
            Unpatch(g_ultrawideViewport);
            Unpatch(g_ultrawideClose);
            Log("ultrawide: DX12 HUD hooks unavailable; HUD left unchanged");
        }
        list->Release();
    }
    if (allocator)
        allocator->Release();
}
