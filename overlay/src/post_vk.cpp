#include "post_vk.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "log.h"
#include "overlay.h"
#include "perf.h"
#include "post.h"
#include "post_preset.h"
#include "post_spv.h"

namespace cg::post::vk {
namespace {

#define CG_POST_FUNCS(X) \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceFormatProperties) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler) X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) \
    X(UpdateDescriptorSets) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateShaderModule) X(DestroyShaderModule) \
    X(CreateGraphicsPipelines) X(DestroyPipeline) X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) \
    X(CmdResetQueryPool) X(CmdWriteTimestamp) X(CmdPipelineBarrier) X(CmdCopyImage) X(CmdBeginRenderPass) \
    X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdSetViewport) X(CmdSetScissor) \
    X(CmdDraw) X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(FreeDescriptorSets) X(WaitForFences) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(QueueSubmit) \
    X(CreateFence) X(DestroyFence) X(GetFenceStatus) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) \
    X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CmdCopyBufferToImage)

struct Fns {
#define CG_DECL(n) PFN_vk##n n = nullptr;
    CG_POST_FUNCS(CG_DECL)
#undef CG_DECL
};

// Per image: three for the filter, two for the glow.
constexpr uint32_t kQueries = 5, kGlowQuery = 3;
constexpr uint32_t kSets = 11;
// Grids of different sizes kept at once; more frees them all after the overlay's earlier frames have finished.
constexpr uint32_t kMaxGrids = 4;
constexpr uint32_t kMaxImages = 16;
constexpr VkFormat kGridFormat = VK_FORMAT_R16G16B16A16_SFLOAT, kGlowMapFormat = VK_FORMAT_R8_UNORM;
// Preset input and output. The chain's own passes default to this format, so its last pass needs no second pipeline.
constexpr VkFormat kPresetFormat = VK_FORMAT_R8G8B8A8_UNORM;
// Chain frames whose objects librashader keeps; RecordPreset waits when the GPU falls further behind.
constexpr uint32_t kChainFrames = 8;

static_assert(sizeof(Constants) == 112, "push constants stay within the guaranteed 128 bytes");

// The copy is read as stored, so an sRGB swapchain is copied into its UNORM twin.
VkFormat StoredFormat(VkFormat f, bool* srgb)
{
    *srgb = true;
    switch (f) {
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        *srgb = false;
        return f;
    default: *srgb = false; return VK_FORMAT_UNDEFINED;
    }
}

// A librashader chain built on a detached worker thread: preset parsed, shaders compiled, LUT uploads recorded into
// cb. The render thread frees it once done is set; one still running at exit is leaked. thread is a duplicate of the
// worker's handle, signalled when it ends, also when the process kills it at exit.
struct PresetJob {
    uint32_t gen = 0;
    std::string path, library, why;
    Fns f;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    const preset::Lib* lib = nullptr;
    libra_vk_filter_chain_t chain = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    HANDLE thread = nullptr;
    std::atomic<bool> done{false};
};

constexpr DWORD kJobWaitMs = 120000, kJobSpinMs = 30000, kJobLogMs = 10000;

// A chain dropped while its LUT upload was still on the GPU: freed once the fence signals, or when its device goes.
struct Parked {
    VkDevice device;
    Fns f;
    const preset::Lib* lib;
    libra_vk_filter_chain_t chain;
    VkCommandPool pool;
    VkFence fence;
};
std::vector<Parked> g_parked;

// A device's chain. It does not depend on the swapchain, so a resize keeps it.
struct DeviceChain {
    void* deviceKey = nullptr;
    VkDevice device = VK_NULL_HANDLE;
    Fns f;
    PresetJob* job = nullptr;
    const preset::Lib* lib = nullptr;
    libra_vk_filter_chain_t chain = nullptr;
    uint32_t gen = 0, paramGen = 0;
    // The chain's LUT uploads until their fence signals.
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    // Chain frames recorded and the newest known finished on the GPU.
    uint64_t frames = 0, completed = 0;
    uint32_t inW = 0, inH = 0, outW = 0, outH = 0;
};
// DeviceGone runs after the device is idle.
std::vector<std::unique_ptr<DeviceChain>> g_chains;
// g_chains and g_parked: the render thread, and vkDestroyDevice on the game's thread. Record re-enters Destroy.
std::recursive_mutex g_chainLock;

struct PresetImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
};

// A swapchain's part: the input resize, the chain's input and output, and the pass that shows the output.
struct PresetPass {
    VkRenderPass srcPass = VK_NULL_HANDLE;
    VkPipeline resize = VK_NULL_HANDLE, show = VK_NULL_HANDLE;
    PresetImage src, dst;
    // The newest chain frame recorded with each swapchain image.
    std::vector<uint64_t> imageFrame;
#ifdef CG_TEST
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    bool uploaded = false;
#endif
};

// The glow's images and pipelines; made when the glow is first on.
struct GlowPass {
    bool failed = false;
    // The first pass reads the swapchain image itself, and only the squares with light are copied.
    bool direct = false;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkRenderPass downPass = VK_NULL_HANDLE, tilesPass = VK_NULL_HANDLE, copyPass = VK_NULL_HANDLE;
    VkPipeline down = VK_NULL_HANDLE, blur = VK_NULL_HANDLE, tiles = VK_NULL_HANDLE, lit = VK_NULL_HANDLE, add = VK_NULL_HANDLE,
               alpha = VK_NULL_HANDLE;
    // The two small images, where alpha is not 1, what each square needs, and the picture under the light.
    PresetImage a, b, marked, map, copy;
    VkFramebuffer downFb = VK_NULL_HANDLE;
    // The frame (one per swapchain image, or one for the copy), a, b, and the last pass.
    std::vector<VkDescriptorSet> frame;
    VkDescriptorSet readA = VK_NULL_HANDLE, readB = VK_NULL_HANDLE, over = VK_NULL_HANDLE;
};

} // namespace

struct Swap {
    void* deviceKey = nullptr;
    VkDevice device = VK_NULL_HANDLE;
    Fns f;
    VkFormat format = VK_FORMAT_UNDEFINED, stored = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    VkRenderPass mainPass = VK_NULL_HANDLE;
    uint32_t images = 0;
    bool failed = false, made = false;
    uint32_t gen = 0;

    VkImage copy = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE, gridSampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline scanlines = VK_NULL_HANDLE, lottes = VK_NULL_HANDLE, scanmul = VK_NULL_HANDLE, grid = VK_NULL_HANDLE;
    VkRenderPass gridPass = VK_NULL_HANDLE;
    // Lottes input grids, each exactly its size (the Lottes pass addresses the grid in its own texels), with a descriptor
    // set whose second binding is the grid.
    struct Grid {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer fb = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint32_t w = 0, h = 0;
    };
    std::vector<Grid> grids;
    uint32_t setsUsed = 0;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    bool srgb = false;
    // Sampled swapchain: one set per image whose first binding is that image, for the Lottes grid pass.
    std::vector<VkDescriptorSet> sourceSets;

    VkQueryPool queries = VK_NULL_HANDLE;
    bool timingTried = false;
    uint64_t validMask = 0;
    double period = 1.0;
    std::vector<uint8_t> timed;
    uint32_t armed = UINT32_MAX;

    std::unique_ptr<PresetPass> preset;
    GlowPass glow;
    std::vector<uint8_t> glowTimed;
};

namespace {

bool LoadFns(Swap& s, void* deviceKey)
{
#define CG_LOAD(n) s.f.n = (PFN_vk##n)overlay::BackendLoader("vk" #n, deviceKey); if (!s.f.n) return false;
    CG_POST_FUNCS(CG_LOAD)
#undef CG_LOAD
    return true;
}

void DestroyGrids(Swap& s)
{
    const Fns& f = s.f;
    VkDevice d = s.device;
    for (auto& g : s.grids) {
        if (g.fb) f.DestroyFramebuffer(d, g.fb, nullptr);
        if (g.view) f.DestroyImageView(d, g.view, nullptr);
        if (g.image) f.DestroyImage(d, g.image, nullptr);
        if (g.memory) f.FreeMemory(d, g.memory, nullptr);
        if (g.set && f.FreeDescriptorSets(d, s.pool, 1, &g.set) == VK_SUCCESS)
            s.setsUsed--;
    }
    s.grids.clear();
}

void DestroyImage(Swap& s, PresetImage& img);

void DestroyGlow(Swap& s)
{
    GlowPass& p = s.glow;
    for (VkPipeline x : {p.down, p.blur, p.tiles, p.lit, p.add, p.alpha})
        if (x) s.f.DestroyPipeline(s.device, x, nullptr);
    if (p.downFb) s.f.DestroyFramebuffer(s.device, p.downFb, nullptr);
    for (PresetImage* x : {&p.a, &p.b, &p.marked, &p.map, &p.copy})
        DestroyImage(s, *x);
    for (VkRenderPass x : {p.downPass, p.tilesPass, p.copyPass})
        if (x) s.f.DestroyRenderPass(s.device, x, nullptr);
    if (p.pool) s.f.DestroyDescriptorPool(s.device, p.pool, nullptr);
    if (p.layout) s.f.DestroyPipelineLayout(s.device, p.layout, nullptr);
    if (p.setLayout) s.f.DestroyDescriptorSetLayout(s.device, p.setLayout, nullptr);
    p = GlowPass{};
}

void DestroyObjects(Swap& s)
{
    const Fns& f = s.f;
    VkDevice d = s.device;
    DestroyGlow(s);
    if (s.scanlines) f.DestroyPipeline(d, s.scanlines, nullptr);
    if (s.lottes) f.DestroyPipeline(d, s.lottes, nullptr);
    if (s.scanmul) f.DestroyPipeline(d, s.scanmul, nullptr);
    if (s.grid) f.DestroyPipeline(d, s.grid, nullptr);
    DestroyGrids(s);
    if (s.gridPass) f.DestroyRenderPass(d, s.gridPass, nullptr);
    s.gridPass = VK_NULL_HANDLE;
    s.grid = VK_NULL_HANDLE;
    if (s.layout) f.DestroyPipelineLayout(d, s.layout, nullptr);
    if (s.pool) f.DestroyDescriptorPool(d, s.pool, nullptr);
    if (s.setLayout) f.DestroyDescriptorSetLayout(d, s.setLayout, nullptr);
    if (s.sampler) f.DestroySampler(d, s.sampler, nullptr);
    if (s.gridSampler) f.DestroySampler(d, s.gridSampler, nullptr);
    if (s.view) f.DestroyImageView(d, s.view, nullptr);
    if (s.copy) f.DestroyImage(d, s.copy, nullptr);
    if (s.memory) f.FreeMemory(d, s.memory, nullptr);
    if (s.queries) f.DestroyQueryPool(d, s.queries, nullptr);
    s.scanlines = s.lottes = s.scanmul = VK_NULL_HANDLE;
    s.layout = VK_NULL_HANDLE;
    s.pool = VK_NULL_HANDLE;
    s.set = VK_NULL_HANDLE;
    s.setLayout = VK_NULL_HANDLE;
    s.sampler = s.gridSampler = VK_NULL_HANDLE;
    s.view = VK_NULL_HANDLE;
    s.copy = VK_NULL_HANDLE;
    s.memory = VK_NULL_HANDLE;
    s.queries = VK_NULL_HANDLE;
    s.timed.clear();
    s.glowTimed.clear();
}

bool BindMemory(Swap& s, VkPhysicalDevice physical, VkImage image, VkDeviceMemory* memory)
{
    const Fns& f = s.f;
    VkMemoryRequirements req{};
    f.GetImageMemoryRequirements(s.device, image, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    f.GetPhysicalDeviceMemoryProperties(physical, &mp);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = i;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
        if (req.memoryTypeBits & (1u << i))
            type = i;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || f.AllocateMemory(s.device, &ai, nullptr, memory) != VK_SUCCESS) {
        *memory = VK_NULL_HANDLE;
        return false;
    }
    return f.BindImageMemory(s.device, image, *memory, 0) == VK_SUCCESS;
}

bool MakeCopy(Swap& s, VkPhysicalDevice physical)
{
    const Fns& f = s.f;
    VkFormatProperties fp{};
    f.GetPhysicalDeviceFormatProperties(physical, s.stored, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((fp.optimalTilingFeatures & need) != need)
        return false;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = s.stored;
    ii.extent = {s.extent.width, s.extent.height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (f.CreateImage(s.device, &ii, nullptr, &s.copy) != VK_SUCCESS) {
        s.copy = VK_NULL_HANDLE;
        return false;
    }
    if (!BindMemory(s, physical, s.copy, &s.memory))
        return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = s.copy;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = s.stored;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (f.CreateImageView(s.device, &vi, nullptr, &s.view) != VK_SUCCESS) {
        s.view = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

struct GlowStage {
    VkPipelineLayout layout;
    bool tiles = false;   // draws squares (post_glow_tile.vert) instead of the whole area
    bool alpha = false;   // writes alpha only
    uint32_t targets = 1;
};

VkPipeline MakePipeline(Swap& s, const uint32_t* frag, size_t fragSize, VkRenderPass pass, bool multiply = false, const GlowStage* glow = nullptr)
{
    const Fns& f = s.f;
    VkShaderModule vert = VK_NULL_HANDLE, fm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    const bool tiles = glow && glow->tiles;
    vi.codeSize = tiles ? sizeof(kPostGlowTileVert) : sizeof(kPostVert);
    vi.pCode = tiles ? kPostGlowTileVert : kPostVert;
    VkShaderModuleCreateInfo fi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fi.codeSize = fragSize;
    fi.pCode = frag;
    VkPipeline out = VK_NULL_HANDLE;
    if (f.CreateShaderModule(s.device, &vi, nullptr, &vert) == VK_SUCCESS && f.CreateShaderModule(s.device, &fi, nullptr, &fm) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vert;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fm;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend[2]{};
        VkPipelineColorBlendAttachmentState& ba = blend[0];
        ba.colorWriteMask = glow && glow->alpha ? VK_COLOR_COMPONENT_A_BIT : VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        if (multiply) {
            ba.blendEnable = VK_TRUE;
            ba.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            ba.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;
            ba.colorBlendOp = VK_BLEND_OP_ADD;
            ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            ba.alphaBlendOp = VK_BLEND_OP_ADD;
        }
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blend[1] = ba;
        cb.attachmentCount = glow ? glow->targets : 1;
        cb.pAttachments = blend;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.stageCount = 2;
        gi.pStages = stages;
        gi.pVertexInputState = &vin;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vp;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pColorBlendState = &cb;
        gi.pDynamicState = &ds;
        gi.layout = glow ? glow->layout : s.layout;
        gi.renderPass = pass;
        gi.subpass = 0;
        if (f.CreateGraphicsPipelines(s.device, VK_NULL_HANDLE, 1, &gi, nullptr, &out) != VK_SUCCESS)
            out = VK_NULL_HANDLE;
    }
    if (vert)
        f.DestroyShaderModule(s.device, vert, nullptr);
    if (fm)
        f.DestroyShaderModule(s.device, fm, nullptr);
    return out;
}

// first: the view the first binding shows, else the copy.
bool NewSet(Swap& s, VkImageView gridView, VkDescriptorSet* out, VkImageView first = VK_NULL_HANDLE)
{
    const Fns& f = s.f;
    if (s.setsUsed == kSets)
        return false;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = s.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s.setLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (f.AllocateDescriptorSets(s.device, &ai, &set) != VK_SUCCESS)
        return false;
    s.setsUsed++;
    VkDescriptorImageInfo img[2] = {{VK_NULL_HANDLE, first ? first : s.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                    {VK_NULL_HANDLE, gridView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet w[2]{};
    for (uint32_t i = 0; i < 2; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &img[i];
    }
    f.UpdateDescriptorSets(s.device, 2, w, 0, nullptr);
    *out = set;
    return true;
}

// An offscreen pass whose image a later pass samples. preset: librashader also filters it linearly and copies it for
// its history. second: another image of the same size. inVertex: vertex shaders read it.
bool MakeTargetPass(Swap& s, VkFormat format, bool preset, VkRenderPass* out, VkFormat second = VK_FORMAT_UNDEFINED, bool inVertex = false)
{
    VkFormatProperties fp{};
    s.f.GetPhysicalDeviceFormatProperties(s.physical, format, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                      (preset ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0);
    if ((fp.optimalTilingFeatures & need) != need)
        return false;
    const VkPipelineStageFlags readers = (inVertex ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) | (preset ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0);
    VkAttachmentDescription both[2]{};
    VkAttachmentDescription& a = both[0];
    a.format = format;
    a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    both[1] = a;
    both[1].format = second;
    const uint32_t count = second == VK_FORMAT_UNDEFINED ? 1 : 2;
    const VkAttachmentReference ref[2] = {{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = count;
    sp.pColorAttachments = ref;
    // In: an earlier frame read the image. Out: this frame reads it.
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = readers;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0;
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstStageMask = readers;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | (preset ? VK_ACCESS_TRANSFER_READ_BIT : 0);
    VkRenderPassCreateInfo ri{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ri.attachmentCount = count;
    ri.pAttachments = both;
    ri.subpassCount = 1;
    ri.pSubpasses = &sp;
    ri.dependencyCount = 2;
    ri.pDependencies = dep;
    if (s.f.CreateRenderPass(s.device, &ri, nullptr, out) != VK_SUCCESS) {
        *out = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

void MakeSourceSets(Swap& s, const VkImageView* views)
{
    std::vector<VkDescriptorSet> sets(s.images, VK_NULL_HANDLE);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = s.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s.setLayout;
    for (uint32_t i = 0; i < s.images; i++) {
        if (!views[i] || s.f.AllocateDescriptorSets(s.device, &ai, &sets[i]) != VK_SUCCESS)
            return;
        VkDescriptorImageInfo img{VK_NULL_HANDLE, views[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w[2]{};
        for (uint32_t b = 0; b < 2; b++) {
            w[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[b].dstSet = sets[i];
            w[b].dstBinding = b;
            w[b].descriptorCount = 1;
            w[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[b].pImageInfo = &img;
        }
        s.f.UpdateDescriptorSets(s.device, 2, w, 0, nullptr);
    }
    s.sourceSets = sets;
}

// A grid of at least w x h, with its descriptor set current.
// This frame's fence was waited before recording; the others cover every earlier frame of the overlay.
bool WaitOthers(Swap& s, const Target& t, uint32_t index)
{
    std::vector<VkFence> wait;
    for (uint32_t i = 0; i < t.images; i++)
        if (i != index && t.fences[i])
            wait.push_back(t.fences[i]);
    return wait.empty() || s.f.WaitForFences(s.device, (uint32_t)wait.size(), wait.data(), VK_TRUE, 2000000000ull) == VK_SUCCESS;
}

// The grid of exactly w x h, or nullptr.
const Swap::Grid* EnsureGrid(Swap& s, const Target& t, uint32_t index, uint32_t w, uint32_t h)
{
    for (const auto& g : s.grids)
        if (g.w == w && g.h == h)
            return &g;
    const Fns& f = s.f;
    if (s.grids.size() >= kMaxGrids) {
        if (!WaitOthers(s, t, index))
            return nullptr;
        DestroyGrids(s);
    }
    Swap::Grid g;
    g.w = w;
    g.h = h;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = kGridFormat;
    ii.extent = {g.w, g.h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool ok = f.CreateImage(s.device, &ii, nullptr, &g.image) == VK_SUCCESS;
    if (!ok)
        g.image = VK_NULL_HANDLE;
    ok = ok && BindMemory(s, s.physical, g.image, &g.memory);
    if (ok) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = g.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = kGridFormat;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ok = f.CreateImageView(s.device, &vi, nullptr, &g.view) == VK_SUCCESS;
        if (!ok)
            g.view = VK_NULL_HANDLE;
    }
    if (ok) {
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = s.gridPass;
        fi.attachmentCount = 1;
        fi.pAttachments = &g.view;
        fi.width = g.w;
        fi.height = g.h;
        fi.layers = 1;
        ok = f.CreateFramebuffer(s.device, &fi, nullptr, &g.fb) == VK_SUCCESS;
        if (!ok)
            g.fb = VK_NULL_HANDLE;
    }
    ok = ok && NewSet(s, g.view, &g.set);
    s.grids.push_back(g);
    return ok ? &s.grids.back() : nullptr;
}

bool MakePipelines(Swap& s)
{
    const Fns& f = s.f;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    if (f.CreateSampler(s.device, &si, nullptr, &s.sampler) != VK_SUCCESS) {
        s.sampler = VK_NULL_HANDLE;
        return false;
    }
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (f.CreateSampler(s.device, &si, nullptr, &s.gridSampler) != VK_SUCCESS) {
        s.gridSampler = VK_NULL_HANDLE;
        return false;
    }
    VkDescriptorSetLayoutBinding b[2]{};
    for (uint32_t i = 0; i < 2; i++) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        b[i].pImmutableSamplers = i == 0 ? &s.sampler : &s.gridSampler;
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 2;
    li.pBindings = b;
    if (f.CreateDescriptorSetLayout(s.device, &li, nullptr, &s.setLayout) != VK_SUCCESS) {
        s.setLayout = VK_NULL_HANDLE;
        return false;
    }
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * (kSets + kMaxImages)};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pi.maxSets = kSets + kMaxImages;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    if (f.CreateDescriptorPool(s.device, &pi, nullptr, &s.pool) != VK_SUCCESS) {
        s.pool = VK_NULL_HANDLE;
        return false;
    }
    // Until a grid exists the second binding shows the copy; only the Lottes pass reads it.
    if (!NewSet(s, s.view, &s.set))
        return false;
    VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Constants)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &s.setLayout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (f.CreatePipelineLayout(s.device, &pl, nullptr, &s.layout) != VK_SUCCESS) {
        s.layout = VK_NULL_HANDLE;
        return false;
    }
    if (!MakeTargetPass(s, kGridFormat, false, &s.gridPass))
        return false;
    s.scanlines = MakePipeline(s, kPostScanlinesFrag, sizeof(kPostScanlinesFrag), s.mainPass);
    s.lottes = MakePipeline(s, kPostLottesFrag, sizeof(kPostLottesFrag), s.mainPass);
    s.scanmul = MakePipeline(s, kPostScanMulFrag, sizeof(kPostScanMulFrag), s.mainPass, true);
    s.grid = MakePipeline(s, kPostGridFrag, sizeof(kPostGridFrag), s.gridPass);
    return s.scanlines && s.lottes && s.scanmul && s.grid;
}

void MakeQueries(Swap& s, VkPhysicalDevice physical, uint32_t family)
{
    s.timingTried = true;
    uint32_t n = 0;
    s.f.GetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> fams(n);
    s.f.GetPhysicalDeviceQueueFamilyProperties(physical, &n, fams.data());
    VkPhysicalDeviceProperties props{};
    s.f.GetPhysicalDeviceProperties(physical, &props);
    const uint32_t bits = family < n ? fams[family].timestampValidBits : 0;
    if (!bits || props.limits.timestampPeriod <= 0.0f) {
        Log("post filter: the queue has no timestamps; GPU times are not measured");
        return;
    }
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = s.images * kQueries;
    if (s.f.CreateQueryPool(s.device, &qi, nullptr, &s.queries) != VK_SUCCESS) {
        s.queries = VK_NULL_HANDLE;
        Log("post filter: no timestamp pool; GPU times are not measured");
        return;
    }
    s.validMask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    s.period = props.limits.timestampPeriod;
    s.timed.assign(s.images, 0);
    s.glowTimed.assign(s.images, 0);
}

void Fail(Swap& s, const char* why)
{
    s.failed = true;
    post::BackendFailed(why);
}

Swap* Ensure(Swap*& s, const Target& t)
{
    // Resources are freed with the swapchain (layer.cpp), never inside a frame being recorded.
    if (s && !s->failed && (s->deviceKey != t.deviceKey || s->format != t.format || s->extent.width != t.extent.width ||
                            s->extent.height != t.extent.height || s->mainPass != t.mainPass || s->images != t.images))
        Fail(*s, "the swapchain changed under it");
    if (!s) {
        s = new Swap();
        s->deviceKey = t.deviceKey;
        s->device = t.device;
        s->format = t.format;
        s->extent = t.extent;
        s->mainPass = t.mainPass;
        s->images = t.images;
        s->physical = t.physical;
        s->gen = post::Generation();
        bool srgb = false;
        s->stored = StoredFormat(t.format, &srgb);
        s->srgb = srgb;
        if (!(t.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
            s->failed = true;
            post::BackendUnsupported("the swapchain images cannot be copied");
        } else if (s->stored == VK_FORMAT_UNDEFINED) {
            s->failed = true;
            post::BackendUnsupported("the swapchain format is not supported");
        } else if (!LoadFns(*s, t.deviceKey))
            Fail(*s, "Vulkan functions missing");
    }
    if (!s->failed && !s->made) {
        s->made = true;
        const ULONGLONG t0 = GetTickCount64();
        if (!MakeCopy(*s, t.physical) || !MakePipelines(*s)) {
            DestroyObjects(*s);
            Fail(*s, "its Vulkan resources could not be made");
        } else {
            if ((t.usage & VK_IMAGE_USAGE_SAMPLED_BIT) && t.views && t.images <= kMaxImages)
                MakeSourceSets(*s, t.views);
            Log("post filter: Vulkan objects made in %llu ms (%s read)", GetTickCount64() - t0, s->sourceSets.empty() ? "copy" : "direct");
        }
    }
    return s->failed ? nullptr : s;
}

void ReadTimes(Swap& s, uint32_t index)
{
    if (!s.queries || index >= s.timed.size())
        return;
    auto ns = [&](uint64_t a, uint64_t b) { return (uint64_t)((double)((b - a) & s.validMask) * s.period); };
    uint64_t q[kGlowQuery] = {};
    if (s.glowTimed[index] && s.f.GetQueryPoolResults(s.device, s.queries, index * kQueries + kGlowQuery, 2, sizeof(uint64_t) * 2, q,
                                                      sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        perf::glowNs.Add(ns(q[0], q[1]));
    s.glowTimed[index] = 0;
    if (!s.timed[index])
        return;
    s.timed[index] = 0;
    if (s.f.GetQueryPoolResults(s.device, s.queries, index * kQueries, kGlowQuery, sizeof(q), q, sizeof(uint64_t),
                                VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    perf::postCopyNs.Add(ns(q[0], q[1]));
    perf::postFilterNs.Add(ns(q[1], q[2]));
    perf::postTotalNs.Add(ns(q[0], q[2]));
}

void Stamp(Swap& s, VkCommandBuffer cmd, uint32_t index, uint32_t at)
{
    // Bottom of pipe: written once all earlier work in the queue is done, so the game's frame is not counted.
    s.f.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.queries, index * kQueries + at);
}

VkImageMemoryBarrier ImageBarrier(VkImage image, VkAccessFlags src, VkAccessFlags dst, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return b;
}

// Copies the picture of the finished frame into the copy image and leaves both ready for the filter pass.
bool CopyPicture(Swap& s, VkCommandBuffer cmd, VkImage image, const Plan& plan)
{
    const Fns& f = s.f;
    const int32_t W = (int32_t)s.extent.width, H = (int32_t)s.extent.height;
    // Only the picture is copied, with a pixel of margin for the bilinear taps at its edge.
    const int32_t x0 = std::clamp((int32_t)std::floor(std::min(plan.px, plan.sx)) - 1, 0, W);
    const int32_t y0 = std::clamp((int32_t)std::floor(std::min(plan.py, plan.sy)) - 1, 0, H);
    const int32_t x1 = std::clamp((int32_t)std::ceil(std::max(plan.px + plan.pw, plan.sx + plan.sw)) + 1, 0, W);
    const int32_t y1 = std::clamp((int32_t)std::ceil(std::max(plan.py + plan.ph, plan.sy + plan.sh)) + 1, 0, H);
    if (x1 <= x0 || y1 <= y0)
        return false;
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffset = region.dstOffset = {x0, y0, 0};
    region.extent = {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1};

    // The overlay's pass left the image in the present layout. The copy image was last read by an earlier frame's
    // filter on this queue.
    VkImageMemoryBarrier toCopy[2] = {
        ImageBarrier(image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
        ImageBarrier(s.copy, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
    };
    f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, toCopy);
    f.CmdCopyImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    // Back to the present layout the overlay's pass starts from; the transfer read must finish before it is drawn over.
    VkImageMemoryBarrier toDraw[2] = {
        ImageBarrier(image, 0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR),
        ImageBarrier(s.copy, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
    };
    f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, 2, toDraw);
    return true;
}

// ---------------------------------------------------------------- presets (post_preset.h)

void RunJob(PresetJob* j)
{
    std::string why;
    j->lib = preset::Load(j->library, false, &why);
    libra_shader_preset_t pre = nullptr;
    if (j->lib && preset::Parse(*j->lib, j->path, &pre, &why)) {
        const Fns& f = j->f;
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = j->family;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        bool ok = f.CreateCommandPool(j->device, &pi, nullptr, &j->pool) == VK_SUCCESS;
        if (!ok)
            j->pool = VK_NULL_HANDLE;
        ai.commandPool = j->pool;
        // AllocateCommandBuffers comes from the overlay's loader, which sets the dispatch pointer.
        ok = ok && f.AllocateCommandBuffers(j->device, &ai, &j->cb) == VK_SUCCESS && f.BeginCommandBuffer(j->cb, &bi) == VK_SUCCESS;
        if (!ok) {
            why = "A command buffer for the preset could not be made.";
        } else {
            libra_device_vk_t d{j->physical, j->instance, j->device, j->queue, &overlay::PresetInstanceProc};
            filter_chain_vk_opt_t o{};
            o.version = j->lib->api;
            o.frames_in_flight = kChainFrames;
            const ULONGLONG t0 = GetTickCount64();
            if (preset::Ok(*j->lib, j->lib->vkCreate(&pre, d, j->cb, &o, &j->chain), &why)) {
                if (f.EndCommandBuffer(j->cb) != VK_SUCCESS) {
                    j->lib->vkFree(&j->chain);
                    why = "The preset's command buffer could not be closed.";
                } else
                    Log("post filter: preset compiled for Vulkan in %llu ms", GetTickCount64() - t0);
            }
        }
        if (pre)
            j->lib->presetFree(&pre);
    }
    if (!j->chain)
        j->why = why;
    j->done.store(true, std::memory_order_release);
}

// Render thread, once done is set. The job's chain is never used: its upload was not submitted.
void FreeJob(PresetJob*& j)
{
    if (j->chain)
        j->lib->vkFree(&j->chain);
    if (j->pool)
        j->f.DestroyCommandPool(j->device, j->pool, nullptr);
    if (j->thread)
        CloseHandle(j->thread);
    delete j;
    j = nullptr;
}

// Render thread. device: free its parked chains whatever their fences say (the device is idle).
void FreeParked(VkDevice device = VK_NULL_HANDLE)
{
    for (size_t i = 0; i < g_parked.size();) {
        Parked& k = g_parked[i];
        if (k.device != device && k.f.GetFenceStatus(k.device, k.fence) == VK_NOT_READY) {
            i++;
            continue;
        }
        k.f.DestroyFence(k.device, k.fence, nullptr);
        if (k.pool)
            k.f.DestroyCommandPool(k.device, k.pool, nullptr);
        if (k.chain)
            k.lib->vkFree(&k.chain);
        g_parked[i] = g_parked.back();
        g_parked.pop_back();
    }
}

// The GPU is done with the chain's frames; an upload still running parks the chain instead of waiting.
void DropChain(DeviceChain& c)
{
    if (c.fence && c.f.GetFenceStatus(c.device, c.fence) == VK_NOT_READY) {
        try {
            g_parked.push_back({c.device, c.f, c.lib, c.chain, c.pool, c.fence});
        } catch (...) {
            // Without memory to park it the chain leaks rather than go under the GPU.
        }
        c.fence = VK_NULL_HANDLE;
        c.pool = VK_NULL_HANDLE;
        c.chain = nullptr;
    }
    if (c.fence)
        c.f.DestroyFence(c.device, c.fence, nullptr);
    if (c.pool)
        c.f.DestroyCommandPool(c.device, c.pool, nullptr);
    if (c.chain)
        c.lib->vkFree(&c.chain);
    c.fence = VK_NULL_HANDLE;
    c.pool = VK_NULL_HANDLE;
    c.cb = VK_NULL_HANDLE;
    c.chain = nullptr;
    c.inW = c.inH = c.outW = c.outH = 0;
}

DeviceChain* FindChain(void* deviceKey)
{
    for (auto& c : g_chains)
        if (c->deviceKey == deviceKey)
            return c.get();
    return nullptr;
}

void DestroyImage(Swap& s, PresetImage& img)
{
    const Fns& f = s.f;
    if (img.fb) f.DestroyFramebuffer(s.device, img.fb, nullptr);
    if (img.view) f.DestroyImageView(s.device, img.view, nullptr);
    if (img.image) f.DestroyImage(s.device, img.image, nullptr);
    if (img.memory) f.FreeMemory(s.device, img.memory, nullptr);
    if (img.set && f.FreeDescriptorSets(s.device, s.pool, 1, &img.set) == VK_SUCCESS)
        s.setsUsed--;
    img = PresetImage{};
}

void DropImages(Swap& s, PresetPass& p)
{
    DestroyImage(s, p.src);
    DestroyImage(s, p.dst);
#ifdef CG_TEST
    if (p.staging) s.f.DestroyBuffer(s.device, p.staging, nullptr);
    if (p.stagingMemory) s.f.FreeMemory(s.device, p.stagingMemory, nullptr);
    p.staging = VK_NULL_HANDLE;
    p.stagingMemory = VK_NULL_HANDLE;
    p.uploaded = false;
#endif
}

// The swapchain's fences are signalled, so every chain frame recorded so far has finished.
void DestroyPresetPass(Swap& s)
{
    if (!s.preset)
        return;
    PresetPass& p = *s.preset;
    DropImages(s, p);
    if (p.resize) s.f.DestroyPipeline(s.device, p.resize, nullptr);
    if (p.show) s.f.DestroyPipeline(s.device, p.show, nullptr);
    if (p.srcPass) s.f.DestroyRenderPass(s.device, p.srcPass, nullptr);
    s.preset.reset();
    if (DeviceChain* c = FindChain(s.deviceKey))
        c->completed = c->frames;
}

// The filter is off or another kind: the chain and images go once earlier frames are done; a finished compile is dropped.
void ReleasePreset(Swap& s, const Target& t, uint32_t index)
{
    DeviceChain* c = FindChain(t.deviceKey);
    if (c && c->job && c->job->done.load(std::memory_order_acquire))
        FreeJob(c->job);
    FreeParked();
    PresetPass& p = *s.preset;
    if (!(c && c->chain) && !p.src.image && !p.dst.image)
        return;
    if (!WaitOthers(s, t, index))
        return;
    if (c && c->chain) {
        DropChain(*c);
        c->completed = c->frames;
    }
    DropImages(s, p);
}

void Start(DeviceChain& c, const Target& t, const preset::Request& req)
{
    PresetJob* j = new (std::nothrow) PresetJob();
    if (!j) {
        preset::Report(req.gen, preset::kFailed, "No memory for the preset compile.");
        return;
    }
    j->gen = req.gen;
    j->path = req.path;
    j->library = req.library;
    j->f = c.f;
    j->instance = t.instance;
    j->physical = t.physical;
    j->device = t.device;
    j->queue = t.queue;
    j->family = t.family;
    preset::Report(req.gen, preset::kLoading, "Loading the preset.");
    try {
        std::thread th(RunJob, j);
        const HANDLE self = GetCurrentProcess();
        if (!DuplicateHandle(self, th.native_handle(), self, &j->thread, SYNCHRONIZE, FALSE, 0))
            j->thread = nullptr;
        th.detach();
    } catch (...) {
        if (j->thread)
            CloseHandle(j->thread);
        delete j;
        preset::Report(req.gen, preset::kFailed, "No thread for the preset compile.");
        return;
    }
    c.job = j;
}

// The device's chain for the current request once its uploads have finished, else nullptr (building or failed).
DeviceChain* ReadyChain(Swap& s, const Target& t, uint32_t index)
{
    DeviceChain* c = FindChain(t.deviceKey);
    if (!c) {
        g_chains.push_back(std::make_unique<DeviceChain>());
        c = g_chains.back().get();
        c->deviceKey = t.deviceKey;
        c->device = t.device;
        c->f = s.f;
    }
    const preset::Request& req = preset::Current();
    FreeParked();
    if (c->job && c->job->done.load(std::memory_order_acquire)) {
        PresetJob& j = *c->job;
        if (j.chain && j.gen == req.gen && !c->chain) {
            c->chain = j.chain;
            c->lib = j.lib;
            c->gen = j.gen;
            c->paramGen = req.paramGen - 1;
            c->pool = j.pool;
            c->cb = j.cb;
            j.chain = nullptr;
            j.pool = VK_NULL_HANDLE;
        } else if (!j.chain)
            preset::Report(j.gen, preset::kFailed, j.why.c_str());
        FreeJob(c->job);
    }
    if (c->chain && c->gen != req.gen) {
        if (!WaitOthers(s, t, index))
            return nullptr;
        DropChain(*c);
        c->completed = c->frames;
    }
    if (!c->chain) {
        if (!c->job && preset::State() != preset::kFailed && preset::MayCompile(req.gen))
            Start(*c, t, req);
        return nullptr;
    }
    if (c->cb) {
        const Fns& f = c->f;
        if (!c->fence) {
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &c->cb;
            // The present call that records this frame holds the queue.
            if (f.CreateFence(c->device, &fi, nullptr, &c->fence) != VK_SUCCESS) {
                c->fence = VK_NULL_HANDLE;
                preset::Report(c->gen, preset::kFailed, "The preset's textures could not be uploaded.");
                DropChain(*c);
            } else if (f.QueueSubmit(t.queue, 1, &si, c->fence) != VK_SUCCESS) {
                f.DestroyFence(c->device, c->fence, nullptr);
                c->fence = VK_NULL_HANDLE;
                preset::Report(c->gen, preset::kFailed, "The preset's textures could not be uploaded.");
                DropChain(*c);
            }
            return nullptr;
        }
        if (f.GetFenceStatus(c->device, c->fence) != VK_SUCCESS)
            return nullptr;
        f.DestroyFence(c->device, c->fence, nullptr);
        f.DestroyCommandPool(c->device, c->pool, nullptr);
        c->fence = VK_NULL_HANDLE;
        c->pool = VK_NULL_HANDLE;
        c->cb = VK_NULL_HANDLE;
        preset::Report(c->gen, preset::kReady, nullptr);
    }
    if (c->paramGen != req.paramGen) {
        c->paramGen = req.paramGen;
        preset::ApplyParams(*c->lib, &c->chain, c->lib->vkSetParam, req);
    }
    return c;
}

bool MakePresetObjects(Swap& s, PresetPass& p)
{
    if (!MakeTargetPass(s, kPresetFormat, true, &p.srcPass))
        return false;
    p.resize = MakePipeline(s, kPostResizeFrag, sizeof(kPostResizeFrag), p.srcPass);
    p.show = MakePipeline(s, kPostShowFrag, sizeof(kPostShowFrag), s.mainPass);
    p.imageFrame.assign(s.images, 0);
    return p.resize && p.show;
}

// pass: the image is drawn to through it. set: the show pass reads it.
bool EnsureImage(Swap& s, const Target& t, uint32_t index, PresetImage& img, uint32_t w, uint32_t h, VkImageUsageFlags usage,
                 VkRenderPass pass, bool set, VkFormat format = kPresetFormat)
{
    if (img.image && img.w == w && img.h == h)
        return true;
    if (img.image) {
        if (!WaitOthers(s, t, index))
            return false;
        DestroyImage(s, img);
    }
    const Fns& f = s.f;
    img.w = w;
    img.h = h;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool ok = f.CreateImage(s.device, &ii, nullptr, &img.image) == VK_SUCCESS;
    if (!ok)
        img.image = VK_NULL_HANDLE;
    ok = ok && BindMemory(s, s.physical, img.image, &img.memory);
    if (ok) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = img.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ok = f.CreateImageView(s.device, &vi, nullptr, &img.view) == VK_SUCCESS;
        if (!ok)
            img.view = VK_NULL_HANDLE;
    }
    if (ok && pass) {
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = pass;
        fi.attachmentCount = 1;
        fi.pAttachments = &img.view;
        fi.width = w;
        fi.height = h;
        fi.layers = 1;
        ok = f.CreateFramebuffer(s.device, &fi, nullptr, &img.fb) == VK_SUCCESS;
        if (!ok)
            img.fb = VK_NULL_HANDLE;
    }
    if (ok && set)
        ok = NewSet(s, img.view, &img.set, img.view);
    if (!ok)
        DestroyImage(s, img);
    return ok;
}

#ifdef CG_TEST
// The test picture goes into the chain's input once per input image.
bool UploadTestPicture(Swap& s, VkCommandBuffer cmd, PresetPass& p)
{
    const preset::TestInput& in = preset::TestPicture();
    if (in.rgba.empty() || in.w != p.src.w || in.h != p.src.h)
        return false;
    if (p.uploaded)
        return true;
    const Fns& f = s.f;
    if (!p.staging) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = in.rgba.size();
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (f.CreateBuffer(s.device, &bi, nullptr, &p.staging) != VK_SUCCESS)
            return p.staging = VK_NULL_HANDLE, false;
        VkMemoryRequirements req{};
        f.GetBufferMemoryRequirements(s.device, p.staging, &req);
        VkPhysicalDeviceMemoryProperties mp{};
        f.GetPhysicalDeviceMemoryProperties(s.physical, &mp);
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
            if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
                type = i;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        void* map = nullptr;
        if (type == UINT32_MAX || f.AllocateMemory(s.device, &ai, nullptr, &p.stagingMemory) != VK_SUCCESS ||
            f.BindBufferMemory(s.device, p.staging, p.stagingMemory, 0) != VK_SUCCESS ||
            f.MapMemory(s.device, p.stagingMemory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS)
            return false;
        memcpy(map, in.rgba.data(), in.rgba.size());
        f.UnmapMemory(s.device, p.stagingMemory);
    }
    VkImageMemoryBarrier b = ImageBarrier(p.src.image, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {in.w, in.h, 1};
    f.CmdCopyBufferToImage(cmd, p.staging, p.src.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    b = ImageBarrier(p.src.image, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &b);
    p.uploaded = true;
    return true;
}
#endif

// Resize the picture into the chain's input, run the chain into its output, and draw that over the output area.
void RecordPreset(Swap& s, const Target& t, VkCommandBuffer cmd, uint32_t index, VkImage image, VkFramebuffer framebuffer,
                  const Plan& plan)
{
    if (!s.preset)
        s.preset = std::make_unique<PresetPass>();
    PresetPass& p = *s.preset;
    DeviceChain* c = ReadyChain(s, t, index);
    if (!c)
        return;
    perf::Scoped recorded{perf::presetRecord};
    const Fns& f = s.f;
    if (!p.srcPass && !MakePresetObjects(s, p)) {
        Fail(s, "its preset objects could not be made");
        return;
    }
    if (index < p.imageFrame.size())
        c->completed = std::max(c->completed, p.imageFrame[index]);
    const uint32_t outW = (uint32_t)plan.pw, outH = (uint32_t)plan.ph;
    // The chain remakes its own targets when a size changes; earlier frames finish with them first.
    if (plan.gridW != c->inW || plan.gridH != c->inH || outW != c->outW || outH != c->outH) {
        if (c->frames > c->completed && !WaitOthers(s, t, index))
            return;
        c->completed = c->frames;
    }
    if (!EnsureImage(s, t, index, p.src, plan.gridW, plan.gridH,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                     p.srcPass, false) ||
        !EnsureImage(s, t, index, p.dst, outW, outH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_NULL_HANDLE, true)) {
        Fail(s, "its preset images could not be made");
        return;
    }
#ifdef CG_TEST
    if (p.src.w != c->inW || p.src.h != c->inH)
        p.uploaded = false;
#endif
    c->inW = plan.gridW;
    c->inH = plan.gridH;
    c->outW = outW;
    c->outH = outH;
    // librashader frees what it made for a frame kChainFrames frames later, when it records that one.
    const uint64_t next = c->frames + 1;
    if (next > kChainFrames && c->completed + kChainFrames < next) {
        if (!WaitOthers(s, t, index))
            return;
        c->completed = c->frames;
    }

    const bool timing = s.queries != VK_NULL_HANDLE;
    if (timing) {
        f.CmdResetQueryPool(cmd, s.queries, index * kQueries, kGlowQuery);
        Stamp(s, cmd, index, 0);
        s.timed[index] = 1;
        s.armed = index;
    }
    Constants push;
    Fill(push, plan, s.extent.width, s.extent.height);
    bool fed = false;
#ifdef CG_TEST
    fed = UploadTestPicture(s, cmd, p);
#endif
    if (!fed) {
        const bool direct = !s.sourceSets.empty();
        if (!direct && !CopyPicture(s, cmd, image, plan)) {
            if (timing)
                s.timed[index] = 0;
            return;
        }
        push.warp[2] = direct && s.srgb ? 1.0f : 0.0f;
        if (direct) {
            VkImageMemoryBarrier toRead = ImageBarrier(image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                                       VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &toRead);
        }
        VkRenderPassBeginInfo gbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        gbi.renderPass = p.srcPass;
        gbi.framebuffer = p.src.fb;
        gbi.renderArea.extent = {p.src.w, p.src.h};
        f.CmdBeginRenderPass(cmd, &gbi, VK_SUBPASS_CONTENTS_INLINE);
        f.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.resize);
        f.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, 1, direct ? &s.sourceSets[index] : &s.set, 0, nullptr);
        f.CmdPushConstants(cmd, s.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Constants), &push);
        VkViewport gvp{0.0f, 0.0f, (float)p.src.w, (float)p.src.h, 0.0f, 1.0f};
        f.CmdSetViewport(cmd, 0, 1, &gvp);
        VkRect2D gsc{{0, 0}, {p.src.w, p.src.h}};
        f.CmdSetScissor(cmd, 0, 1, &gsc);
        f.CmdDraw(cmd, 3, 1, 0, 0);
        f.CmdEndRenderPass(cmd);
        if (direct) {
            VkImageMemoryBarrier toPresent = ImageBarrier(image, 0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &toPresent);
        }
    }
    if (timing)
        Stamp(s, cmd, index, 1);

    // The previous show pass read the output; this frame overwrites all of it.
    VkImageMemoryBarrier toChain = ImageBarrier(p.dst.image, 0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toChain);
    const libra_image_vk_t in{p.src.image, kPresetFormat, p.src.w, p.src.h};
    const libra_image_vk_t out{p.dst.image, kPresetFormat, p.dst.w, p.dst.h};
    const frame_vk_opt_t opt = preset::VkFrameOptions(*c->lib, plan.sh > 0 ? plan.sw / plan.sh : 0.0f);
    std::string why;
    const int64_t frameStart = perf::Now();
    const libra_error_t framed = c->lib->vkFrame(&c->chain, cmd, (size_t)c->frames, in, out, nullptr, nullptr, &opt);
    const uint64_t frameUs = perf::Since(frameStart);
    perf::chainFrame.Add(frameUs);
    if (!preset::Ok(*c->lib, framed, &why)) {
        preset::Report(c->gen, preset::kFailed, why.c_str());
        if (timing)
            s.timed[index] = 0;
        return;
    }
    if (c->frames == 0)
        Log("post filter: first preset frame recorded in %llu us (%ux%u to %ux%u)", (unsigned long long)frameUs, p.src.w, p.src.h,
            p.dst.w, p.dst.h);
    c->frames = next;
    if (index < p.imageFrame.size())
        p.imageFrame[index] = next;
    VkImageMemoryBarrier toShow = ImageBarrier(p.dst.image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toShow);

    const int32_t W = (int32_t)s.extent.width, H = (int32_t)s.extent.height;
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = s.mainPass;
    rbi.framebuffer = framebuffer;
    rbi.renderArea.extent = s.extent;
    f.CmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    f.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.show);
    f.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, 1, &p.dst.set, 0, nullptr);
    f.CmdPushConstants(cmd, s.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Constants), &push);
    const int32_t x0 = std::clamp((int32_t)plan.px, 0, W), y0 = std::clamp((int32_t)plan.py, 0, H);
    const int32_t x1 = std::clamp((int32_t)(plan.px + plan.pw), 0, W), y1 = std::clamp((int32_t)(plan.py + plan.ph), 0, H);
    VkRect2D sc{{x0, y0}, {(uint32_t)std::max(0, x1 - x0), (uint32_t)std::max(0, y1 - y0)}};
    VkViewport vp{(float)x0, (float)y0, (float)sc.extent.width, (float)sc.extent.height, 0.0f, 1.0f};
    f.CmdSetViewport(cmd, 0, 1, &vp);
    f.CmdSetScissor(cmd, 0, 1, &sc);
    f.CmdDraw(cmd, 3, 1, 0, 0);
    f.CmdEndRenderPass(cmd);
    if (timing)
        Stamp(s, cmd, index, 2);
}

void BeginInto(Swap& s, VkCommandBuffer cmd, VkRenderPass pass, VkFramebuffer fb, VkExtent2D size, const VkRect2D& area)
{
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = pass;
    bi.framebuffer = fb;
    bi.renderArea.extent = size;
    s.f.CmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport vp{(float)area.offset.x, (float)area.offset.y, (float)area.extent.width, (float)area.extent.height, 0.0f, 1.0f};
    s.f.CmdSetViewport(cmd, 0, 1, &vp);
    s.f.CmdSetScissor(cmd, 0, 1, &area);
}

void DrawGlow(Swap& s, VkCommandBuffer cmd, VkPipeline pipeline, const VkDescriptorSet& set, const Constants& push, uint32_t vertices = 3)
{
    const Fns& f = s.f;
    f.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    f.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.glow.layout, 0, 1, &set, 0, nullptr);
    f.CmdPushConstants(cmd, s.glow.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Constants), &push);
    f.CmdDraw(cmd, vertices, 1, 0, 0);
}

// Three images to a set: what the pass reads, a second image, and what each square needs.
bool MakeGlowPipelines(Swap& s, GlowPass& p)
{
    const Fns& f = s.f;
    VkDescriptorSetLayoutBinding b[3]{};
    for (uint32_t i = 0; i < 3; i++) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = i == 2 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        b[i].pImmutableSamplers = &s.sampler;
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 3;
    li.pBindings = b;
    if (f.CreateDescriptorSetLayout(s.device, &li, nullptr, &p.setLayout) != VK_SUCCESS) {
        p.setLayout = VK_NULL_HANDLE;
        return false;
    }
    const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Constants)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &p.setLayout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (f.CreatePipelineLayout(s.device, &pl, nullptr, &p.layout) != VK_SUCCESS) {
        p.layout = VK_NULL_HANDLE;
        return false;
    }
    if (!MakeTargetPass(s, kGridFormat, false, &p.downPass, kGlowMapFormat) ||
        !MakeTargetPass(s, kGlowMapFormat, false, &p.tilesPass, VK_FORMAT_UNDEFINED, true) ||
        (p.direct && !MakeTargetPass(s, s.stored, false, &p.copyPass)))
        return false;
    const GlowStage plain{p.layout}, two{p.layout, false, false, 2}, squares{p.layout, true}, alpha{p.layout, true, true};
    p.down = MakePipeline(s, kPostGlowDownFrag, sizeof(kPostGlowDownFrag), p.downPass, false, &two);
    p.blur = MakePipeline(s, kPostGlowBlurFrag, sizeof(kPostGlowBlurFrag), s.gridPass, false, &plain);
    p.tiles = MakePipeline(s, kPostGlowTilesFrag, sizeof(kPostGlowTilesFrag), p.tilesPass, false, &plain);
    p.add = MakePipeline(s, kPostGlowAddFrag, sizeof(kPostGlowAddFrag), s.mainPass, false, &squares);
    p.alpha = MakePipeline(s, kPostGlowAlphaFrag, sizeof(kPostGlowAlphaFrag), s.mainPass, false, &alpha);
    if (p.direct)
        p.lit = MakePipeline(s, kPostGlowLitFrag, sizeof(kPostGlowLitFrag), p.copyPass, false, &squares);
    return p.down && p.blur && p.tiles && p.add && p.alpha && (p.lit || !p.direct);
}

bool MakeGlowSets(Swap& s, const Target& t, GlowPass& p)
{
    const Fns& f = s.f;
    const uint32_t frames = p.direct ? s.images : 1, count = frames + 3;
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * count};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = count;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    if (f.CreateDescriptorPool(s.device, &pi, nullptr, &p.pool) != VK_SUCCESS) {
        p.pool = VK_NULL_HANDLE;
        return false;
    }
    std::vector<VkDescriptorSet> sets(count);
    for (uint32_t i = 0; i < count; i++) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = p.pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &p.setLayout;
        if (f.AllocateDescriptorSets(s.device, &ai, &sets[i]) != VK_SUCCESS)
            return false;
        const VkImageView first = i < frames       ? (p.direct ? t.views[i] : s.view)
                                  : i == frames     ? p.a.view
                                  : i == frames + 1 ? p.b.view
                                  : p.direct        ? p.copy.view
                                                    : s.view;
        const VkImageView second = i == frames + 2 ? p.a.view : p.marked.view;
        const VkDescriptorImageInfo img[3] = {{VK_NULL_HANDLE, first, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                              {VK_NULL_HANDLE, second, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                              {VK_NULL_HANDLE, p.map.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = sets[i];
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        for (w.dstBinding = 0; w.dstBinding < 3; w.dstBinding++) {
            w.pImageInfo = &img[w.dstBinding];
            f.UpdateDescriptorSets(s.device, 1, &w, 0, nullptr);
        }
    }
    p.frame.assign(sets.begin(), sets.begin() + frames);
    p.readA = sets[frames];
    p.readB = sets[frames + 1];
    p.over = sets[frames + 2];
    return true;
}

bool MakeGlow(Swap& s, const Target& t, uint32_t index, const GlowPlan& plan)
{
    GlowPass& p = s.glow;
    if (!p.down) {
        // An sRGB swapchain's views decode, and the glow works on the stored values.
        p.direct = !s.sourceSets.empty() && !s.srgb;
        if (!MakeGlowPipelines(s, p))
            return false;
        Log("glow: Vulkan passes made, %ux%u (%s read)", plan.w, plan.h, p.direct ? "direct" : "copy");
    }
    if (p.over && p.a.w == plan.w && p.a.h == plan.h)
        return true;
    if (p.pool) {
        if (!WaitOthers(s, t, index))
            return false;
        s.f.DestroyDescriptorPool(s.device, p.pool, nullptr);
        p.pool = VK_NULL_HANDLE;
        p.over = VK_NULL_HANDLE;
    }
    if (p.downFb) {
        s.f.DestroyFramebuffer(s.device, p.downFb, nullptr);
        p.downFb = VK_NULL_HANDLE;
    }
    constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!EnsureImage(s, t, index, p.a, plan.w, plan.h, usage, s.gridPass, false, kGridFormat) ||
        !EnsureImage(s, t, index, p.b, plan.w, plan.h, usage, s.gridPass, false, kGridFormat) ||
        !EnsureImage(s, t, index, p.marked, plan.w, plan.h, usage, VK_NULL_HANDLE, false, kGlowMapFormat) ||
        !EnsureImage(s, t, index, p.map, plan.tilesW, plan.tilesH, usage, p.tilesPass, false, kGlowMapFormat) ||
        (p.direct && !EnsureImage(s, t, index, p.copy, s.extent.width, s.extent.height, usage, p.copyPass, false, s.stored)))
        return false;
    const VkImageView both[2] = {p.a.view, p.marked.view};
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = p.downPass;
    fi.attachmentCount = 2;
    fi.pAttachments = both;
    fi.width = plan.w;
    fi.height = plan.h;
    fi.layers = 1;
    if (s.f.CreateFramebuffer(s.device, &fi, nullptr, &p.downFb) != VK_SUCCESS) {
        p.downFb = VK_NULL_HANDLE;
        return false;
    }
    return MakeGlowSets(s, t, p);
}

// Bright parts into a, blurred across into b and down into a, then over the squares of the scene that get light.
void RecordGlow(Swap& s, const Target& t, VkCommandBuffer cmd, uint32_t index, VkImage image, VkFramebuffer framebuffer,
                const GlowPlan& plan)
{
    GlowPass& p = s.glow;
    if (p.failed)
        return;
    if (!MakeGlow(s, t, index, plan)) {
        p.failed = true;
        Log("glow: off, its Vulkan objects could not be made");
        return;
    }
    const Fns& f = s.f;
    const bool timing = s.queries != VK_NULL_HANDLE;
    if (timing) {
        f.CmdResetQueryPool(cmd, s.queries, index * kQueries + kGlowQuery, 2);
        Stamp(s, cmd, index, kGlowQuery);
    }
    if (p.direct) {
        const VkImageMemoryBarrier toRead = ImageBarrier(image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                                         VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &toRead);
    }
    if (p.direct || CopyPicture(s, cmd, image, plan.Picture())) {
        const VkExtent2D small{plan.w, plan.h}, map{plan.tilesW, plan.tilesH};
        const VkRect2D all{{0, 0}, small};
        const VkRect2D picture{{(int32_t)plan.px, (int32_t)plan.py}, {(uint32_t)plan.pw, (uint32_t)plan.ph}};
        const VkDescriptorSet frame = p.frame[p.direct ? index : 0];
        const uint32_t squares = plan.tilesW * plan.tilesH * 6;
        const float window = WindowAlpha(s.stored == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || s.stored == VK_FORMAT_A2R10G10B10_UNORM_PACK32);
        Constants c;
        Fill(c, plan, s.extent.width, s.extent.height, window, 0.0f, 0.0f);
        BeginInto(s, cmd, p.downPass, p.downFb, small, all);
        DrawGlow(s, cmd, p.down, frame, c);
        f.CmdEndRenderPass(cmd);
        Fill(c, plan, s.extent.width, s.extent.height, window, 1.0f, 0.0f);
        BeginInto(s, cmd, s.gridPass, p.b.fb, small, all);
        DrawGlow(s, cmd, p.blur, p.readA, c);
        f.CmdEndRenderPass(cmd);
        Fill(c, plan, s.extent.width, s.extent.height, window, 0.0f, 1.0f);
        BeginInto(s, cmd, s.gridPass, p.a.fb, small, all);
        DrawGlow(s, cmd, p.blur, p.readB, c);
        f.CmdEndRenderPass(cmd);
        BeginInto(s, cmd, p.tilesPass, p.map.fb, map, {{0, 0}, map});
        DrawGlow(s, cmd, p.tiles, p.readA, c);
        f.CmdEndRenderPass(cmd);
        FillTiles(c, plan, kGlowLight);
        if (p.direct) {
            BeginInto(s, cmd, p.copyPass, p.copy.fb, s.extent, picture);
            DrawGlow(s, cmd, p.lit, frame, c, squares);
            f.CmdEndRenderPass(cmd);
            const VkImageMemoryBarrier toDraw =
                ImageBarrier(image, 0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &toDraw);
        }
        BeginInto(s, cmd, s.mainPass, framebuffer, s.extent, picture);
        DrawGlow(s, cmd, p.add, p.over, c, squares);
        FillTiles(c, plan, kGlowAlpha);
        DrawGlow(s, cmd, p.alpha, p.over, c, squares);
        f.CmdEndRenderPass(cmd);
    }
    if (timing) {
        Stamp(s, cmd, index, kGlowQuery + 1);
        s.glowTimed[index] = 1;
        s.armed = index;
    }
}

} // namespace

void Record(Swap*& slot, const Target& t, VkCommandBuffer cmd, uint32_t index, VkImage image, VkFramebuffer framebuffer)
{
    std::lock_guard<std::recursive_mutex> lk(g_chainLock);
    if (slot)
        slot->armed = UINT32_MAX;
    const Plan& plan = post::Current();
    if (slot && slot->preset && !(plan.active && plan.kind == kPreset))
        ReleasePreset(*slot, t, index);
    const GlowPlan& glow = post::Glow();
    if (!plan.active && !glow.active)
        return;
    if (slot && slot->failed && slot->gen != post::Generation()) {
        // A retry: earlier frames that used its objects finish first.
        if (slot->f.WaitForFences && !WaitOthers(*slot, t, index))
            return;
        Destroy(slot);
    }
    Swap* s = Ensure(slot, t);
    if (!s || index >= s->images)
        return;
    if (!s->timingTried)
        MakeQueries(*s, t.physical, t.family);
    ReadTimes(*s, index);
    if (glow.active)
        RecordGlow(*s, t, cmd, index, image, framebuffer, glow);
    if (!plan.active)
        return;
    if (plan.kind == kPreset) {
        RecordPreset(*s, t, cmd, index, image, framebuffer, plan);
        return;
    }
    const bool timing = s->queries != VK_NULL_HANDLE;
    const Fns& f = s->f;
    if (timing) {
        f.CmdResetQueryPool(cmd, s->queries, index * kQueries, kGlowQuery);
        Stamp(*s, cmd, index, 0);
        s->timed[index] = 1;
        s->armed = index;
    }
    const int32_t W = (int32_t)s->extent.width, H = (int32_t)s->extent.height;
    const bool direct = plan.kind == kLottes && !plan.multiply && !s->sourceSets.empty();
    if (plan.multiply) {
        // The blend reads what the overlay's pass wrote.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1,
                             &mb, 0, nullptr, 0, nullptr);
    }
    if (!plan.multiply && !direct && !CopyPicture(*s, cmd, image, plan)) {
        if (timing)
            s->timed[index] = 0;
        return;
    }
    if (timing)
        Stamp(*s, cmd, index, 1);

    Constants push;
    Fill(push, plan, s->extent.width, s->extent.height);
    const Swap::Grid* grid = nullptr;
    if (plan.kind == kLottes && !plan.multiply) {
        grid = EnsureGrid(*s, t, index, plan.gridW, plan.gridH);
        if (!grid) {
            Fail(*s, "its Lottes grid could not be made");
            return;
        }
        if (direct) {
            // The grid reads the finished frame itself: out of the present layout the overlay's pass left, and back.
            push.warp[2] = s->srgb ? 1.0f : 0.0f;
            VkImageMemoryBarrier toRead = ImageBarrier(image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                                       VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &toRead);
        }
        VkRenderPassBeginInfo gbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        gbi.renderPass = s->gridPass;
        gbi.framebuffer = grid->fb;
        gbi.renderArea.extent = {plan.gridW, plan.gridH};
        f.CmdBeginRenderPass(cmd, &gbi, VK_SUBPASS_CONTENTS_INLINE);
        f.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s->grid);
        f.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s->layout, 0, 1, direct ? &s->sourceSets[index] : &s->set, 0,
                                nullptr);
        f.CmdPushConstants(cmd, s->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Constants), &push);
        VkViewport gvp{0.0f, 0.0f, (float)plan.gridW, (float)plan.gridH, 0.0f, 1.0f};
        f.CmdSetViewport(cmd, 0, 1, &gvp);
        VkRect2D gsc{{0, 0}, {plan.gridW, plan.gridH}};
        f.CmdSetScissor(cmd, 0, 1, &gsc);
        f.CmdDraw(cmd, 3, 1, 0, 0);
        f.CmdEndRenderPass(cmd);
        if (direct) {
            VkImageMemoryBarrier toDraw = ImageBarrier(image, 0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &toDraw);
        }
    }
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = s->mainPass;
    rbi.framebuffer = framebuffer;
    rbi.renderArea.extent = s->extent;
    f.CmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    f.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, plan.multiply ? s->scanmul : plan.kind == kLottes ? s->lottes : s->scanlines);
    f.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s->layout, 0, 1, grid ? &grid->set : &s->set, 0, nullptr);
    f.CmdPushConstants(cmd, s->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Constants), &push);
    const int32_t sx0 = std::clamp((int32_t)std::floor(plan.px), 0, W), sy0 = std::clamp((int32_t)std::floor(plan.py), 0, H);
    const int32_t sx1 = std::clamp((int32_t)std::ceil(plan.px + plan.pw), 0, W), sy1 = std::clamp((int32_t)std::ceil(plan.py + plan.ph), 0, H);
    VkRect2D sc{{sx0, sy0}, {(uint32_t)std::max(0, sx1 - sx0), (uint32_t)std::max(0, sy1 - sy0)}};
    // Whole pixels around the picture; the shaders place themselves from the pixel position and leave out what lies outside.
    VkViewport vp{(float)sx0, (float)sy0, (float)sc.extent.width, (float)sc.extent.height, 0.0f, 1.0f};
    f.CmdSetViewport(cmd, 0, 1, &vp);
    f.CmdSetScissor(cmd, 0, 1, &sc);
    f.CmdDraw(cmd, 3, 1, 0, 0);
    f.CmdEndRenderPass(cmd);
    if (timing)
        Stamp(*s, cmd, index, 2);
}

void Disarm(Swap* s, uint32_t index)
{
    if (s && s->armed == index && index < s->timed.size())
        s->timed[index] = s->glowTimed[index] = 0;
}

void Destroy(Swap*& s)
{
    if (!s)
        return;
    std::lock_guard<std::recursive_mutex> lk(g_chainLock);
    DestroyPresetPass(*s);
    DestroyObjects(*s);
    delete s;
    s = nullptr;
}

namespace {
// False when the compile has not finished: still running past the timeout, or its thread was killed at exit.
bool WaitJob(PresetJob& j)
{
    if (j.done.load(std::memory_order_acquire))
        return true;
    Log("post filter: waiting for the preset compile before its device goes");
    bool spin = !j.thread;
    for (DWORD waited = 0; !spin && waited < kJobWaitMs; waited += kJobLogMs) {
        const DWORD r = WaitForSingleObject(j.thread, kJobLogMs);
        if (r == WAIT_OBJECT_0)
            break;
        if (r != WAIT_TIMEOUT)
            spin = true;
        else
            Log("post filter: still waiting for the preset compile (%lu s)", (unsigned long)((waited + kJobLogMs) / 1000));
    }
    if (spin)
        for (const ULONGLONG t0 = GetTickCount64(); !j.done.load(std::memory_order_acquire) && GetTickCount64() - t0 < kJobSpinMs;)
            Sleep(5);
    if (j.done.load(std::memory_order_acquire))
        return true;
    Log("post filter: the preset compile did not finish; it is left behind");
    return false;
}
} // namespace

void WaitCompile(void* deviceKey)
{
    std::lock_guard<std::recursive_mutex> lk(g_chainLock);
    DeviceChain* c = FindChain(deviceKey);
    if (c && c->job && !WaitJob(*c->job))
        c->job = nullptr;
}

void DeviceGone(void* deviceKey)
{
    std::lock_guard<std::recursive_mutex> lk(g_chainLock);
    for (auto it = g_chains.begin(); it != g_chains.end(); ++it) {
        DeviceChain& c = **it;
        if (c.deviceKey != deviceKey)
            continue;
        // A VkDevice has no reference count: the compile must end before vkDestroyDevice.
        if (c.job && WaitJob(*c.job))
            FreeJob(c.job);
        c.job = nullptr;
        DropChain(c);
        FreeParked(c.device);
        g_chains.erase(it);
        return;
    }
}

} // namespace cg::post::vk
