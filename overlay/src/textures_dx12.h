#pragma once
#include <cstdint>

struct ID3D12Device;
struct ID3D12CommandQueue;

// Plugin images on the DX12 path, same contract as textures.h. Uploads go through an upload heap on the game's
// direct queue; a destroyed image is freed once a fence after its last frame has passed.
namespace cg::textures::dx12 {

uint32_t Create(uint32_t w, uint32_t h, const void* rgba, uint32_t stride);
uint8_t Update(uint32_t handle, const void* rgba, uint32_t stride);
void Destroy(uint32_t handle);
// Render thread, inside the frame. GPU descriptor handle, 0 until the first upload has been submitted.
uint64_t TexId(uint32_t handle);

struct Target {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    bool linear;
};

// Render thread, backend bound, before the frame is built.
void Process(const Target& t);
// Render thread, after ImGui::Render and before the draw data is recorded: ImGui's own textures without the
// backend's queue wait. framesInFlight = the backend's NumFramesInFlight.
void ProcessImGui(const Target& t, uint32_t framesInFlight);
// Queue idle or device removed, before the ImGui backend shuts down and before the descriptor heap goes.
void ReleaseGpu();

} // namespace cg::textures::dx12
