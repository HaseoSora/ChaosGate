#pragma once
#include "vkcommon.h"

namespace cg::hudlayer::vk {

// Vulkan side of the HUD layer (hudlayer.h), per swapchain. Render thread with the render lock held.
struct Swap;

struct Target {
    void* deviceKey;
    VkDevice device;
    VkPhysicalDevice physical;
    uint32_t family;
    VkRenderPass mainPass;
    VkFormat format;
    VkExtent2D extent;
    uint32_t images;
};

// Before the main render pass, after the image's fence wait. True when the plan's HUD lists were drawn into the layer;
// the main pass then runs Composite and the plan's sharp lists instead of the full draw data.
bool Record(Swap*& s, const Target& t, VkCommandBuffer cmd, uint32_t index);
// Inside the main pass.
void Composite(Swap* s, VkCommandBuffer cmd);
// GPU timestamps: 2 after the composite (inside the main pass), 3 after the main pass.
void Mark(Swap* s, VkCommandBuffer cmd, uint32_t index, uint32_t at);
// The command buffer was not submitted: its timestamps will not be written.
void Disarm(Swap* s, uint32_t index);
// The swapchain's fences are signalled.
void Destroy(Swap*& s);

} // namespace cg::hudlayer::vk
