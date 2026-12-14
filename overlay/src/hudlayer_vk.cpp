#include "hudlayer_vk.h"

#include <cstring>
#include <vector>

#include "hud_composite_spv.h"
#include "hudlayer.h"
#include "imgui_impl_vulkan.h"
#include "log.h"
#include "overlay.h"
#include "perf.h"

namespace cg::hudlayer::vk {
namespace {

#define CG_HUD_FUNCS(X) \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceFormatProperties) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(CreateSampler) X(DestroySampler) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) \
    X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateGraphicsPipelines) X(DestroyPipeline) X(CreateQueryPool) \
    X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdResetQueryPool) X(CmdWriteTimestamp) X(CmdPipelineBarrier) \
    X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdClearAttachments) X(CmdBindPipeline) X(CmdBindDescriptorSets) \
    X(CmdPushConstants) X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw)

struct Fns {
#define CG_DECL(n) PFN_vk##n n = nullptr;
    CG_HUD_FUNCS(CG_DECL)
#undef CG_DECL
};

constexpr uint32_t kQueries = 4;
enum : uint8_t { kNotTimed = 0, kTimedPlain = 1, kTimedLayer = 2 };

struct Push {
    float pictureY, pictureH, srgb, unused0;
    float thickness, gain, saturation, unused1;
};

} // namespace

struct Swap {
    void* deviceKey = nullptr;
    VkDevice device = VK_NULL_HANDLE;
    Fns f;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    VkRenderPass mainPass = VK_NULL_HANDLE;
    uint32_t images = 0;
    bool failed = false;

    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;

    VkQueryPool queries = VK_NULL_HANDLE;
    bool timingTried = false;
    uint64_t validMask = 0;
    double period = 1.0;
    std::vector<uint8_t> timed;
    // Image index whose queries were reset in this frame's command buffer.
    uint32_t armed = UINT32_MAX;
    Push push{};
};

namespace {

bool LoadFns(Swap& s, void* deviceKey)
{
#define CG_LOAD(n) s.f.n = (PFN_vk##n)overlay::BackendLoader("vk" #n, deviceKey); if (!s.f.n) return false;
    CG_HUD_FUNCS(CG_LOAD)
#undef CG_LOAD
    return true;
}

#ifdef CG_TEST
// CHAOSGATE_TEST_GPU_TIMING=1 also times frames without the layer, for before/after numbers.
bool TimePlainFrames()
{
    static const bool on = GetEnvironmentVariableW(L"CHAOSGATE_TEST_GPU_TIMING", nullptr, 0) > 0;
    return on;
}
#else
bool TimePlainFrames() { return false; }
#endif

void DestroyLayer(Swap& s)
{
    const Fns& f = s.f;
    VkDevice d = s.device;
    if (s.pipeline) f.DestroyPipeline(d, s.pipeline, nullptr);
    if (s.layout) f.DestroyPipelineLayout(d, s.layout, nullptr);
    if (s.pool) f.DestroyDescriptorPool(d, s.pool, nullptr);
    if (s.setLayout) f.DestroyDescriptorSetLayout(d, s.setLayout, nullptr);
    if (s.sampler) f.DestroySampler(d, s.sampler, nullptr);
    if (s.framebuffer) f.DestroyFramebuffer(d, s.framebuffer, nullptr);
    if (s.pass) f.DestroyRenderPass(d, s.pass, nullptr);
    if (s.view) f.DestroyImageView(d, s.view, nullptr);
    if (s.image) f.DestroyImage(d, s.image, nullptr);
    if (s.memory) f.FreeMemory(d, s.memory, nullptr);
    s.pipeline = VK_NULL_HANDLE;
    s.layout = VK_NULL_HANDLE;
    s.pool = VK_NULL_HANDLE;
    s.set = VK_NULL_HANDLE;
    s.setLayout = VK_NULL_HANDLE;
    s.sampler = VK_NULL_HANDLE;
    s.framebuffer = VK_NULL_HANDLE;
    s.pass = VK_NULL_HANDLE;
    s.view = VK_NULL_HANDLE;
    s.image = VK_NULL_HANDLE;
    s.memory = VK_NULL_HANDLE;
}

bool MakeImage(Swap& s, VkPhysicalDevice physical)
{
    const Fns& f = s.f;
    VkFormatProperties fp{};
    f.GetPhysicalDeviceFormatProperties(physical, s.format, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((fp.optimalTilingFeatures & need) != need)
        return false;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = s.format;
    ii.extent = {s.extent.width, s.extent.height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (f.CreateImage(s.device, &ii, nullptr, &s.image) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req{};
    f.GetImageMemoryRequirements(s.device, s.image, &req);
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
    if (type == UINT32_MAX || f.AllocateMemory(s.device, &ai, nullptr, &s.memory) != VK_SUCCESS ||
        f.BindImageMemory(s.device, s.image, s.memory, 0) != VK_SUCCESS)
        return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = s.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = s.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return f.CreateImageView(s.device, &vi, nullptr, &s.view) == VK_SUCCESS;
}

// Same attachment and dependencies as the swapchain pass (layer.cpp), so ImGui's pipeline is compatible with it;
// layouts change only in the barriers around it.
bool MakePass(Swap& s)
{
    const Fns& f = s.f;
    VkAttachmentDescription att{};
    att.format = s.format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 1;
    rp.pAttachments = &att;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 2;
    rp.pDependencies = deps;
    if (f.CreateRenderPass(s.device, &rp, nullptr, &s.pass) != VK_SUCCESS)
        return false;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = s.pass;
    fi.attachmentCount = 1;
    fi.pAttachments = &s.view;
    fi.width = s.extent.width;
    fi.height = s.extent.height;
    fi.layers = 1;
    return f.CreateFramebuffer(s.device, &fi, nullptr, &s.framebuffer) == VK_SUCCESS;
}

bool MakePipeline(Swap& s)
{
    const Fns& f = s.f;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    if (f.CreateSampler(s.device, &si, nullptr, &s.sampler) != VK_SUCCESS)
        return false;
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    b.pImmutableSamplers = &s.sampler;
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &b;
    if (f.CreateDescriptorSetLayout(s.device, &li, nullptr, &s.setLayout) != VK_SUCCESS)
        return false;
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    if (f.CreateDescriptorPool(s.device, &pi, nullptr, &s.pool) != VK_SUCCESS)
        return false;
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
    if (f.CreatePipelineLayout(s.device, &pl, nullptr, &s.layout) != VK_SUCCESS)
        return false;

    VkShaderModule vert = VK_NULL_HANDLE, frag = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    vm.codeSize = sizeof(kHudCompositeVert);
    vm.pCode = kHudCompositeVert;
    VkShaderModuleCreateInfo fm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fm.codeSize = sizeof(kHudCompositeFrag);
    fm.pCode = kHudCompositeFrag;
    bool ok = f.CreateShaderModule(s.device, &vm, nullptr, &vert) == VK_SUCCESS &&
              f.CreateShaderModule(s.device, &fm, nullptr, &frag) == VK_SUCCESS;
    if (ok) {
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vert;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = frag;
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
        // The layer holds premultiplied colour.
        VkPipelineColorBlendAttachmentState ba{};
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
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
        ok = f.CreateGraphicsPipelines(s.device, VK_NULL_HANDLE, 1, &gi, nullptr, &s.pipeline) == VK_SUCCESS;
    }
    if (vert)
        f.DestroyShaderModule(s.device, vert, nullptr);
    if (frag)
        f.DestroyShaderModule(s.device, frag, nullptr);
    return ok;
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
        Log("hud layer: the queue has no timestamps; GPU times are not measured");
        return;
    }
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = s.images * kQueries;
    if (s.f.CreateQueryPool(s.device, &qi, nullptr, &s.queries) != VK_SUCCESS) {
        s.queries = VK_NULL_HANDLE;
        Log("hud layer: no timestamp pool; GPU times are not measured");
        return;
    }
    s.validMask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    s.period = props.limits.timestampPeriod;
    s.timed.assign(s.images, kNotTimed);
}

void DestroyAll(Swap& s)
{
    DestroyLayer(s);
    if (s.queries)
        s.f.DestroyQueryPool(s.device, s.queries, nullptr);
    s.queries = VK_NULL_HANDLE;
}

Swap* Ensure(Swap*& s, const Target& t)
{
    // Resources are freed with the swapchain (layer.cpp), never inside a frame being recorded.
    if (s && !s->failed && (s->deviceKey != t.deviceKey || s->format != t.format || s->extent.width != t.extent.width ||
                            s->extent.height != t.extent.height || s->mainPass != t.mainPass || s->images != t.images)) {
        s->failed = true;
        hudlayer::BackendFailed("the swapchain changed under it");
    }
    if (!s) {
        s = new Swap();
        s->deviceKey = t.deviceKey;
        s->device = t.device;
        s->format = t.format;
        s->extent = t.extent;
        s->mainPass = t.mainPass;
        s->images = t.images;
        if (!LoadFns(*s, t.deviceKey)) {
            s->failed = true;
            hudlayer::BackendFailed("Vulkan functions missing");
        }
    }
    return s->failed ? nullptr : s;
}

void ReadTimes(Swap& s, uint32_t index)
{
    if (!s.queries || index >= s.timed.size() || s.timed[index] == kNotTimed)
        return;
    const uint8_t mode = s.timed[index];
    s.timed[index] = kNotTimed;
    uint64_t q[kQueries] = {};
    if (s.f.GetQueryPoolResults(s.device, s.queries, index * kQueries, kQueries, sizeof(q), q, sizeof(uint64_t),
                                VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    auto ns = [&](uint64_t a, uint64_t b) { return (uint64_t)((double)((b - a) & s.validMask) * s.period); };
    if (mode == kTimedLayer) {
        perf::crtHudNs.Add(ns(q[0], q[1]));
        perf::crtCompositeNs.Add(ns(q[1], q[2]));
    }
    perf::crtSharpNs.Add(ns(q[2], q[3]));
    perf::crtTotalNs.Add(ns(q[0], q[3]));
}

void Stamp(Swap& s, VkCommandBuffer cmd, VkPipelineStageFlagBits stage, uint32_t index, uint32_t at)
{
    s.f.CmdWriteTimestamp(cmd, stage, s.queries, index * kQueries + at);
}

void Barrier(Swap& s, VkCommandBuffer cmd, VkPipelineStageFlags src, VkAccessFlags srcAccess, VkPipelineStageFlags dst,
             VkAccessFlags dstAccess, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = s.image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    s.f.CmdPipelineBarrier(cmd, src, dst, 0, 0, nullptr, 0, nullptr, 1, &b);
}

} // namespace

bool Record(Swap*& slot, const Target& t, VkCommandBuffer cmd, uint32_t index)
{
    const Plan& plan = hudlayer::Current();
    const bool timePlain = TimePlainFrames();
    if (slot)
        slot->armed = UINT32_MAX;
    if (!plan.active && !timePlain)
        return false;
    Swap* s = Ensure(slot, t);
    if (!s)
        return false;
    if (index >= s->images)
        return false;
    if (!s->timingTried)
        MakeQueries(*s, t.physical, t.family);
    ReadTimes(*s, index);
    const bool timing = s->queries && (plan.active || timePlain);
    if (timing) {
        s->f.CmdResetQueryPool(cmd, s->queries, index * kQueries, kQueries);
        // After earlier queue work, so the game's frame still in flight is not counted.
        Stamp(*s, cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, index, 0);
        s->timed[index] = kTimedPlain;
        s->armed = index;
    }
    bool layered = false;
    if (plan.active) {
        if (!s->image && !(MakeImage(*s, t.physical) && MakePass(*s) && MakePipeline(*s))) {
            DestroyLayer(*s);
            s->failed = true;
            hudlayer::BackendFailed("its Vulkan resources could not be made");
        } else {
            Barrier(*s, cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rbi.renderPass = s->pass;
            rbi.framebuffer = s->framebuffer;
            rbi.renderArea.extent = s->extent;
            s->f.CmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            VkClearAttachment ca{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
            VkClearRect cr[16];
            uint32_t n = 0;
            for (const Rect& r : plan.rects)
                if (n < 16)
                    cr[n++] = {{{r.x0, r.y0}, {(uint32_t)(r.x1 - r.x0), (uint32_t)(r.y1 - r.y0)}}, 0, 1};
            s->f.CmdClearAttachments(cmd, 1, &ca, n, cr);
            ImGui_ImplVulkan_RenderDrawData(const_cast<ImDrawData*>(&plan.hud), cmd);
            s->f.CmdEndRenderPass(cmd);
            Barrier(*s, cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            s->push = {plan.pictureY, plan.pictureH, plan.srgb ? 1.0f : 0.0f, 0.0f, plan.thickness, plan.gain, plan.saturation, 0.0f};
            layered = true;
            if (timing)
                s->timed[index] = kTimedLayer;
        }
    }
    if (timing)
        Stamp(*s, cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, index, 1);
    return layered;
}

void Composite(Swap* s, VkCommandBuffer cmd)
{
    const Plan& plan = hudlayer::Current();
    const Fns& f = s->f;
    f.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipeline);
    f.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s->layout, 0, 1, &s->set, 0, nullptr);
    f.CmdPushConstants(cmd, s->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push), &s->push);
    VkViewport vp{0.0f, 0.0f, (float)s->extent.width, (float)s->extent.height, 0.0f, 1.0f};
    f.CmdSetViewport(cmd, 0, 1, &vp);
    for (const Rect& r : plan.rects) {
        VkRect2D sc{{r.x0, r.y0}, {(uint32_t)(r.x1 - r.x0), (uint32_t)(r.y1 - r.y0)}};
        f.CmdSetScissor(cmd, 0, 1, &sc);
        f.CmdDraw(cmd, 3, 1, 0, 0);
    }
}

void Mark(Swap* s, VkCommandBuffer cmd, uint32_t index, uint32_t at)
{
    if (s && s->armed == index)
        Stamp(*s, cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, index, at);
}

void Disarm(Swap* s, uint32_t index)
{
    if (s && s->armed == index && index < s->timed.size())
        s->timed[index] = kNotTimed;
}

void Destroy(Swap*& s)
{
    if (!s)
        return;
    DestroyAll(*s);
    delete s;
    s = nullptr;
}

} // namespace cg::hudlayer::vk
