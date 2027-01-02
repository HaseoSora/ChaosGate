#include "smoothfields.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>

#include "log.h"
#include "ultrawide.h"

namespace cg::smoothfields {
namespace {

#include "smoothfields_spirv.inc"

// On: plugins with API level 24 can smooth the fields.
constexpr bool kAvailable = true;

// The client's GS fragment shader as wgpu builds it, with image loads unchecked (robust image access) or restricted.
constexpr size_t kUncheckedSize = 3051 * 4, kRestrictedSize = 3093 * 4;
constexpr uint64_t kUncheckedHash = 0xf1bf00fe4bc1d827ULL, kRestrictedHash = 0xb7d1ee3639a6b34cULL;
// Code larger than this is not kept for rebuilding (the game's shaders are far smaller).
constexpr size_t kMaxKeptCode = 1u << 20;

uint32_t Bits(float f)
{
    uint32_t u;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

std::atomic<bool> g_enabled{false};
std::atomic<int> g_taps{4};
std::atomic<float> g_spread{1.0f};
// Bumped on every settings change; a twin built with an older value is rebuilt at its next bind.
std::atomic<uint32_t> g_gen{1};
// Pipelines with a twin; ResolvePipeline skips the lock while there are none.
std::atomic<uint32_t> g_tracked{0};

float Softness(float s) { return !std::isfinite(s) ? 1.0f : s < 0.5f ? 0.0f : std::clamp(s, 1.0f, 3.0f); }

struct Start {
    bool hooks = false;
};

const Start& StartState()
{
    static const Start s = [] {
        Start r;
        if (!kAvailable)
            return r;
        const std::wstring ini = HomeDir() + L"\\overlay.ini";
        // The pipeline hooks go in only when a plugin asked for Smooth Fields (ChaosGate writes enabled=1 while one
        // does). Then off, on again and the settings apply live; a first request needs a restart.
        r.hooks = GetPrivateProfileIntW(L"smoothfields", L"enabled", 0, ini.c_str()) == 1;
        if (!r.hooks)
            return r;
        g_enabled = true;
        g_taps = std::clamp<int>(int(GetPrivateProfileIntW(L"smoothfields", L"taps", 4, ini.c_str())), 2, 8);
        wchar_t text[32] = {};
        GetPrivateProfileStringW(L"smoothfields", L"softness", L"1", text, 32, ini.c_str());
        g_spread = Softness(std::wcstof(text, nullptr));
        Log("smoothfields: %s at start (softness %.2f, taps %d); on, off and settings apply live",
            g_enabled.load() ? "on" : "off", g_spread.load(), g_taps.load());
        return r;
    }();
    return s;
}

struct Module {
    VkDevice device = VK_NULL_HANDLE;
    // 0 not the GS shader, 1 unchecked, 2 restricted.
    int gs = 0;
    std::vector<uint32_t> code;
};

struct Stage {
    VkShaderStageFlagBits stage{};
    // Our own copy of the game's module (the game may destroy its own once the pipeline exists); null for fragment.
    VkShaderModule own = VK_NULL_HANDLE;
    std::string name;
    bool hasSpec = false;
    std::vector<VkSpecializationMapEntry> mapEntries;
    std::vector<uint8_t> specData;
};

struct Twin {
    VkDevice device = VK_NULL_HANDLE;
    bool restricted = false;
    uint32_t builtGen = 0;
    bool failed = false;
    VkPipeline smooth = VK_NULL_HANDLE;
    // Twins replaced by a settings change; a command buffer in flight may still use them, so they go with the stock one.
    std::vector<VkPipeline> retired;
    VkPipelineCreateFlags flags = 0;
    std::vector<Stage> stages;
    VkPipelineVertexInputStateCreateInfo vi{};
    std::vector<VkVertexInputBindingDescription> viBindings;
    std::vector<VkVertexInputAttributeDescription> viAttrs;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    bool hasTess = false;
    VkPipelineTessellationStateCreateInfo tess{};
    bool hasVp = false;
    VkPipelineViewportStateCreateInfo vp{};
    std::vector<VkViewport> viewports;
    std::vector<VkRect2D> scissors;
    VkPipelineRasterizationStateCreateInfo rast{};
    bool hasMs = false;
    VkPipelineMultisampleStateCreateInfo ms{};
    std::vector<VkSampleMask> sampleMasks;
    bool hasDs = false;
    VkPipelineDepthStencilStateCreateInfo ds{};
    bool hasCb = false;
    VkPipelineColorBlendStateCreateInfo cb{};
    std::vector<VkPipelineColorBlendAttachmentState> cbAttachments;
    bool hasDyn = false;
    VkPipelineDynamicStateCreateInfo dyn{};
    std::vector<VkDynamicState> dynStates;
    bool hasDynRender = false;
    std::vector<VkFormat> colorFormats;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED, stencilFormat = VK_FORMAT_UNDEFINED;
    uint32_t viewMask = 0;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    uint32_t subpass = 0;
};

std::mutex g_lock;
std::unordered_map<uint64_t, Module> g_modules;
std::unordered_map<uint64_t, Twin> g_twins;

template<size_t N>
void Code(std::vector<uint32_t>& code, const uint32_t (&w)[N], size_t kAt, size_t bAt, size_t tAt, size_t sAt)
{
    float k = 1;
    const bool remap = ultrawide::VkSceneRemap(k);
    code.assign(std::begin(w), std::end(w));
    code[kAt] = Bits(remap ? k : 1.0f);
    code[bAt] = Bits(remap ? (1.0f - k) / 2 : 0.0f);
    code[tAt] = Bits(float(g_taps.load()));
    code[sAt] = Bits(g_spread.load());
}

// Caller holds g_lock.
VkPipeline Build(Twin& t, PFN_vkCreateShaderModule cm, PFN_vkDestroyShaderModule dm, PFN_vkCreateGraphicsPipelines cp)
{
    if (!cm || !dm || !cp)
        return VK_NULL_HANDLE;
    std::vector<uint32_t> code;
    if (t.restricted)
        Code(code, smoothRestrict, smoothRestrictK, smoothRestrictB, smoothRestrictTaps, smoothRestrictSpread);
    else
        Code(code, smoothUnchecked, smoothUncheckedK, smoothUncheckedB, smoothUncheckedTaps, smoothUncheckedSpread);
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = code.size() * sizeof(uint32_t);
    smci.pCode = code.data();
    VkShaderModule frag = VK_NULL_HANDLE;
    if (cm(t.device, &smci, nullptr, &frag) != VK_SUCCESS || !frag)
        return VK_NULL_HANDLE;
    std::vector<VkSpecializationInfo> specs(t.stages.size());
    std::vector<VkPipelineShaderStageCreateInfo> stages(t.stages.size());
    for (size_t i = 0; i < t.stages.size(); ++i) {
        const Stage& s = t.stages[i];
        VkPipelineShaderStageCreateInfo& st = stages[i];
        st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = s.stage;
        st.module = s.stage == VK_SHADER_STAGE_FRAGMENT_BIT ? frag : s.own;
        st.pName = s.name.c_str();
        if (s.hasSpec) {
            specs[i] = {uint32_t(s.mapEntries.size()), s.mapEntries.data(), s.specData.size(), s.specData.data()};
            st.pSpecializationInfo = &specs[i];
        }
    }
    auto vi = t.vi;
    vi.vertexBindingDescriptionCount = uint32_t(t.viBindings.size());
    vi.pVertexBindingDescriptions = t.viBindings.data();
    vi.vertexAttributeDescriptionCount = uint32_t(t.viAttrs.size());
    vi.pVertexAttributeDescriptions = t.viAttrs.data();
    auto vp = t.vp;
    if (t.hasVp) {
        vp.pViewports = t.viewports.empty() ? nullptr : t.viewports.data();
        vp.pScissors = t.scissors.empty() ? nullptr : t.scissors.data();
    }
    auto ms = t.ms;
    if (t.hasMs)
        ms.pSampleMask = t.sampleMasks.empty() ? nullptr : t.sampleMasks.data();
    auto cb = t.cb;
    if (t.hasCb) {
        cb.attachmentCount = uint32_t(t.cbAttachments.size());
        cb.pAttachments = t.cbAttachments.data();
    }
    auto dyn = t.dyn;
    if (t.hasDyn) {
        dyn.dynamicStateCount = uint32_t(t.dynStates.size());
        dyn.pDynamicStates = t.dynStates.data();
    }
    VkPipelineRenderingCreateInfo dr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    if (t.hasDynRender) {
        dr.viewMask = t.viewMask;
        dr.colorAttachmentCount = uint32_t(t.colorFormats.size());
        dr.pColorAttachmentFormats = t.colorFormats.data();
        dr.depthAttachmentFormat = t.depthFormat;
        dr.stencilAttachmentFormat = t.stencilFormat;
    }
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.pNext = t.hasDynRender ? &dr : nullptr;
    ci.flags = t.flags & ~(VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT);
    ci.stageCount = uint32_t(stages.size());
    ci.pStages = stages.data();
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &t.ia;
    ci.pTessellationState = t.hasTess ? &t.tess : nullptr;
    ci.pViewportState = t.hasVp ? &vp : nullptr;
    ci.pRasterizationState = &t.rast;
    ci.pMultisampleState = t.hasMs ? &ms : nullptr;
    ci.pDepthStencilState = t.hasDs ? &t.ds : nullptr;
    ci.pColorBlendState = t.hasCb ? &cb : nullptr;
    ci.pDynamicState = t.hasDyn ? &dyn : nullptr;
    ci.layout = t.layout;
    ci.renderPass = t.renderPass;
    ci.subpass = t.subpass;
    ci.basePipelineIndex = -1;
    VkPipeline out = VK_NULL_HANDLE;
    const VkResult r = cp(t.device, VK_NULL_HANDLE, 1, &ci, nullptr, &out);
    dm(t.device, frag, nullptr);
    if (r != VK_SUCCESS) {
        Log("smoothfields: twin pipeline not built (VkResult %d); the stock one is used", int(r));
        return VK_NULL_HANDLE;
    }
    return out;
}

void Free(Twin& t, PFN_vkDestroyPipeline dp, PFN_vkDestroyShaderModule dm)
{
    if (dp) {
        if (t.smooth)
            dp(t.device, t.smooth, nullptr);
        for (VkPipeline p : t.retired)
            dp(t.device, p, nullptr);
    }
    if (dm)
        for (const Stage& s : t.stages)
            if (s.own)
                dm(t.device, s.own, nullptr);
}

template<typename T>
void Copy(std::vector<T>& dst, const T* src, uint32_t n)
{
    if (src && n)
        dst.assign(src, src + n);
}

} // namespace

bool HooksWanted() { return StartState().hooks; }

bool Enabled() { return HooksWanted() && g_enabled.load(std::memory_order_relaxed); }

void SetSettings(bool enabled, int taps, float softness)
{
    if (!HooksWanted())
        return;
    const int t = std::clamp(taps, 2, 8);
    const float s = Softness(softness);
    const bool was = g_enabled.exchange(enabled);
    const bool tune = g_taps.exchange(t) != t || g_spread.exchange(s) != s;
    if (tune)
        g_gen.fetch_add(1);
    if (was != enabled || tune)
        Log("smoothfields: %s (softness %.2f, taps %d)", enabled ? "on" : "off", s, t);
}

void OnShaderModuleCreated(VkDevice device, VkShaderModule mod, const uint32_t* code, size_t codeSize,
                           uint64_t stockHash, size_t stockSize)
{
    if (!HooksWanted() || !mod || !code || codeSize > kMaxKeptCode)
        return;
    Module m;
    m.device = device;
    if (stockSize == kUncheckedSize && stockHash == kUncheckedHash)
        m.gs = 1;
    else if (stockSize == kRestrictedSize && stockHash == kRestrictedHash)
        m.gs = 2;
    else
        m.code.assign(code, code + codeSize / sizeof(uint32_t));
    std::lock_guard<std::mutex> lk(g_lock);
    g_modules[uint64_t(mod)] = std::move(m);
}

void OnShaderModuleDestroyed(VkShaderModule mod)
{
    if (!HooksWanted() || !mod)
        return;
    std::lock_guard<std::mutex> lk(g_lock);
    g_modules.erase(uint64_t(mod));
}

void OnCreateGraphicsPipelines(VkDevice dev, PFN_vkCreateShaderModule cm, PFN_vkDestroyShaderModule dm,
                               PFN_vkCreateGraphicsPipelines cp, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
                               const VkPipeline* pipes)
{
    if (!HooksWanted() || !infos || !pipes || !cm || !dm)
        return;
    std::lock_guard<std::mutex> lk(g_lock);
    for (uint32_t i = 0; i < count; ++i) {
        if (!pipes[i])
            continue;
        const VkGraphicsPipelineCreateInfo& ci = infos[i];
        int gs = 0;
        for (uint32_t s = 0; s < ci.stageCount; ++s)
            if (ci.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
                auto it = g_modules.find(uint64_t(ci.pStages[s].module));
                if (it != g_modules.end())
                    gs = it->second.gs;
                break;
            }
        if (!gs)
            continue;
        Twin t;
        t.device = dev;
        t.restricted = gs == 2;
        t.flags = ci.flags;
        t.layout = ci.layout;
        t.renderPass = ci.renderPass;
        t.subpass = ci.subpass;
        bool complete = true;
        for (uint32_t s = 0; s < ci.stageCount; ++s) {
            const VkPipelineShaderStageCreateInfo& src = ci.pStages[s];
            Stage st;
            st.stage = src.stage;
            st.name = src.pName ? src.pName : "main";
            if (src.stage != VK_SHADER_STAGE_FRAGMENT_BIT) {
                auto it = g_modules.find(uint64_t(src.module));
                if (it == g_modules.end() || it->second.code.empty()) {
                    complete = false;
                    break;
                }
                VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                mci.codeSize = it->second.code.size() * sizeof(uint32_t);
                mci.pCode = it->second.code.data();
                if (cm(dev, &mci, nullptr, &st.own) != VK_SUCCESS || !st.own) {
                    complete = false;
                    break;
                }
            }
            if (const VkSpecializationInfo* sp = src.pSpecializationInfo) {
                st.hasSpec = true;
                Copy(st.mapEntries, sp->pMapEntries, sp->mapEntryCount);
                if (sp->pData && sp->dataSize) {
                    const auto* b = static_cast<const uint8_t*>(sp->pData);
                    st.specData.assign(b, b + sp->dataSize);
                }
            }
            t.stages.push_back(std::move(st));
        }
        if (!complete) {
            Free(t, nullptr, dm);
            Log("smoothfields: a GS pipeline's other stages were not seen; it stays stock");
            continue;
        }
        if (const auto* v = ci.pVertexInputState) {
            t.vi = *v;
            t.vi.pNext = nullptr;
            Copy(t.viBindings, v->pVertexBindingDescriptions, v->vertexBindingDescriptionCount);
            Copy(t.viAttrs, v->pVertexAttributeDescriptions, v->vertexAttributeDescriptionCount);
        }
        if (ci.pInputAssemblyState) {
            t.ia = *ci.pInputAssemblyState;
            t.ia.pNext = nullptr;
        }
        if (ci.pTessellationState) {
            t.hasTess = true;
            t.tess = *ci.pTessellationState;
            t.tess.pNext = nullptr;
        }
        if (const auto* v = ci.pViewportState) {
            t.hasVp = true;
            t.vp = *v;
            t.vp.pNext = nullptr;
            Copy(t.viewports, v->pViewports, v->viewportCount);
            Copy(t.scissors, v->pScissors, v->scissorCount);
        }
        if (ci.pRasterizationState) {
            t.rast = *ci.pRasterizationState;
            t.rast.pNext = nullptr;
        }
        if (const auto* v = ci.pMultisampleState) {
            t.hasMs = true;
            t.ms = *v;
            t.ms.pNext = nullptr;
            Copy(t.sampleMasks, v->pSampleMask, std::max(1u, (uint32_t(v->rasterizationSamples) + 31) / 32));
        }
        if (ci.pDepthStencilState) {
            t.hasDs = true;
            t.ds = *ci.pDepthStencilState;
            t.ds.pNext = nullptr;
        }
        if (const auto* v = ci.pColorBlendState) {
            t.hasCb = true;
            t.cb = *v;
            t.cb.pNext = nullptr;
            Copy(t.cbAttachments, v->pAttachments, v->attachmentCount);
        }
        if (const auto* v = ci.pDynamicState) {
            t.hasDyn = true;
            t.dyn = *v;
            t.dyn.pNext = nullptr;
            Copy(t.dynStates, v->pDynamicStates, v->dynamicStateCount);
        }
        for (auto* e = static_cast<const VkBaseInStructure*>(ci.pNext); e; e = e->pNext)
            if (e->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                const auto* r = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(e);
                t.hasDynRender = true;
                t.viewMask = r->viewMask;
                t.depthFormat = r->depthAttachmentFormat;
                t.stencilFormat = r->stencilAttachmentFormat;
                Copy(t.colorFormats, r->pColorAttachmentFormats, r->colorAttachmentCount);
                break;
            }
        if (g_enabled) {
            t.builtGen = g_gen;
            t.smooth = Build(t, cm, dm, cp);
            t.failed = !t.smooth;
        }
        auto [it, added] = g_twins.try_emplace(uint64_t(pipes[i]));
        if (!added)
            Free(it->second, nullptr, dm);
        it->second = std::move(t);
        if (added)
            g_tracked.fetch_add(1);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            float k = 1;
            Log("smoothfields: GS pipeline twinned%s", ultrawide::VkSceneRemap(k) ? ", with Fragment Ultrawide's scene remap" : "");
        }
    }
}

VkPipeline ResolvePipeline(VkDevice, PFN_vkCreateShaderModule cm, PFN_vkDestroyShaderModule dm,
                           PFN_vkCreateGraphicsPipelines cp, VkPipeline stock)
{
    if (!stock || !g_tracked.load(std::memory_order_relaxed) || !Enabled())
        return stock;
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_twins.find(uint64_t(stock));
    if (it == g_twins.end())
        return stock;
    Twin& t = it->second;
    const uint32_t gen = g_gen.load();
    // A failed build is tried again only after the next settings change.
    if (t.builtGen != gen) {
        t.builtGen = gen;
        if (VkPipeline fresh = Build(t, cm, dm, cp)) {
            if (t.smooth)
                t.retired.push_back(t.smooth);
            t.smooth = fresh;
            t.failed = false;
        } else {
            t.failed = !t.smooth;
        }
    }
    return t.smooth ? t.smooth : stock;
}

void OnDestroyPipeline(VkDevice, PFN_vkDestroyPipeline dp, PFN_vkDestroyShaderModule dm, VkPipeline p)
{
    if (!p || !g_tracked.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_twins.find(uint64_t(p));
    if (it == g_twins.end())
        return;
    Free(it->second, dp, dm);
    g_twins.erase(it);
    g_tracked.fetch_sub(1);
}

void OnDeviceDestroyed(VkDevice dev, PFN_vkDestroyPipeline dp, PFN_vkDestroyShaderModule dm)
{
    if (!HooksWanted())
        return;
    std::lock_guard<std::mutex> lk(g_lock);
    for (auto it = g_twins.begin(); it != g_twins.end();) {
        if (it->second.device == dev) {
            Free(it->second, dp, dm);
            it = g_twins.erase(it);
            g_tracked.fetch_sub(1);
        } else {
            ++it;
        }
    }
    for (auto it = g_modules.begin(); it != g_modules.end();)
        it = it->second.device == dev ? g_modules.erase(it) : std::next(it);
}

} // namespace cg::smoothfields
