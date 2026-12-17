#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include <vulkan/vulkan.h>
#include <windows.h>
#include <d3d12.h>

// Shared shader-module patch registry for vkCreateShaderModule and ID3D12Device2::CreatePipelineState.
// A patch matches on the game's original module (size in bytes and FNV-1a 64 hash) and edits the working copy.
// Patches matching the same module run in list order on one working copy; a later entry sees the earlier entries'
// output. When an apply fails it leaves the copy as it was; when the driver refuses the result the original is used.
// Rewrites the DXBC container hash (bytes 4..19); defined in ultrawide_dx12_world.inc.
void DxbcFixChecksum(unsigned char* blob, size_t size);

namespace cg::shaderpatch {

struct VkPatch {
    const char* name;
    size_t size;
    uint64_t hash;
    bool (*apply)(std::vector<uint32_t>& code);
    // Optional. Called after creation: true when the module was created with this patch in it.
    void (*result)(bool accepted);
};

struct DxPatch {
    const char* name;
    size_t size;
    uint64_t hash;
    bool (*apply)(std::vector<unsigned char>& dxbc);
    void (*result)(bool accepted);
};

uint64_t Fnv1a(const void* data, size_t size);

// Fixed after the first call. Install the hooks only when these are true.
bool VkWanted();
bool DxWanted();

VkResult CreateVk(PFN_vkCreateShaderModule next, VkDevice device, const VkShaderModuleCreateInfo* ci,
                  const VkAllocationCallbacks* alloc, VkShaderModule* out);

using CreatePipelineFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID,
                                                       void**);
HRESULT CreateDx(CreatePipelineFn next, ID3D12Device2* device, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid,
                 void** out);

} // namespace cg::shaderpatch
