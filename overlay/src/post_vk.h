#pragma once
#include "vkcommon.h"

namespace cg::post::vk {

// Vulkan side of the post filter (post.h), per swapchain. Render thread with the render lock held, except WaitCompile,
// DeviceGone and Destroy, which also run on the game's thread; all of them hold g_chainLock.
struct Swap;

struct Target {
    void* deviceKey;
    VkDevice device;
    VkPhysicalDevice physical;
    uint32_t family;
    VkRenderPass mainPass; // the overlay's swapchain pass: load, store, present layout before and after
    VkFormat format;
    VkExtent2D extent;
    uint32_t images;
    VkImageUsageFlags usage;
    const VkImageView* views; // the overlay's views of the swapchain images, one per image
    const VkFence* fences;    // the overlay's per-image fences
    // For presets: librashader's instance, and the present queue its uploads go to.
    VkInstance instance;
    VkQueue queue;
};

// Before or after the overlay's pass, in the same command buffer, with the image in the present layout. Copies the
// picture out of the swapchain image (or, for Lottes on a sampled swapchain, reads it into the grid) and draws the
// filter back into it through the overlay's pass.
void Record(Swap*& s, const Target& t, VkCommandBuffer cmd, uint32_t index, VkImage image, VkFramebuffer framebuffer);
// The command buffer was not submitted: its timestamps will not be written.
void Disarm(Swap* s, uint32_t index);
// The swapchain's fences are signalled.
void Destroy(Swap*& s);
// Before the layer forgets the device: a running compile still resolves device functions through it.
void WaitCompile(void* deviceKey);
// The device is idle and about to go: its preset chain goes.
void DeviceGone(void* deviceKey);

} // namespace cg::post::vk
