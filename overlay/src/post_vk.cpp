#include "post_vk.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "log.h"
#include "overlay.h"
#include "perf.h"
#include "post.h"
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
    X(CmdDraw)

struct Fns {
#define CG_DECL(n) PFN_vk##n n = nullptr;
    CG_POST_FUNCS(CG_DECL)
#undef CG_DECL
};

constexpr uint32_t kQueries = 3;

struct Push {
    float picture[4], source[4], grid[4], lottes[4], tone[4], look[4], warp[4];
};
static_assert(sizeof(Push) == 112, "push constants stay within the guaranteed 128 bytes");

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

    VkImage copy = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline scanlines = VK_NULL_HANDLE, lottes = VK_NULL_HANDLE;

    VkQueryPool queries = VK_NULL_HANDLE;
    bool timingTried = false;
    uint64_t validMask = 0;
    double period = 1.0;
    std::vector<uint8_t> timed;
    uint32_t armed = UINT32_MAX;
};

namespace {

bool LoadFns(Swap& s, void* deviceKey)
{
#define CG_LOAD(n) s.f.n = (PFN_vk##n)overlay::BackendLoader("vk" #n, deviceKey); if (!s.f.n) return false;
    CG_POST_FUNCS(CG_LOAD)
#undef CG_LOAD
    return true;
}

void DestroyObjects(Swap& s)
{
    const Fns& f = s.f;
    VkDevice d = s.device;
    if (s.scanlines) f.DestroyPipeline(d, s.scanlines, nullptr);
    if (s.lottes) f.DestroyPipeline(d, s.lottes, nullptr);
    if (s.layout) f.DestroyPipelineLayout(d, s.layout, nullptr);
    if (s.pool) f.DestroyDescriptorPool(d, s.pool, nullptr);
    if (s.setLayout) f.DestroyDescriptorSetLayout(d, s.setLayout, nullptr);
    if (s.sampler) f.DestroySampler(d, s.sampler, nullptr);
    if (s.view) f.DestroyImageView(d, s.view, nullptr);
    if (s.copy) f.DestroyImage(d, s.copy, nullptr);
    if (s.memory) f.FreeMemory(d, s.memory, nullptr);
    if (s.queries) f.DestroyQueryPool(d, s.queries, nullptr);
    s.scanlines = s.lottes = VK_NULL_HANDLE;
    s.layout = VK_NULL_HANDLE;
    s.pool = VK_NULL_HANDLE;
    s.set = VK_NULL_HANDLE;
    s.setLayout = VK_NULL_HANDLE;
    s.sampler = VK_NULL_HANDLE;
    s.view = VK_NULL_HANDLE;
    s.copy = VK_NULL_HANDLE;
    s.memory = VK_NULL_HANDLE;
    s.queries = VK_NULL_HANDLE;
    s.timed.clear();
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
    VkMemoryRequirements req{};
    f.GetImageMemoryRequirements(s.device, s.copy, &req);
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
    if (type == UINT32_MAX || f.AllocateMemory(s.device, &ai, nullptr, &s.memory) != VK_SUCCESS) {
        s.memory = VK_NULL_HANDLE;
        return false;
    }
    if (f.BindImageMemory(s.device, s.copy, s.memory, 0) != VK_SUCCESS)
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

VkPipeline MakePipeline(Swap& s, const uint32_t* frag, size_t fragSize)
{
    const Fns& f = s.f;
    VkShaderModule vert = VK_NULL_HANDLE, fm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    vi.codeSize = sizeof(kPostVert);
    vi.pCode = kPostVert;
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
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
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
        gi.layout = s.layout;
        gi.renderPass = s.mainPass;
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
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    b.pImmutableSamplers = &s.sampler;
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &b;
    if (f.CreateDescriptorSetLayout(s.device, &li, nullptr, &s.setLayout) != VK_SUCCESS) {
        s.setLayout = VK_NULL_HANDLE;
        return false;
    }
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    if (f.CreateDescriptorPool(s.device, &pi, nullptr, &s.pool) != VK_SUCCESS) {
        s.pool = VK_NULL_HANDLE;
        return false;
    }
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = s.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s.setLayout;
    if (f.AllocateDescriptorSets(s.device, &ai, &s.set) != VK_SUCCESS)
        return false;
    VkDescriptorImageInfo img{VK_NULL_HANDLE, s.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = s.set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &img;
    f.UpdateDescriptorSets(s.device, 1, &w, 0, nullptr);
    VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &s.setLayout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (f.CreatePipelineLayout(s.device, &pl, nullptr, &s.layout) != VK_SUCCESS) {
        s.layout = VK_NULL_HANDLE;
        return false;
    }
    s.scanlines = MakePipeline(s, kPostScanlinesFrag, sizeof(kPostScanlinesFrag));
    s.lottes = MakePipeline(s, kPostLottesFrag, sizeof(kPostLottesFrag));
    return s.scanlines && s.lottes;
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
        bool srgb = false;
        s->stored = StoredFormat(t.format, &srgb);
        if (!(t.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
            Fail(*s, "the swapchain images cannot be copied");
        else if (s->stored == VK_FORMAT_UNDEFINED)
            Fail(*s, "the swapchain format is not supported");
        else if (!LoadFns(*s, t.deviceKey))
            Fail(*s, "Vulkan functions missing");
    }
    if (!s->failed && !s->made) {
        s->made = true;
        if (!MakeCopy(*s, t.physical) || !MakePipelines(*s)) {
            DestroyObjects(*s);
            Fail(*s, "its Vulkan resources could not be made");
        }
    }
    return s->failed ? nullptr : s;
}

void ReadTimes(Swap& s, uint32_t index)
{
    if (!s.queries || index >= s.timed.size() || !s.timed[index])
        return;
    s.timed[index] = 0;
    uint64_t q[kQueries] = {};
    if (s.f.GetQueryPoolResults(s.device, s.queries, index * kQueries, kQueries, sizeof(q), q, sizeof(uint64_t),
                                VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    auto ns = [&](uint64_t a, uint64_t b) { return (uint64_t)((double)((b - a) & s.validMask) * s.period); };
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

void Fill(Push& p, const Plan& plan, const Swap& s)
{
    p = {};
    p.picture[0] = plan.px;
    p.picture[1] = plan.py;
    p.picture[2] = plan.pw;
    p.picture[3] = plan.ph;
    p.source[0] = plan.sx;
    p.source[1] = plan.sy;
    p.source[2] = plan.sw;
    p.source[3] = plan.sh;
    p.grid[0] = (float)plan.gridW;
    p.grid[1] = (float)plan.gridH;
    p.grid[2] = 1.0f / (float)s.extent.width;
    p.grid[3] = 1.0f / (float)s.extent.height;
    const Params& q = plan.p;
    // INPUT_THIN, INPUT_BLUR and INPUT_MASK as the slang defines them.
    p.lottes[0] = 0.5f + 0.5f * q.scanline;
    p.lottes[1] = -1.0f * q.sharpness;
    p.lottes[2] = 1.0f - q.mask;
    p.lottes[3] = q.corners;
    LottesTone(p.lottes[0], p.lottes[2], p.tone);
    p.look[0] = q.thickness;
    p.look[1] = q.gain;
    p.look[2] = q.saturation;
    p.look[3] = plan.srgb ? 1.0f : 0.0f;
    // The slang assumes a 4:3 picture: y warps 3/4 as much as x.
    p.warp[0] = q.curvature;
    p.warp[1] = 0.75f * q.curvature;
}

} // namespace

void Record(Swap*& slot, const Target& t, VkCommandBuffer cmd, uint32_t index, VkImage image, VkFramebuffer framebuffer)
{
    if (slot)
        slot->armed = UINT32_MAX;
    const Plan& plan = post::Current();
    if (!plan.active)
        return;
    Swap* s = Ensure(slot, t);
    if (!s || index >= s->images)
        return;
    if (!s->timingTried)
        MakeQueries(*s, t.physical, t.family);
    ReadTimes(*s, index);
    const bool timing = s->queries != VK_NULL_HANDLE;
    const Fns& f = s->f;
    if (timing) {
        f.CmdResetQueryPool(cmd, s->queries, index * kQueries, kQueries);
        Stamp(*s, cmd, index, 0);
        s->timed[index] = 1;
        s->armed = index;
    }
    // Only the picture is copied, with a pixel of margin for the bilinear taps at its edge.
    const int32_t W = (int32_t)s->extent.width, H = (int32_t)s->extent.height;
    const int32_t x0 = std::clamp((int32_t)std::floor(std::min(plan.px, plan.sx)) - 1, 0, W);
    const int32_t y0 = std::clamp((int32_t)std::floor(std::min(plan.py, plan.sy)) - 1, 0, H);
    const int32_t x1 = std::clamp((int32_t)std::ceil(std::max(plan.px + plan.pw, plan.sx + plan.sw)) + 1, 0, W);
    const int32_t y1 = std::clamp((int32_t)std::ceil(std::max(plan.py + plan.ph, plan.sy + plan.sh)) + 1, 0, H);
    if (x1 <= x0 || y1 <= y0) {
        if (timing)
            s->timed[index] = 0;
        return;
    }

    // The overlay's pass left the image in the present layout. The copy image was last read by an earlier frame's
    // filter on this queue.
    VkImageMemoryBarrier toCopy[2] = {
        ImageBarrier(image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
        ImageBarrier(s->copy, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
    };
    f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, toCopy);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffset = region.dstOffset = {x0, y0, 0};
    region.extent = {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1};
    f.CmdCopyImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    // Back to the present layout the overlay's pass starts from; the transfer read must finish before it is drawn over.
    VkImageMemoryBarrier toDraw[2] = {
        ImageBarrier(image, 0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR),
        ImageBarrier(s->copy, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
    };
    f.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, 2, toDraw);
    if (timing)
        Stamp(*s, cmd, index, 1);

    Push push;
    Fill(push, plan, *s);
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = s->mainPass;
    rbi.framebuffer = framebuffer;
    rbi.renderArea.extent = s->extent;
    f.CmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    f.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, plan.kind == kLottes ? s->lottes : s->scanlines);
    f.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s->layout, 0, 1, &s->set, 0, nullptr);
    f.CmdPushConstants(cmd, s->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push), &push);
    VkViewport vp{plan.px, plan.py, plan.pw, plan.ph, 0.0f, 1.0f};
    f.CmdSetViewport(cmd, 0, 1, &vp);
    const int32_t sx0 = std::clamp((int32_t)std::floor(plan.px), 0, W), sy0 = std::clamp((int32_t)std::floor(plan.py), 0, H);
    const int32_t sx1 = std::clamp((int32_t)std::ceil(plan.px + plan.pw), 0, W), sy1 = std::clamp((int32_t)std::ceil(plan.py + plan.ph), 0, H);
    VkRect2D sc{{sx0, sy0}, {(uint32_t)std::max(0, sx1 - sx0), (uint32_t)std::max(0, sy1 - sy0)}};
    f.CmdSetScissor(cmd, 0, 1, &sc);
    f.CmdDraw(cmd, 3, 1, 0, 0);
    f.CmdEndRenderPass(cmd);
    if (timing)
        Stamp(*s, cmd, index, 2);
}

void Disarm(Swap* s, uint32_t index)
{
    if (s && s->armed == index && index < s->timed.size())
        s->timed[index] = 0;
}

void Destroy(Swap*& s)
{
    if (!s)
        return;
    DestroyObjects(*s);
    delete s;
    s = nullptr;
}

} // namespace cg::post::vk
