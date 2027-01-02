#include "vkcommon.h"
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "dx12.h"
#include "imgui.h"
#include "imgui_impl_vulkan.h"
#include "log.h"
#include "post.h"
#include "post_vk.h"
#include "memory.h"
#include "overlay.h"
#include "perf.h"
#include "renderer.h"
#include "texswap.h"
#include "shaderpatch.h"
#include "smoothfields.h"
#include "hudlayout.h"
#include "ink.h"
#include "light.h"
#include "toon.h"
#include "ultrawide.h"

namespace {
template <typename T> void* Key(T handle) { return *reinterpret_cast<void**>(handle); }

#define CG_INSTANCE_FUNCS(X) \
    X(DestroyInstance) X(CreateWin32SurfaceKHR) X(DestroySurfaceKHR) \
    X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceFormatProperties)

#define CG_DEVICE_FUNCS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(GetDeviceQueue2) X(DeviceWaitIdle) \
    X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) X(QueuePresentKHR) X(QueueSubmit) \
    X(CreateImageView) X(DestroyImageView) X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(CreateRenderPass) X(DestroyRenderPass) X(CreateCommandPool) X(DestroyCommandPool) \
    X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindDescriptorSets) \
    X(CmdPushConstants) X(CmdBindVertexBuffers) X(CmdNextSubpass) X(CmdDrawIndexed) \
    X(CmdDrawIndirect) X(CmdDrawIndexedIndirect) X(CmdBindIndexBuffer) X(CmdPipelineBarrier) \
    X(CmdSetBlendConstants) X(CmdSetDepthBias) X(CmdSetDepthBounds) X(CmdSetLineWidth) \
    X(CmdSetStencilCompareMask) X(CmdSetStencilWriteMask) X(CmdSetStencilReference) X(CmdClearAttachments) \
    X(CmdExecuteCommands) X(CmdBeginQuery) X(CmdEndQuery) X(CmdWriteTimestamp) \
    X(CmdDraw) X(CmdSetViewport) X(CmdSetScissor) X(CreateShaderModule) \
    X(DestroyShaderModule) X(CreateGraphicsPipelines) X(DestroyPipeline) \
    X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(CreateSemaphore) X(DestroySemaphore) X(QueueWaitIdle)

#define CG_DECLARE(name) PFN_vk##name name = nullptr;

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    uint32_t apiVersion = VK_API_VERSION_1_0;
    CG_INSTANCE_FUNCS(CG_DECLARE)
};

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    InstanceData* inst = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
    VkPhysicalDeviceProperties props{};
    // MoltenVK: extra swapchain usage turns off Metal's framebufferOnly, so the post filter adds none.
    bool portability = false;
    std::vector<VkQueueFamilyProperties> families;
    std::unordered_map<VkQueue, uint32_t> queueFamily;
    CG_DEVICE_FUNCS(CG_DECLARE)
    void* key = nullptr;
    // What the game would get for these without this layer's hook, resolved when it asks.
    std::atomic<PFN_vkBeginCommandBuffer> nextBegin{nullptr};
    std::atomic<PFN_vkEndCommandBuffer> nextEnd{nullptr};
};

struct SwapchainData {
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    DeviceData* dev = nullptr;
    HWND hwnd = nullptr;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage> images;

    bool ready = false;
    bool failed = false;
    uint32_t family = UINT32_MAX;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkCommandBuffer> cmds;
    std::vector<VkFence> fences;
    std::vector<VkSemaphore> semaphores;
    VkImageUsageFlags usage = 0;
    cg::post::vk::Swap* post = nullptr;
};

std::mutex g_mapLock;
std::unordered_map<void*, InstanceData*> g_instances;
std::unordered_map<void*, DeviceData*> g_devices;
std::unordered_map<VkSurfaceKHR, HWND> g_surfaces;
std::unordered_map<VkSwapchainKHR, SwapchainData*> g_swapchains;

InstanceData* FindInstance(void* key)
{
    std::lock_guard<std::mutex> lk(g_mapLock);
    auto it = g_instances.find(key);
    return it == g_instances.end() ? nullptr : it->second;
}

DeviceData* FindDevice(void* key)
{
    std::lock_guard<std::mutex> lk(g_mapLock);
    auto it = g_devices.find(key);
    return it == g_devices.end() ? nullptr : it->second;
}

// Last device seen by the command recording hooks, read without g_mapLock; cleared before the device is freed.
std::atomic<DeviceData*> g_recordDevice{nullptr};

DeviceData* RecordDevice(void* key)
{
    DeviceData* d = g_recordDevice.load(std::memory_order_acquire);
    if (d && d->key == key)
        return d;
    d = FindDevice(key);
    if (d)
        g_recordDevice.store(d, std::memory_order_release);
    return d;
}

SwapchainData* FindSwapchain(VkSwapchainKHR sc)
{
    std::lock_guard<std::mutex> lk(g_mapLock);
    auto it = g_swapchains.find(sc);
    return it == g_swapchains.end() ? nullptr : it->second;
}

const char* PresentModeName(VkPresentModeKHR m)
{
    switch (m) {
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
    case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo-relaxed";
    default: return "other";
    }
}

// ---------------------------------------------------------------- instance

VkLayerInstanceCreateInfo* FindInstanceChain(const VkInstanceCreateInfo* ci, VkLayerFunction fn)
{
    auto* p = (VkLayerInstanceCreateInfo*)ci->pNext;
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && p->function == fn))
        p = (VkLayerInstanceCreateInfo*)p->pNext;
    return p;
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* out)
{
    VkLayerInstanceCreateInfo* link = FindInstanceChain(ci, VK_LAYER_LINK_INFO);
    if (!link || !link->u.pLayerInfo)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    cg::ink::EditShader(true);
    cg::toon::Install(true);
    auto create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(ci, alloc, out);
    if (r != VK_SUCCESS)
        return r;

    auto* d = new InstanceData();
    d->instance = *out;
    d->gipa = gipa;
    if (ci->pApplicationInfo && ci->pApplicationInfo->apiVersion)
        d->apiVersion = ci->pApplicationInfo->apiVersion;
#define CG_LOAD(name) d->name = (PFN_vk##name)gipa(*out, "vk" #name);
    CG_INSTANCE_FUNCS(CG_LOAD)
#undef CG_LOAD
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        g_instances[Key(*out)] = d;
    }
    const char* app = ci->pApplicationInfo && ci->pApplicationInfo->pApplicationName ? ci->pApplicationInfo->pApplicationName : "?";
    const char* engine = ci->pApplicationInfo && ci->pApplicationInfo->pEngineName ? ci->pApplicationInfo->pEngineName : "?";
    cg::Log("vkCreateInstance app=%s engine=%s api=%u.%u extensions=%u", app, engine,
            VK_API_VERSION_MAJOR(d->apiVersion), VK_API_VERSION_MINOR(d->apiVersion), ci->enabledExtensionCount);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL CG_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* alloc)
{
    InstanceData* d = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = g_instances.find(Key(instance));
        if (it != g_instances.end()) {
            d = it->second;
            g_instances.erase(it);
        }
    }
    if (!d)
        return;
    d->DestroyInstance(instance, alloc);
    cg::Log("vkDestroyInstance");
    delete d;
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR* ci,
                                                        const VkAllocationCallbacks* alloc, VkSurfaceKHR* out)
{
    InstanceData* d = FindInstance(Key(instance));
    if (!d || !d->CreateWin32SurfaceKHR)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->CreateWin32SurfaceKHR(instance, ci, alloc, out);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lk(g_mapLock);
        g_surfaces[*out] = ci->hwnd;
    }
    if (r == VK_SUCCESS)
        cg::ultrawide::NoteWindow(cg::ultrawide::Vk, ci->hwnd);
    cg::Log("vkCreateWin32SurfaceKHR hwnd=%p result=%d", (void*)ci->hwnd, r);
    return r;
}

VKAPI_ATTR void VKAPI_CALL CG_DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* alloc)
{
    InstanceData* d = FindInstance(Key(instance));
    bool last;
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        last = g_surfaces.erase(surface) && g_surfaces.empty();
    }
    if (last)
        cg::light::End();
    if (d && d->DestroySurfaceKHR)
        d->DestroySurfaceKHR(instance, surface, alloc);
}

// ---------------------------------------------------------------- device

VkLayerDeviceCreateInfo* FindDeviceChain(const VkDeviceCreateInfo* ci, VkLayerFunction fn)
{
    auto* p = (VkLayerDeviceCreateInfo*)ci->pNext;
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && p->function == fn))
        p = (VkLayerDeviceCreateInfo*)p->pNext;
    return p;
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* ci,
                                               const VkAllocationCallbacks* alloc, VkDevice* out)
{
    InstanceData* inst = FindInstance(Key(physical));
    VkLayerDeviceCreateInfo* link = FindDeviceChain(ci, VK_LAYER_LINK_INFO);
    if (!inst || !link || !link->u.pLayerInfo)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    auto create = (PFN_vkCreateDevice)gipa(inst->instance, "vkCreateDevice");
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(physical, ci, alloc, out);
    if (r != VK_SUCCESS)
        return r;

    auto* d = new DeviceData();
    d->device = *out;
    d->physical = physical;
    d->inst = inst;
    d->gdpa = gdpa;
    if (VkLayerDeviceCreateInfo* cb = FindDeviceChain(ci, VK_LOADER_DATA_CALLBACK))
        d->setLoaderData = cb->u.pfnSetDeviceLoaderData;
#define CG_LOAD(name) d->name = (PFN_vk##name)gdpa(*out, "vk" #name);
    CG_DEVICE_FUNCS(CG_LOAD)
#undef CG_LOAD
    inst->GetPhysicalDeviceProperties(physical, &d->props);
    d->portability = d->props.vendorID == 0x106B;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i)
        d->portability = d->portability || strcmp(ci->ppEnabledExtensionNames[i], "VK_KHR_portability_subset") == 0;
    uint32_t n = 0;
    inst->GetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
    d->families.resize(n);
    inst->GetPhysicalDeviceQueueFamilyProperties(physical, &n, d->families.data());
    VkPhysicalDeviceMemoryProperties memProps{};
    if (inst->GetPhysicalDeviceMemoryProperties)
        inst->GetPhysicalDeviceMemoryProperties(physical, &memProps);
    uint32_t blitFormats = 0;
    if (inst->GetPhysicalDeviceFormatProperties) {
        const VkFormat formats[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
        const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        for (uint32_t i = 0; i < 4; ++i) {
            VkFormatProperties fp{};
            inst->GetPhysicalDeviceFormatProperties(physical, formats[i], &fp);
            if ((fp.optimalTilingFeatures & blit) == blit)
                blitFormats |= 1u << i;
        }
    }
    cg::texswap::OnCreateDevice(Key(*out), *out, gdpa, d->setLoaderData, d->props, memProps, d->families.data(), n, blitFormats);
    d->key = Key(*out);
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        g_devices[Key(*out)] = d;
    }
    snprintf(cg::stats.gpuName, sizeof(cg::stats.gpuName), "%s", d->props.deviceName);
    cg::stats.driverVersion = d->props.driverVersion;
    cg::stats.deviceApi = d->props.apiVersion;
    cg::Log("vkCreateDevice gpu=\"%s\" api=%u.%u.%u families=%u loaderData=%d", d->props.deviceName,
            VK_API_VERSION_MAJOR(d->props.apiVersion), VK_API_VERSION_MINOR(d->props.apiVersion),
            VK_API_VERSION_PATCH(d->props.apiVersion), n, d->setLoaderData != nullptr);
    return VK_SUCCESS;
}

void DestroySwapchainResources(SwapchainData* s);

VKAPI_ATTR void VKAPI_CALL CG_DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc)
{
    DeviceData* d = nullptr;
    std::vector<SwapchainData*> orphans;
    if (DeviceData* live = FindDevice(Key(device)))
        cg::post::vk::WaitCompile(live);
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = g_devices.find(Key(device));
        if (it != g_devices.end()) {
            d = it->second;
            g_devices.erase(it);
        }
        for (auto it2 = g_swapchains.begin(); it2 != g_swapchains.end();) {
            if (it2->second->dev == d) {
                orphans.push_back(it2->second);
                it2 = g_swapchains.erase(it2);
            } else {
                ++it2;
            }
        }
    }
    if (!d)
        return;
    d->DeviceWaitIdle(device);
    cg::smoothfields::OnDeviceDestroyed(device, d->DestroyPipeline, d->DestroyShaderModule);
    cg::post::vk::DeviceGone(d);
    cg::overlay::OnDeviceDestroyed(d);
    cg::texswap::OnDestroyDevice(Key(device));
    for (SwapchainData* s : orphans) {
        DestroySwapchainResources(s);
        delete s;
    }
    d->DestroyDevice(device, alloc);
    cg::Log("vkDestroyDevice presents=%llu overlay_frames=%llu", (unsigned long long)cg::stats.presents.load(),
            (unsigned long long)cg::stats.overlayFrames.load());
    DeviceData* recording = d;
    g_recordDevice.compare_exchange_strong(recording, nullptr);
    delete d;
}

VKAPI_ATTR void VKAPI_CALL CG_GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return;
    d->GetDeviceQueue(device, family, index, queue);
    if (*queue) {
        {
            std::lock_guard<std::mutex> lk(g_mapLock);
            d->queueFamily[*queue] = family;
        }
        cg::texswap::OnGetQueue(Key(device), *queue, family);
    }
}

VKAPI_ATTR void VKAPI_CALL CG_GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d || !d->GetDeviceQueue2)
        return;
    d->GetDeviceQueue2(device, info, queue);
    if (*queue) {
        {
            std::lock_guard<std::mutex> lk(g_mapLock);
            d->queueFamily[*queue] = info->queueFamilyIndex;
        }
        cg::texswap::OnGetQueue(Key(device), *queue, info->queueFamilyIndex);
    }
}

// ---------------------------------------------------------------- swapchain

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* ci,
                                                     const VkAllocationCallbacks* alloc, VkSwapchainKHR* out)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;

    // Transfer source lets the post filter copy the finished frame, sampled lets its Lottes grid read it without a copy.
    // Only what the surface and format support is added; without them only the filter is unavailable or slower.
    VkSwapchainCreateInfoKHR patched = *ci;
    patched.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkImageUsageFlags extra = 0;
#ifdef CG_TEST
    const bool plainUsage = GetEnvironmentVariableA("CHAOSGATE_TEST_PLAIN_USAGE", nullptr, 0) != 0;
#else
    const bool plainUsage = false;
#endif
    auto caps = d->inst ? (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)d->inst->gipa(d->inst->instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")
                        : nullptr;
    VkSurfaceCapabilitiesKHR sc{};
    if (!d->portability && !plainUsage && caps && d->inst->GetPhysicalDeviceFormatProperties &&
        caps(d->physical, ci->surface, &sc) == VK_SUCCESS) {
        VkFormatProperties fp{};
        d->inst->GetPhysicalDeviceFormatProperties(d->physical, ci->imageFormat, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)
            extra |= sc.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
            extra |= sc.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT;
    }
    patched.imageUsage |= extra;
    VkResult r = d->CreateSwapchainKHR(device, &patched, alloc, out);
    // A failed create retires oldSwapchain, so only a first swapchain may be retried as the game asked for it.
    if (r != VK_SUCCESS && patched.imageUsage != ci->imageUsage && ci->oldSwapchain == VK_NULL_HANDLE) {
        cg::Log("vkCreateSwapchainKHR with usage 0x%X failed result=%d; retrying with the game's 0x%X", patched.imageUsage, r,
                ci->imageUsage);
        patched.imageUsage = ci->imageUsage;
        r = d->CreateSwapchainKHR(device, ci, alloc, out);
    }
    if (r != VK_SUCCESS) {
        cg::Log("vkCreateSwapchainKHR failed result=%d", r);
        return r;
    }

    cg::post::BackendReset();
    auto* s = new SwapchainData();
    s->handle = *out;
    s->dev = d;
    s->format = ci->imageFormat;
    s->extent = ci->imageExtent;
    s->presentMode = ci->presentMode;
    s->usage = patched.imageUsage;
    uint32_t n = 0;
    d->GetSwapchainImagesKHR(device, *out, &n, nullptr);
    s->images.resize(n);
    d->GetSwapchainImagesKHR(device, *out, &n, s->images.data());
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = g_surfaces.find(ci->surface);
        s->hwnd = it == g_surfaces.end() ? nullptr : it->second;
        g_swapchains[*out] = s;
    }
    cg::stats.swapchainsCreated++;
    cg::stats.swapWidth = s->extent.width;
    cg::stats.swapHeight = s->extent.height;
    cg::ultrawide::NoteSwapchain(cg::ultrawide::Vk, s->extent.width, s->extent.height);
    cg::stats.swapFormat = s->format;
    cg::stats.swapImages = n;
    cg::stats.presentMode = PresentModeName(s->presentMode);
    cg::Log("vkCreateSwapchainKHR %ux%u format=%d images=%u usage=0x%x mode=%s flags=0x%x hwnd=%p", s->extent.width,
            s->extent.height, s->format, n, patched.imageUsage, PresentModeName(s->presentMode), ci->flags, (void*)s->hwnd);
    return VK_SUCCESS;
}

void DestroySwapchainResources(SwapchainData* s)
{
    DeviceData* d = s->dev;
    VkDevice dev = d->device;
    std::vector<VkFence> live;
    for (VkFence f : s->fences)
        if (f != VK_NULL_HANDLE)
            live.push_back(f);
    if (!live.empty())
        d->WaitForFences(dev, (uint32_t)live.size(), live.data(), VK_TRUE, 2000000000ull);
    cg::post::vk::Destroy(s->post);
    for (VkFence f : s->fences) d->DestroyFence(dev, f, nullptr);
    for (VkSemaphore x : s->semaphores) d->DestroySemaphore(dev, x, nullptr);
    for (VkFramebuffer fb : s->framebuffers) d->DestroyFramebuffer(dev, fb, nullptr);
    for (VkImageView v : s->views) d->DestroyImageView(dev, v, nullptr);
    if (s->pool) d->DestroyCommandPool(dev, s->pool, nullptr);
    if (s->renderPass) d->DestroyRenderPass(dev, s->renderPass, nullptr);
    s->fences.clear();
    s->semaphores.clear();
    s->framebuffers.clear();
    s->views.clear();
    s->cmds.clear();
    s->pool = VK_NULL_HANDLE;
    s->renderPass = VK_NULL_HANDLE;
    s->ready = false;
}

VKAPI_ATTR void VKAPI_CALL CG_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* alloc)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return;
    SwapchainData* s = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = g_swapchains.find(swapchain);
        if (it != g_swapchains.end()) {
            s = it->second;
            g_swapchains.erase(it);
        }
    }
    if (s) {
        DestroySwapchainResources(s);
        delete s;
    }
    d->DestroySwapchainKHR(device, swapchain, alloc);
}

bool CreateSwapchainResources(SwapchainData* s, uint32_t family)
{
    DeviceData* d = s->dev;
    VkDevice dev = d->device;
    s->family = family;

    VkAttachmentDescription att{};
    att.format = s->format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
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
    // Write access: the post filter and the overlay begin this pass one right after the other.
    deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // Chains the final layout transition into the post filter's barriers, which all wait on this stage.
    deps[1].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = 0;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 1;
    rp.pAttachments = &att;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 2;
    rp.pDependencies = deps;
    if (d->CreateRenderPass(dev, &rp, nullptr, &s->renderPass) != VK_SUCCESS)
        return false;

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    if (d->CreateCommandPool(dev, &pci, nullptr, &s->pool) != VK_SUCCESS)
        return false;

    const uint32_t n = (uint32_t)s->images.size();
    s->views.resize(n, VK_NULL_HANDLE);
    s->framebuffers.resize(n, VK_NULL_HANDLE);
    s->cmds.resize(n, VK_NULL_HANDLE);
    s->fences.resize(n, VK_NULL_HANDLE);
    s->semaphores.resize(n, VK_NULL_HANDLE);

    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = s->pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = n;
    if (d->AllocateCommandBuffers(dev, &cai, s->cmds.data()) != VK_SUCCESS)
        return false;
    for (VkCommandBuffer cb : s->cmds) {
        if (d->setLoaderData && d->setLoaderData(dev, cb) != VK_SUCCESS)
            return false;
    }

    for (uint32_t i = 0; i < n; ++i) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = s->images[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = s->format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (d->CreateImageView(dev, &vci, nullptr, &s->views[i]) != VK_SUCCESS)
            return false;
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = s->renderPass;
        fci.attachmentCount = 1;
        fci.pAttachments = &s->views[i];
        fci.width = s->extent.width;
        fci.height = s->extent.height;
        fci.layers = 1;
        if (d->CreateFramebuffer(dev, &fci, nullptr, &s->framebuffers[i]) != VK_SUCCESS)
            return false;
        VkFenceCreateInfo fe{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fe.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (d->CreateFence(dev, &fe, nullptr, &s->fences[i]) != VK_SUCCESS)
            return false;
        VkSemaphoreCreateInfo se{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (d->CreateSemaphore(dev, &se, nullptr, &s->semaphores[i]) != VK_SUCCESS)
            return false;
    }
    s->ready = true;
    return true;
}

bool EnsureSwapchainResources(SwapchainData* s, uint32_t family)
{
    if (s->failed)
        return false;
    if (s->ready && s->family == family)
        return true;
    if (s->ready)
        DestroySwapchainResources(s);
    if (!CreateSwapchainResources(s, family)) {
        cg::Log("overlay: could not create swapchain resources; overlay disabled for this swapchain");
        DestroySwapchainResources(s);
        s->failed = true;
        return false;
    }
    return true;
}

struct PostSplit {
    DeviceData* d;
    SwapchainData* s;
    const cg::post::vk::Target* pt;
    VkCommandBuffer cmd;
    uint32_t index;
    const VkRenderPassBeginInfo* rbi;
};

// Inside the overlay's pass: the filter runs between two instances of it, with the image in the present layout.
void RunPostSplit(void* p)
{
    const PostSplit& c = *static_cast<const PostSplit*>(p);
    c.d->CmdEndRenderPass(c.cmd);
    cg::post::vk::Record(c.s->post, *c.pt, c.cmd, c.index, c.s->images[c.index], c.s->framebuffers[c.index]);
    c.d->CmdBeginRenderPass(c.cmd, c.rbi, VK_SUBPASS_CONTENTS_INLINE);
}

// Returns the semaphore the present must wait on instead of the app's, or null to present unchanged.
VkSemaphore RenderOverlay(DeviceData* d, VkQueue queue, SwapchainData* s, uint32_t index, const VkPresentInfoKHR* info)
{
    uint32_t family = UINT32_MAX;
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = d->queueFamily.find(queue);
        if (it != d->queueFamily.end())
            family = it->second;
    }
    if (family == UINT32_MAX || family >= d->families.size() || !(d->families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        return VK_NULL_HANDLE;
    if (!s->hwnd || index >= s->images.size())
        return VK_NULL_HANDLE;
    if (!EnsureSwapchainResources(s, family))
        return VK_NULL_HANDLE;

    cg::overlay::FrameTarget target{};
    target.instance = d->inst->instance;
    target.apiVersion = d->inst->apiVersion;
    target.physical = d->physical;
    target.device = d->device;
    target.deviceKey = d;
    target.queue = queue;
    target.family = family;
    target.renderPass = s->renderPass;
    target.format = s->format;
    target.hwnd = s->hwnd;
    target.width = s->extent.width;
    target.height = s->extent.height;
    target.imageCount = (uint32_t)s->images.size();

    VkDevice dev = d->device;
    VkCommandBuffer cmd = s->cmds[index];
    VkFence fence = s->fences[index];

    return cg::overlay::RenderFrame(target, [&](ImDrawData* dd) -> VkSemaphore {
        {
            cg::perf::Scoped waited{cg::perf::submitWait};
            if (d->WaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS)
                return VK_NULL_HANDLE;
        }
        // A reset fence with no submit behind it would stall the next frame; replace it with a signaled one.
        auto renewFence = [&]() {
            VkFenceCreateInfo fe{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fe.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            d->DestroyFence(dev, fence, nullptr);
            s->fences[index] = VK_NULL_HANDLE;
            if (d->CreateFence(dev, &fe, nullptr, &s->fences[index]) != VK_SUCCESS) {
                s->fences[index] = VK_NULL_HANDLE;
                s->failed = true;
            }
        };
        d->ResetFences(dev, 1, &fence);
        d->ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (d->BeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
            cg::Log("overlay: vkBeginCommandBuffer failed");
            renewFence();
            return VK_NULL_HANDLE;
        }
        const cg::post::vk::Target pt{d, dev, d->physical, family, s->renderPass, s->format, s->extent, (uint32_t)s->images.size(), s->usage,
                                      s->views.data(), s->fences.data(), d->inst->instance, queue};
        const bool postOver = cg::post::Current().p.overlay != 0;
        if (!postOver)
            cg::post::vk::Record(s->post, pt, cmd, index, s->images[index], s->framebuffers[index]);
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = s->renderPass;
        rbi.framebuffer = s->framebuffers[index];
        rbi.renderArea.extent = s->extent;
        PostSplit split{d, s, &pt, cmd, index, &rbi};
        if (postOver)
            cg::overlay::BeginPostSplit(&RunPostSplit, &split);
        d->CmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        // Textures were uploaded by textures::ProcessImGui before any viewport rendered.
        ImGui_ImplVulkan_RenderDrawData(dd, cmd);
        d->CmdEndRenderPass(cmd);
        const bool splitDone = postOver && cg::overlay::EndPostSplit();
        if (postOver && !splitDone)
            cg::post::vk::Record(s->post, pt, cmd, index, s->images[index], s->framebuffers[index]);
        if (d->EndCommandBuffer(cmd) != VK_SUCCESS) {
            cg::Log("overlay: vkEndCommandBuffer failed");
            cg::post::vk::Disarm(s->post, index);
            renewFence();
            return VK_NULL_HANDLE;
        }

        std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = info->waitSemaphoreCount;
        si.pWaitSemaphores = info->pWaitSemaphores;
        si.pWaitDstStageMask = stages.data();
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &s->semaphores[index];
        VkResult r = d->QueueSubmit(queue, 1, &si, fence);
        if (r != VK_SUCCESS) {
            cg::Log("overlay: vkQueueSubmit failed result=%d", r);
            cg::post::vk::Disarm(s->post, index);
            renewFence();
            return VK_NULL_HANDLE;
        }
        return s->semaphores[index];
    });
}

VKAPI_ATTR VkResult VKAPI_CALL CG_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info)
{
    DeviceData* d = FindDevice(Key(queue));
    if (!d)
        return VK_ERROR_DEVICE_LOST;
    if (cg::ultrawide::Enabled())
        cg::ultrawide::PublishChat(cg::ultrawide::Vk);
    cg::stats.presents++;
    cg::perf::MinuteTick();
    cg::memory::NewFrame();
    // A loader that skipped vkNegotiateLoaderLayerInterfaceVersion leaves the process unclaimed until the first present.
    if (cg::renderer::Active() == cg::renderer::None)
        cg::renderer::Claim(cg::renderer::Vulkan);
    if (info->swapchainCount == 1 && !cg::overlay::Disabled() && cg::renderer::Active() == cg::renderer::Vulkan) {
        SwapchainData* s = FindSwapchain(info->pSwapchains[0]);
        if (s && s->dev == d) {
            VkSemaphore wait = RenderOverlay(d, queue, s, info->pImageIndices[0], info);
            if (wait != VK_NULL_HANDLE) {
                VkPresentInfoKHR patched = *info;
                patched.waitSemaphoreCount = 1;
                patched.pWaitSemaphores = &wait;
                return d->QueuePresentKHR(queue, &patched);
            }
        }
    }
    return d->QueuePresentKHR(queue, info);
}

// ---------------------------------------------------------------- dispatch

PFN_vkVoidFunction DeviceHook(const char* name);

#define CG_HOOK(fn) if (!strcmp(name, "vk" #fn)) return (PFN_vkVoidFunction)&CG_##fn;

PFN_vkVoidFunction InstanceHook(const char* name)
{
    CG_HOOK(CreateInstance)
    CG_HOOK(DestroyInstance)
    CG_HOOK(CreateDevice)
    CG_HOOK(CreateWin32SurfaceKHR)
    CG_HOOK(DestroySurfaceKHR)
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL CG_GetDeviceProcAddr(VkDevice device, const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL CG_GetInstanceProcAddr(VkInstance instance, const char* name)
{
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)&CG_GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)&CG_GetDeviceProcAddr;
    if (PFN_vkVoidFunction f = InstanceHook(name))
        return f;
    if (PFN_vkVoidFunction f = DeviceHook(name))
        return f;
    if (!instance)
        return nullptr;
    InstanceData* d = FindInstance(Key(instance));
    return d ? d->gipa(instance, name) : nullptr;
}

bool IsHudViewport(const VkViewport& v)
{
    return v.x == 0 && v.width >= 512 && v.width <= 8192 && int(v.width / 512) * 512 == v.width &&
           v.y == (v.width / 512) * 448 && v.height == -v.y && v.minDepth == 0 && v.maxDepth == 1;
}

#include "interaction_split.h"
struct ActivePanel {
    VkCommandBuffer cmd;
    VkViewport view;
    unsigned draws;
    PanelPattern pattern;
    float restoreX = 0;
    VkDescriptorSet ids[8];
    VkPipeline pipe;
};
thread_local ActivePanel panel{};
struct Bindings {
    VkCommandBuffer cmd{};
    VkPipeline pipeline{};
    VkDescriptorSet sets[3]{};
};
static thread_local Bindings bindings;
static Bindings& CurrentBindings(VkCommandBuffer cmd) {
    if (bindings.cmd != cmd)
        bindings = {cmd};
    return bindings;
}
// Hold only the possible panel prefix. Replay captured commands in order
// before the next scissor, render-pass boundary or unrelated operation.
struct PendingOp {
    enum Kind { Draw, Sets, Pipe, Push, Vertices } kind;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkDescriptorSet sets[4];
    VkBuffer buffers[4];
    VkDeviceSize offsets[4];
    uint32_t dynamic[16], data[64], a, b, c, d;
};
constexpr unsigned kMaxOps = 160;
// Allocated when a thread first holds a panel: thread_local arrays are copied into every thread of the game.
static thread_local std::unique_ptr<PendingOp[]> ops;
static thread_local unsigned used = 0;
static thread_local bool resolved = false;
static void ResolvePanel(DeviceData* d, bool move = false) {
    if (resolved)
        return;
    resolved = true;
    auto cmd = panel.cmd;
    auto v = panel.view;
    if (!move)
        v.x = 0;
    d->CmdSetViewport(cmd, 0, 1, &v);
    for (unsigned i = 0; i < used; ++i) {
        auto& o = ops[i];
        switch (o.kind) {
        case PendingOp::Draw:
            d->CmdDraw(cmd, o.a, o.b, o.c, o.d);
            break;
        case PendingOp::Sets:
            d->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, o.layout, o.a, o.b, o.sets, o.c,
                                     o.dynamic);
            break;
        case PendingOp::Pipe:
            d->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, o.pipeline);
            break;
        case PendingOp::Push:
            d->CmdPushConstants(cmd, o.layout, o.a, o.b, o.c, o.data);
            break;
        case PendingOp::Vertices:
            d->CmdBindVertexBuffers(cmd, o.a, o.b, o.buffers, o.offsets);
            break;
        }
    }
    used = 0;
    if (move) {
        v.x = 0;
        d->CmdSetViewport(cmd, 0, 1, &v);
    }
}
static PendingOp* QueueOp(DeviceData* d, VkCommandBuffer cmd, PendingOp::Kind kind, bool valid = true) {
    if (panel.cmd != cmd || resolved)
        return nullptr;
    if (!valid || used == kMaxOps) {
        ResolvePanel(d);
        return nullptr;
    }
    auto& o = ops[used++];
    o.kind = kind;
    return &o;
}
static void ClearPanel(VkCommandBuffer cmd) {
    if (panel.cmd != cmd)
        return;
    auto* d = RecordDevice(Key(cmd));
    if (d) {
        ResolvePanel(d);
        panel.view.x = panel.restoreX;
        d->CmdSetViewport(cmd, 0, 1, &panel.view);
    }
    panel = {};
    used = 0;
}
VKAPI_ATTR void VKAPI_CALL CG_CmdPushConstants(VkCommandBuffer cmd, VkPipelineLayout layout,
                                               VkShaderStageFlags flags, uint32_t offset, uint32_t n,
                                               const void* values) {
    auto* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    if (auto* o = QueueOp(d, cmd, PendingOp::Push, n <= 256)) {
        o->layout = layout;
        o->a = flags;
        o->b = offset;
        o->c = n;
        std::memcpy(o->data, values, n);
        return;
    }
    d->CmdPushConstants(cmd, layout, flags, offset, n, values);
}
VKAPI_ATTR void VKAPI_CALL CG_CmdBindVertexBuffers(VkCommandBuffer cmd, uint32_t first, uint32_t n,
                                                   const VkBuffer* buffers, const VkDeviceSize* offsets) {
    auto* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    if (auto* o = QueueOp(d, cmd, PendingOp::Vertices, n <= 4)) {
        o->a = first;
        o->b = n;
        std::copy_n(buffers, n, o->buffers);
        std::copy_n(offsets, n, o->offsets);
        return;
    }
    d->CmdBindVertexBuffers(cmd, first, n, buffers, offsets);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdEndRenderPass(VkCommandBuffer commandBuffer) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    ClearPanel(commandBuffer);
    d->CmdEndRenderPass(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdNextSubpass(VkCommandBuffer commandBuffer, VkSubpassContents contents) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    ClearPanel(commandBuffer);
    d->CmdNextSubpass(commandBuffer, contents);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount,
                                             uint32_t instanceCount, uint32_t firstIndex,
                                             int32_t vertexOffset, uint32_t firstInstance) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdDrawIndexed(commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                              VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdDrawIndirect(commandBuffer, buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                     VkDeviceSize offset, uint32_t drawCount,
                                                     uint32_t stride) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdDrawIndexedIndirect(commandBuffer, buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                 VkDeviceSize offset, VkIndexType indexType) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdBindIndexBuffer(commandBuffer, buffer, offset, indexType);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdPipelineBarrier(
    VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
    VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags, memoryBarrierCount,
                          pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers,
                          imageMemoryBarrierCount, pImageMemoryBarriers);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetBlendConstants(VkCommandBuffer commandBuffer,
                                                   const float blendConstants[4]) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdSetBlendConstants(commandBuffer, blendConstants);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetDepthBias(VkCommandBuffer commandBuffer, float depthBiasConstantFactor,
                                              float depthBiasClamp, float depthBiasSlopeFactor) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdSetDepthBias(commandBuffer, depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetDepthBounds(VkCommandBuffer commandBuffer, float minDepthBounds,
                                                float maxDepthBounds) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdSetDepthBounds(commandBuffer, minDepthBounds, maxDepthBounds);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetLineWidth(VkCommandBuffer commandBuffer, float lineWidth) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdSetLineWidth(commandBuffer, lineWidth);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetStencilCompareMask(VkCommandBuffer commandBuffer,
                                                       VkStencilFaceFlags faceMask, uint32_t compareMask) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdSetStencilCompareMask(commandBuffer, faceMask, compareMask);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetStencilWriteMask(VkCommandBuffer commandBuffer,
                                                     VkStencilFaceFlags faceMask, uint32_t writeMask) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdSetStencilWriteMask(commandBuffer, faceMask, writeMask);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetStencilReference(VkCommandBuffer commandBuffer,
                                                     VkStencilFaceFlags faceMask, uint32_t reference) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdSetStencilReference(commandBuffer, faceMask, reference);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                                                  const VkClearAttachment* pAttachments, uint32_t rectCount,
                                                  const VkClearRect* pRects) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdClearAttachments(commandBuffer, attachmentCount, pAttachments, rectCount, pRects);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdExecuteCommands(VkCommandBuffer commandBuffer, uint32_t commandBufferCount,
                                                 const VkCommandBuffer* pCommandBuffers) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdExecuteCommands(commandBuffer, commandBufferCount, pCommandBuffers);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdBeginQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                                            uint32_t query, VkQueryControlFlags flags) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdBeginQuery(commandBuffer, queryPool, query, flags);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdEndQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                                          uint32_t query) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdEndQuery(commandBuffer, queryPool, query);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdWriteTimestamp(VkCommandBuffer commandBuffer,
                                                VkPipelineStageFlagBits pipelineStage, VkQueryPool queryPool,
                                                uint32_t query) {
    auto* d = RecordDevice(Key(commandBuffer));
    if (!d)
        return;
    if (panel.cmd == commandBuffer)
        ResolvePanel(d);
    d->CmdWriteTimestamp(commandBuffer, pipelineStage, queryPool, query);
}
VKAPI_ATTR void VKAPI_CALL CG_CmdBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint point,
                                              VkPipeline pipe) {
    auto* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    // Smooth Fields' twin first, so ultrawide compares, queues and replays the pipeline actually bound.
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS && cg::smoothfields::HooksWanted())
        pipe = cg::smoothfields::ResolvePipeline(d->device, d->CreateShaderModule, d->DestroyShaderModule,
                                                 d->CreateGraphicsPipelines, pipe);
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS)
        CurrentBindings(cmd).pipeline = pipe;
    if (auto* o = QueueOp(d, cmd, PendingOp::Pipe, point == VK_PIPELINE_BIND_POINT_GRAPHICS)) {
        o->pipeline = pipe;
        return;
    }
    d->CmdBindPipeline(cmd, point, pipe);
}
VKAPI_ATTR void VKAPI_CALL CG_CmdBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint point,
                                                    VkPipelineLayout layout, uint32_t first, uint32_t n,
                                                    const VkDescriptorSet* sets, uint32_t nd,
                                                    const uint32_t* offsets) {
    auto* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS)
        for (unsigned i = 0; i < n && first + i < 3; ++i)
            CurrentBindings(cmd).sets[first + i] = sets[i];
    if (auto* o = QueueOp(d, cmd, PendingOp::Sets,
                          point == VK_PIPELINE_BIND_POINT_GRAPHICS && n <= 4 && nd <= 16)) {
        o->layout = layout;
        o->a = first;
        o->b = n;
        o->c = nd;
        if (n)
            std::copy_n(sets, n, o->sets);
        if (nd)
            std::copy_n(offsets, nd, o->dynamic);
        return;
    }
    d->CmdBindDescriptorSets(cmd, point, layout, first, n, sets, nd, offsets);
}
VKAPI_ATTR void VKAPI_CALL CG_CmdDraw(VkCommandBuffer cmd, uint32_t count, uint32_t instances, uint32_t first,
                                      uint32_t start) {
    auto* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    auto draw = [&] { d->CmdDraw(cmd, count, instances, first, start); };
    if (panel.cmd != cmd) {
        draw();
        return;
    }
    auto& b = CurrentBindings(cmd);
    if (!panel.draws++)
        panel.pipe = b.pipeline;
    char key = '?';
    if (count == 6 && instances == 1 && b.pipeline && b.pipeline == panel.pipe && b.sets[0]) {
        for (unsigned i = 0; i < 8; ++i) {
            if (!panel.ids[i])
                panel.ids[i] = b.sets[0];
            if (panel.ids[i] == b.sets[0]) {
                key = char('A' + i);
                break;
            }
        }
    }
    if (auto* o = QueueOp(d, cmd, PendingOp::Draw)) {
        o->a = count;
        o->b = instances;
        o->c = first;
        o->d = start;
        panel.pattern.add(key);
        if (panel.pattern.matched)
            ResolvePanel(d, true);
        else if (!panel.pattern.possible())
            ResolvePanel(d);
    } else
        draw();
}
VKAPI_ATTR VkResult VKAPI_CALL CG_BeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info)
{
    DeviceData* d = RecordDevice(Key(cmd));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    ClearPanel(cmd);
    bindings={};
    cg::ultrawide::HudReset(cmd);
    cg::hudlayout::Reset(cmd);
    const auto next = d->nextBegin.load(std::memory_order_relaxed);
    return (next ? next : d->BeginCommandBuffer)(cmd, info);
}

VKAPI_ATTR VkResult VKAPI_CALL CG_EndCommandBuffer(VkCommandBuffer cmd)
{
    DeviceData* d = RecordDevice(Key(cmd));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    ClearPanel(cmd);
    bindings={};
    cg::ultrawide::HudReset(cmd);
    cg::hudlayout::Reset(cmd);
    const auto next = d->nextEnd.load(std::memory_order_relaxed);
    return (next ? next : d->EndCommandBuffer)(cmd);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t count,
                                            const VkViewport* viewports)
{
    ClearPanel(cmd);
    DeviceData* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    if (cg::ultrawide::Enabled() && first == 0 && count && viewports)
        {
            const bool hud = count == 1 && IsHudViewport(viewports[0]);
            cg::ultrawide::HudViewport(cmd, hud, hud ? int(viewports[0].width / 512) : 8);
        }
    if (cg::ultrawide::Enabled() && cg::ultrawide::Armed(cg::ultrawide::Vk)) {
        if (first == 0)
            cg::hudlayout::UltrawideViewportSet(cmd);
    } else if (first == 0 && count == 1 && viewports) {
        const VkViewport& v = viewports[0];
        cg::hudlayout::Viewport moved;
        const cg::hudlayout::Viewport game{v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth};
        if (cg::hudlayout::OnViewport(cmd, game, cg::hudlayout::HudUnit(game, true), moved)) {
            const VkViewport out{moved.x, moved.y, moved.width, moved.height, moved.minDepth, moved.maxDepth};
            d->CmdSetViewport(cmd, 0, 1, &out);
            return;
        }
    } else if (first == 0) {
        cg::hudlayout::Reset(cmd);
    }
    d->CmdSetViewport(cmd, first, count, viewports);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetScissor(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkRect2D* rects)
{
    ClearPanel(cmd);
    DeviceData* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    if (!cg::ultrawide::Enabled() || !cg::ultrawide::Armed(cg::ultrawide::Vk)) {
        cg::hudlayout::ScissorOut moved;
        if (first == 0 && count == 1 && rects &&
            cg::hudlayout::OnScissor(cmd, rects->offset.x, rects->offset.y, rects->offset.x + int32_t(rects->extent.width),
                                     rects->offset.y + int32_t(rects->extent.height), moved)) {
            if (moved.setViewport) {
                const VkViewport viewport{moved.viewport.x, moved.viewport.y, moved.viewport.width, moved.viewport.height,
                                          moved.viewport.minDepth, moved.viewport.maxDepth};
                d->CmdSetViewport(cmd, 0, 1, &viewport);
            }
            if (moved.remap) {
                const VkRect2D rect{{moved.left, moved.top},
                                    {uint32_t(moved.right - moved.left), uint32_t(moved.bottom - moved.top)}};
                d->CmdSetScissor(cmd, 0, 1, &rect);
                return;
            }
        }
        d->CmdSetScissor(cmd, first, count, rects);
        return;
    }
    if (!(first == 0 && count == 1 && rects)) {
        d->CmdSetScissor(cmd, first, count, rects);
        return;
    }
    const int32_t left = rects->offset.x, top = rects->offset.y;
    const int32_t right = left + int32_t(rects->extent.width), bottom = top + int32_t(rects->extent.height);
    cg::ultrawide::HudScissor hud{};
    if (!cg::ultrawide::Scissor(cg::ultrawide::Vk, cmd, left, top, right, bottom, hud) && !hud.scale)
        hud = {};
    // HUD layout moves groups from where ultrawide put them.
    cg::hudlayout::ScissorOut moved;
    // HUD layout works in the 4096 x 3584 space (scale 8). Client 0.1.825a_1 draws its HUD at scale 4 (2048 x 1792),
    // so a clip goes in converted to that space (as ultrawide's own matching does) and what comes back is converted to
    // the game's scale again.
    bool matched = false;
    if (cg::hudlayout::Enabled() && hud.scale >= 1 && hud.scale <= 16) {
        const double toHud = 8.0 / hud.scale, toGame = hud.scale / 8.0;
        auto in = [&](int32_t x) { return int32_t(std::lround(x * toHud)); };
        const cg::hudlayout::UltrawideIn uw8{hud.setViewport, hud.remap, in(hud.left), in(hud.right)};
        matched = cg::hudlayout::OnUltrawideScissor(cg::ultrawide::Vk, cmd, in(left), in(top), in(right), in(bottom), uw8,
                                                    3584, -3584, moved);
        if (matched && hud.scale != 8) {
            moved.viewport.x = float(moved.viewport.x * toGame);
            moved.viewport.y = float(moved.viewport.y * toGame);
            moved.viewport.width = float(moved.viewport.width * toGame);
            moved.viewport.height = float(moved.viewport.height * toGame);
            auto out = [&](int32_t x) { return int32_t(std::lround(x * toGame)); };
            moved.left = out(moved.left);
            moved.top = out(moved.top);
            moved.right = out(moved.right);
            moved.bottom = out(moved.bottom);
        }
    }
    if (!matched)
        moved = {};
    if (moved.setViewport) {
        const VkViewport viewport{moved.viewport.x, moved.viewport.y, moved.viewport.width, moved.viewport.height,
                                  moved.viewport.minDepth, moved.viewport.maxDepth};
        d->CmdSetViewport(cmd, 0, 1, &viewport);
    } else if (hud.setViewport) {
        const VkViewport viewport{hud.viewportX, 448.f * hud.scale, 512.f * hud.scale, -448.f * hud.scale, 0, 1};
        d->CmdSetViewport(cmd, 0, 1, &viewport);
    }
    if (moved.remap) {
        const VkRect2D rect{{moved.left, moved.top}, {uint32_t(moved.right - moved.left), uint32_t(moved.bottom - moved.top)}};
        d->CmdSetScissor(cmd, 0, 1, &rect);
        return;
    }
    if(hud.panelX<0 && !hud.remap && !moved.setViewport &&
       left==0 && top==0 && right==512*hud.scale && bottom==448*hud.scale) {
        panel={cmd,{hud.panelX,448.f*hud.scale,512.f*hud.scale,-448.f*hud.scale,0,1},0};
        panel.restoreX = hud.viewportX;
        used=0;resolved=false;
        if (!ops)
            ops = std::make_unique_for_overwrite<PendingOp[]>(kMaxOps);
    }
    if (hud.remap) {
        VkRect2D rect = *rects;
        rect.offset.x = hud.left;
        rect.extent.width = uint32_t(hud.right - hud.left);
        d->CmdSetScissor(cmd, 0, 1, &rect);
        return;
    }
    d->CmdSetScissor(cmd, first, count, rects);
}

// Smooth Fields: the GS pipeline gets a smoothed twin, bound in its place while Smooth Fields is on.
VKAPI_ATTR VkResult VKAPI_CALL CG_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                          const VkGraphicsPipelineCreateInfo* infos,
                                                          const VkAllocationCallbacks* alloc, VkPipeline* out)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d || !d->CreateGraphicsPipelines)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult r = d->CreateGraphicsPipelines(device, cache, count, infos, alloc, out);
    if (r == VK_SUCCESS)
        cg::smoothfields::OnCreateGraphicsPipelines(device, d->CreateShaderModule, d->DestroyShaderModule,
                                                    d->CreateGraphicsPipelines, count, infos, out);
    return r;
}

VKAPI_ATTR void VKAPI_CALL CG_DestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* alloc)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d || !d->DestroyPipeline)
        return;
    cg::smoothfields::OnDestroyPipeline(device, d->DestroyPipeline, d->DestroyShaderModule, pipeline);
    d->DestroyPipeline(device, pipeline, alloc);
}

// vkCmdBindPipeline: ultrawide's CG_CmdBindPipeline above resolves the twin too (one hook for both).

VKAPI_ATTR void VKAPI_CALL CG_DestroyShaderModule(VkDevice device, VkShaderModule mod, const VkAllocationCallbacks* alloc)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d || !d->DestroyShaderModule)
        return;
    cg::smoothfields::OnShaderModuleDestroyed(mod);
    d->DestroyShaderModule(device, mod, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* ci,
                                                    const VkAllocationCallbacks* alloc, VkShaderModule* out)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d || !d->CreateShaderModule)
        return VK_ERROR_INITIALIZATION_FAILED;
    return cg::shaderpatch::CreateVk(d->CreateShaderModule, device, ci, alloc, out);
}

// Chains to texswap's hook when it has one, as the game would have.
void ResolveRecordingChain(VkDevice device, const char* name)
{
    const bool begin = !strcmp(name, "vkBeginCommandBuffer");
    if (!device || (!begin && strcmp(name, "vkEndCommandBuffer")))
        return;
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return;
    PFN_vkVoidFunction hook = cg::texswap::DeviceHook(name, Key(device));
    if (begin)
        d->nextBegin.store(hook ? reinterpret_cast<PFN_vkBeginCommandBuffer>(hook) : d->BeginCommandBuffer);
    else
        d->nextEnd.store(hook ? reinterpret_cast<PFN_vkEndCommandBuffer>(hook) : d->EndCommandBuffer);
}

PFN_vkVoidFunction DeviceHook(const char* name)
{
    CG_HOOK(DestroyDevice)
    CG_HOOK(GetDeviceQueue)
    CG_HOOK(GetDeviceQueue2)
    CG_HOOK(CreateSwapchainKHR)
    CG_HOOK(DestroySwapchainKHR)
    CG_HOOK(QueuePresentKHR)
    if (cg::shaderpatch::VkWanted() || cg::smoothfields::HooksWanted()) {
        CG_HOOK(CreateShaderModule)
    }
    if (cg::smoothfields::HooksWanted()) {
        CG_HOOK(DestroyShaderModule)
        CG_HOOK(CreateGraphicsPipelines)
        CG_HOOK(DestroyPipeline)
        CG_HOOK(CmdBindPipeline)
    }
    if (cg::ultrawide::Enabled() || cg::hudlayout::Enabled()) {
        if (cg::hudlayout::Enabled() && !strcmp(name, "vkCmdSetScissor"))
            cg::hudlayout::HooksInstalled();
        CG_HOOK(BeginCommandBuffer)
        CG_HOOK(EndCommandBuffer)
        if (cg::ultrawide::Enabled()) {
            CG_HOOK(CmdBindPipeline)
            CG_HOOK(CmdBindDescriptorSets)
            CG_HOOK(CmdPushConstants)
            CG_HOOK(CmdBindVertexBuffers)
            CG_HOOK(CmdEndRenderPass)
            CG_HOOK(CmdNextSubpass)
            CG_HOOK(CmdDrawIndexed)
            CG_HOOK(CmdDrawIndirect)
            CG_HOOK(CmdDrawIndexedIndirect)
            CG_HOOK(CmdBindIndexBuffer)
            CG_HOOK(CmdPipelineBarrier)
            CG_HOOK(CmdSetBlendConstants)
            CG_HOOK(CmdSetDepthBias)
            CG_HOOK(CmdSetDepthBounds)
            CG_HOOK(CmdSetLineWidth)
            CG_HOOK(CmdSetStencilCompareMask)
            CG_HOOK(CmdSetStencilWriteMask)
            CG_HOOK(CmdSetStencilReference)
            CG_HOOK(CmdClearAttachments)
            CG_HOOK(CmdExecuteCommands)
            CG_HOOK(CmdBeginQuery)
            CG_HOOK(CmdEndQuery)
            CG_HOOK(CmdWriteTimestamp)
            CG_HOOK(CmdDraw)
        }
        CG_HOOK(CmdSetViewport)
        CG_HOOK(CmdSetScissor)
    }
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL CG_GetDeviceProcAddr(VkDevice device, const char* name)
{
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)&CG_GetDeviceProcAddr;
    if (PFN_vkVoidFunction f = DeviceHook(name)) {
        ResolveRecordingChain(device, name);
        return f;
    }
    if (!device)
        return nullptr;
    if (PFN_vkVoidFunction f = cg::texswap::DeviceHook(name, Key(device)))
        return f;
    DeviceData* d = FindDevice(Key(device));
    return d ? d->gdpa(device, name) : nullptr;
}

#undef CG_HOOK

// ImGui's Vulkan backend allocates its own command buffers; they need the loader's dispatch pointer.
VKAPI_ATTR VkResult VKAPI_CALL Wrapped_AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* out)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->AllocateCommandBuffers(device, info, out);
    if (r == VK_SUCCESS && d->setLoaderData) {
        for (uint32_t i = 0; i < info->commandBufferCount; ++i)
            d->setLoaderData(device, out[i]);
    }
    return r;
}

// Counts the backend's texture-upload queue waits.
VKAPI_ATTR VkResult VKAPI_CALL Counted_QueueWaitIdle(VkQueue queue)
{
    DeviceData* d = FindDevice(Key(queue));
    if (!d || !d->QueueWaitIdle)
        return VK_ERROR_DEVICE_LOST;
    cg::perf::queueWaits.fetch_add(1, std::memory_order_relaxed);
    cg::perf::queueWaitsTotal.fetch_add(1, std::memory_order_relaxed);
    return d->QueueWaitIdle(queue);
}

} // namespace

namespace cg::overlay {

PFN_vkVoidFunction BackendLoader(const char* name, void* user)
{
    auto* d = static_cast<DeviceData*>(user);
    if (!strcmp(name, "vkAllocateCommandBuffers"))
        return (PFN_vkVoidFunction)&Wrapped_AllocateCommandBuffers;
    if (!strcmp(name, "vkQueueWaitIdle"))
        return (PFN_vkVoidFunction)&Counted_QueueWaitIdle;
    static const char* const instancePrefixes[] = {"vkGetPhysicalDevice", "vkEnumeratePhysicalDevice", "vkEnumerateDevice",
                                                   "vkDestroySurface", "vkDestroyInstance", "vkCreateDevice"};
    for (const char* prefix : instancePrefixes)
        if (!strncmp(name, prefix, strlen(prefix)))
            return d->inst->gipa(d->inst->instance, name);
    if (PFN_vkVoidFunction f = d->gdpa(d->device, name))
        return f;
    return d->inst->gipa(d->inst->instance, name);
}

namespace {
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL PresetDeviceProc(VkDevice device, const char* name)
{
    DeviceData* d = device && name ? FindDevice(Key(device)) : nullptr;
    return d ? BackendLoader(name, d) : nullptr;
}
} // namespace

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL PresetInstanceProc(VkInstance instance, const char* name)
{
    if (!name)
        return nullptr;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)&PresetDeviceProc;
    InstanceData* i = nullptr;
    if (instance)
        i = FindInstance(Key(instance));
    else {
        std::lock_guard<std::mutex> lk(g_mapLock);
        if (!g_instances.empty())
            i = g_instances.begin()->second;
    }
    return i ? i->gipa(instance, name) : nullptr;
}

VkResult CreateSurface(void* deviceKey, HWND hwnd, VkSurfaceKHR* out)
{
    auto* d = static_cast<DeviceData*>(deviceKey);
    if (!d || !d->inst->CreateWin32SurfaceKHR)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkWin32SurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    ci.hinstance = GetModuleHandleW(nullptr);
    ci.hwnd = hwnd;
    return d->inst->CreateWin32SurfaceKHR(d->inst->instance, &ci, nullptr, out);
}

void WaitDeviceIdle(void* deviceKey)
{
    auto* d = static_cast<DeviceData*>(deviceKey);
    d->DeviceWaitIdle(d->device);
}

} // namespace cg::overlay

extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* p)
{
    if (!p || p->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT || p->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    p->loaderLayerInterfaceVersion = 2;
    p->pfnGetInstanceProcAddr = &CG_GetInstanceProcAddr;
    p->pfnGetDeviceProcAddr = &CG_GetDeviceProcAddr;
    p->pfnGetPhysicalDeviceProcAddr = nullptr;
    cg::Log("layer negotiated (interface 2)");
    if (!cg::renderer::Claim(cg::renderer::Vulkan))
        cg::Log("the DX12 overlay is active in this process; the Vulkan layer only passes calls through");
    return VK_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        // The loader unloads layers on vkDestroyInstance; the window subclass must outlive that.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
        cg::dx12::OnAttach(self);
    } else if (reason == DLL_THREAD_ATTACH) {
        // Thread attach stays on: new threads get the root breakpoints from memory.cpp's worker.
        cg::memory::OnThreadAttach();
    }
    return TRUE;
}
