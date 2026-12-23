#pragma once
#include <dxgiformat.h>

// Overlay windows outside the game window in DX12 mode. Render thread, overlay render locks held.
namespace cg::dx12::outside {

// After every ImGui_ImplDX12_Init.
void Install();

// False when the format has no flip-model swapchain, or making or resizing an outside swapchain failed on this device.
bool Usable(DXGI_FORMAT fmt);

// True while this thread makes, resizes or presents one of the overlay's own swapchains.
bool OwnCall();

// A new device gets a fresh try.
void Reset();

} // namespace cg::dx12::outside
