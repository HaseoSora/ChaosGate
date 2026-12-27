#pragma once
#include <windows.h>
#include <d3d12.h>

namespace cg::dx12 {

// DLL_PROCESS_ATTACH. Starts the DX12 entry only when asked: CHAOSGATE_RENDERER=dx12 or the loader's request event.
void OnAttach(HMODULE self);

// Render thread. Shader-visible SRV slots in the overlay's heap; plugin images keep a reserve free for ImGui.
bool SrvAlloc(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu, bool plugin);
void SrvFree(D3D12_CPU_DESCRIPTOR_HANDLE cpu);

// True on a thread inside the overlay's own frame or resize work.
bool InOverlayFrame();

// The game's present queue once the overlay has captured it, else null. For comparison only (no reference).
ID3D12CommandQueue* GameQueue();

// The device the game's swapchain presents with, else null. Not referenced: compare only, never call through it.
ID3D12Device* SwapchainDevice();

// True until a swapchain device is first known, once the game's submits are seen: a copy made earlier could be drawn
// before its first write.
bool AwaitingPresent();

} // namespace cg::dx12
