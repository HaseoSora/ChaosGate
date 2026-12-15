#pragma once
#include <windows.h>
#include <d3d12.h>

namespace cg::post::dx12 {

// DX12 backend of the post filter (post.h). Render thread, overlay render lock held.

struct Target {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    DXGI_FORMAT rtvFormat;
    UINT width, height;
    int ring; // overlay command lists in flight
    bool (*waitIdle)(DWORD ms);
    ID3D12DescriptorHeap* srvHeap; // the overlay's, bound again after a preset chain bound its own
};

// Once per overlay list, at its start: the overlay's SRV heap, plus the overlay's own sampler heap while a preset chain is alive and
// for a few frames after.
void BindHeaps(const Target& t, ID3D12GraphicsCommandList* list);
// Before or after the overlay's draws: back buffer in RENDER_TARGET, bound as rtv, the overlay's SRV heap set. Leaves both so.
void Record(const Target& t, ID3D12GraphicsCommandList* list, ID3D12Resource* backBuffer, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
            int slot);
// The slot's list has finished on the GPU.
void SlotDone(int slot);
// All overlay GPU work is done or the device is gone; before the SRV heap is released.
void Release();

} // namespace cg::post::dx12
