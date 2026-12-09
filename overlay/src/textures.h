#pragma once
#include <cstdint>

#include "overlay.h"

namespace cg::textures {

// Plugin images: RGBA8, straight alpha. Pixels are kept on the CPU so a texture survives a backend rebind.
constexpr uint32_t kMaxTextures = 128;
constexpr uint32_t kMaxSize = 2048;

// Any thread. stride 0 means tightly packed. 0 when refused.
uint32_t Create(uint32_t w, uint32_t h, const void* rgba, uint32_t stride);
// Any thread. Same size as created; uploaded at the start of the next frame.
uint8_t Update(uint32_t handle, const void* rgba, uint32_t stride);
// Any thread. The handle is dead at once; GPU objects go once the queue is past every frame that used them.
void Destroy(uint32_t handle);
// Render thread, inside the frame. 0 until the first upload has been submitted.
uint64_t TexId(uint32_t handle);

// Render thread, backend bound, before the frame is built.
void Process(const overlay::FrameTarget& t);
// Render thread, after ImGui::Render and before any viewport renders: ImGui's own textures, without queue waits.
// framesInFlight = the backend's ImageCount.
void ProcessImGui(const overlay::FrameTarget& t, uint32_t framesInFlight);
// Device idle, before the ImGui backend shuts down.
void ReleaseGpu();

} // namespace cg::textures
