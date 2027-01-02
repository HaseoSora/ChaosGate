#pragma once
#include <cstddef>
#include <cstdint>
#include <vulkan/vulkan.h>

// Smooth Fields: the game's small copies of the frame (the blurred distance in fields) read the frame averaged over
// each copy texel instead of at one spot. The stock GS pipeline is kept and a smoothed twin is built beside it; the
// twin is bound in its place at draw time and rebuilt when a setting changes, so settings apply live.
// The hooks are always in; overlay.ini [smoothfields] enabled=1 at game start only sets the first
// on/off. On, off and settings are live.
namespace cg::smoothfields {

// Whether the pipeline hooks are wanted for this game start (read once).
bool HooksWanted();
// Whether the smoothed twin is bound now.
bool Enabled();
// Live settings from the framework (any thread).
void SetSettings(bool enabled, int taps, float softness);

// Every shader module that reached the driver, with the code it was given (after any shader patch).
void OnShaderModuleCreated(VkDevice device, VkShaderModule mod, const uint32_t* code, size_t codeSize, uint64_t stockHash,
                           size_t stockSize);
void OnShaderModuleDestroyed(VkShaderModule mod);

void OnCreateGraphicsPipelines(VkDevice device, PFN_vkCreateShaderModule createModule,
                               PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateGraphicsPipelines createPipelines,
                               uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkPipeline* pipelines);
// The pipeline to bind in place of the game's (render threads).
VkPipeline ResolvePipeline(VkDevice device, PFN_vkCreateShaderModule createModule,
                           PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateGraphicsPipelines createPipelines,
                           VkPipeline stockPipeline);
void OnDestroyPipeline(VkDevice device, PFN_vkDestroyPipeline destroyPipeline, PFN_vkDestroyShaderModule destroyModule,
                       VkPipeline pipeline);
void OnDeviceDestroyed(VkDevice device, PFN_vkDestroyPipeline destroyPipeline, PFN_vkDestroyShaderModule destroyModule);

} // namespace cg::smoothfields
