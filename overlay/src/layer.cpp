#include "vkcommon.h"
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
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
#include "ultrawide_chat.h"

namespace {
#ifdef CG_ULTRAWIDE
std::atomic<uint32_t> pendingChatControls{};
std::atomic<uint32_t> visibleChatControls{};
std::atomic<uint32_t> visibleDx12ChatControls{};
#endif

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
    X(CmdBeginRenderPass) X(CmdEndRenderPass) \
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
#ifdef CG_ULTRAWIDE
    std::mutex hudViewportLock;
    std::unordered_map<VkCommandBuffer, int32_t> hudViewportShifts;
#endif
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
    cg::Log("vkCreateWin32SurfaceKHR hwnd=%p result=%d", (void*)ci->hwnd, r);
    return r;
}

VKAPI_ATTR void VKAPI_CALL CG_DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* alloc)
{
    InstanceData* d = FindInstance(Key(instance));
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        g_surfaces.erase(surface);
    }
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
#ifdef CG_ULTRAWIDE
    visibleChatControls.store(pendingChatControls.exchange(0));
#endif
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

#ifdef CG_ULTRAWIDE
// Opt-in replay-derived test for Epitaph v0.1.825a at 2560x1080.
#ifdef CG_ULTRAWIDE
bool UltrawidePluginEnabled()
{
    const auto home = std::filesystem::path(cg::HomeDir());
    if (GetFileAttributesW((home / L"plugins/FragmentUltrawide/plugin.json").c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;

    // The framework writes ordinary JSON with a top-level Enabled string array.
    // Read that array at startup, before the managed plugin host starts.
    std::ifstream file(home / L"plugins.json", std::ios::binary);
    std::string state(65536, '\0');
    file.read(state.data(), static_cast<std::streamsize>(state.size()));
    state.resize(static_cast<size_t>(file.gcount()));
    constexpr std::string_view enabledKey = "\"Enabled\"";
    const auto key = state.find(enabledKey);
    if (key == std::string::npos)
        return false;
    const auto colon = state.find_first_not_of(" \t\r\n", key + enabledKey.size());
    if (colon == std::string::npos || state[colon] != ':')
        return false;
    const auto array = state.find_first_not_of(" \t\r\n", colon + 1);
    if (array == std::string::npos || state[array] != '[')
        return false;
    const auto end = state.find(']', array + 1);
    const auto plugin = state.find("\"FragmentUltrawide\"", array + 1);
    return end != std::string::npos && plugin < end;
}
#endif

bool WideTestEnabled()
{
    static const bool enabled = [] {
        wchar_t value[2]{};
        const DWORD length = GetEnvironmentVariableW(L"CHAOSGATE_VULKAN_WIDE_TEST", value, 2);
#ifdef CG_ULTRAWIDE
        if (length == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
            return cg::ultrawide::PluginEnabledAtLaunch();
#endif
        return length == 1 && value[0] == L'1';
    }();
    return enabled;
}

bool EdgeHudEnabled()
{
    static const bool enabled = [] {
        wchar_t value[2]{};
        const DWORD length = GetEnvironmentVariableW(L"CHAOSGATE_VULKAN_EDGE_HUD_TEST", value, 2);
#ifdef CG_ULTRAWIDE
        if (length == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
            return cg::ultrawide::PluginEnabledAtLaunch();
#endif
        return length == 1 && value[0] == L'1';
    }();
    return WideTestEnabled() && enabled;
}

bool EdgeChatEnabled()
{
    static const bool requested = [] {
        wchar_t value[2]{};
        const DWORD length = GetEnvironmentVariableW(L"CHAOSGATE_EDGE_CHAT_TEST", value, 2);
        if (length != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND)
            return length == 1 && value[0] == L'1';
        return cg::ultrawide::PluginEnabledAtLaunch();
    }();
    return requested && EdgeHudEnabled();
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t count,
                                            const VkViewport* viewports)
{
    auto* d = FindDevice(Key(cmd));
    if (!d)
        return;
    if (EdgeHudEnabled() && first == 0 && count && viewports) {
        std::lock_guard lock(d->hudViewportLock);
        d->hudViewportShifts.erase(cmd);
        const auto& v = viewports[0];
        if (count == 1 && v.x == 0 && v.y == 3584 && v.width == 4096 &&
            v.height == -3584 && v.minDepth == 0 && v.maxDepth == 1) {
            try {
                d->hudViewportShifts.try_emplace(cmd, 0);
            } catch (...) {
                // Keep the game's viewport if command-buffer tracking is unavailable.
            }
        }
    }
    auto set = reinterpret_cast<PFN_vkCmdSetViewport>(d->gdpa(d->device, "vkCmdSetViewport"));
    set(cmd, first, count, viewports);
}

VKAPI_ATTR VkResult VKAPI_CALL CG_EndCommandBuffer(VkCommandBuffer cmd)
{
    auto* d = FindDevice(Key(cmd));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (EdgeHudEnabled()) {
        std::lock_guard lock(d->hudViewportLock);
        d->hudViewportShifts.erase(cmd);
    }
    if (auto hook = cg::texswap::DeviceHook("vkEndCommandBuffer", Key(cmd)))
        return reinterpret_cast<PFN_vkEndCommandBuffer>(hook)(cmd);
    return d->EndCommandBuffer(cmd);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetScissor(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkRect2D* rects)
{
    auto* d = FindDevice(Key(cmd));
    if (!d)
        return;
    auto set = reinterpret_cast<PFN_vkCmdSetScissor>(d->gdpa(d->device, "vkCmdSetScissor"));
    if (WideTestEnabled() && first == 0 && count == 1 && rects) {
        const auto& rect = *rects;
        const bool minimap = rect.offset.x == 3472 &&
            (rect.offset.y == 200 || rect.offset.y == 152) &&
            rect.extent.width == 584 && rect.extent.height == 904;
        // Chat remains in the original fitted area so its mouse targets retain
        // their original positions. Transform only the clips for its text.
        const auto chatClip = cg::ultrawide::ClassifyChatClip(rect.offset.x, rect.offset.y,
            int(rect.extent.width), int(rect.extent.height));
        const bool chat = chatClip.matched;
        const bool status = rect.offset.x == 0 && rect.offset.y == 1608 &&
            rect.extent.width == 1696 && rect.extent.height == 1976;
        const bool townMapIcons = rect.offset.x == 2248 && rect.offset.y == 0 &&
            rect.extent.width == 1848 && rect.extent.height == 2152;
        const bool prompts = rect.offset.x == 2248 && rect.offset.y == 1432 &&
            rect.extent.width == 1848 && rect.extent.height == 2152;
        int32_t shift = 0;
        if (EdgeHudEnabled()) {
            std::lock_guard lock(d->hudViewportLock);
            if (auto it = d->hudViewportShifts.find(cmd); it != d->hudViewportShifts.end()) {
                const bool edgeChat = chat && EdgeChatEnabled();
                shift = status || edgeChat ? -512 : (minimap || townMapIcons || prompts ? 512 : 0);
                if (edgeChat && chatClip.controls)
                    pendingChatControls.fetch_or(chatClip.controls);
                if (it->second != shift) {
                    const VkViewport viewport{float(shift), 3584, 4096, -3584, 0, 1};
                    auto setViewport = reinterpret_cast<PFN_vkCmdSetViewport>(d->gdpa(d->device, "vkCmdSetViewport"));
                    setViewport(cmd, 0, 1, &viewport);
                    it->second = shift;
                }
            }
        }
        if (minimap || chat || (shift && (status || townMapIcons || prompts))) {
            VkRect2D adjusted = rect;
            adjusted.offset.x = rect.offset.x * 3 / 4 + 512 + shift;
            adjusted.extent.width = (uint32_t(rect.offset.x) + rect.extent.width) * 3 / 4
                - uint32_t(rect.offset.x) * 3 / 4;
            set(cmd, first, count, &adjusted);
            return;
        }
    }
    set(cmd, first, count, rects);
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* ci,
                                                    const VkAllocationCallbacks* alloc, VkShaderModule* out)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    auto create = reinterpret_cast<PFN_vkCreateShaderModule>(d->gdpa(device, "vkCreateShaderModule"));
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;

    constexpr size_t sourceWords = 694;
    constexpr size_t presentWords = 3095;
    constexpr size_t feedbackWords = 2600;
    constexpr size_t currentFeedbackWords = 3051;
    if (!WideTestEnabled() || !ci || !ci->pCode ||
        (ci->codeSize != sourceWords * sizeof(uint32_t) && ci->codeSize != presentWords * sizeof(uint32_t) &&
         ci->codeSize != feedbackWords * sizeof(uint32_t) &&
         ci->codeSize != currentFeedbackWords * sizeof(uint32_t)))
        return create(device, ci, alloc, out);

    uint64_t hash = 0xcbf29ce484222325ULL;
    const auto* bytes = reinterpret_cast<const unsigned char*>(ci->pCode);
    for (size_t i = 0; i < ci->codeSize; ++i)
        hash = (hash ^ bytes[i]) * 0x100000001b3ULL;
    if (ci->codeSize == presentWords * sizeof(uint32_t) && hash == 0xca4658f7d2c85c11ULL) {
        // Remap the swapchain's horizontal position into the original fitted rectangle.
        constexpr uint32_t constants[] = {
            0x4002b, 3, 592, 0x3f400000, 0x4002b, 3, 593, 0x3f800000,
            0x4002b, 3, 594, 0x43a00000, 0x4002b, 3, 595, 0,
            0x5002c, 9, 596, 592, 593, 0x5002c, 9, 597, 594, 595,
        };
        constexpr uint32_t position[] = {0x50085, 9, 598, 587, 596, 0x50081, 9, 599, 598, 597};
        std::array<uint32_t, presentWords + std::size(constants) + std::size(position)> code;
        auto dest = std::copy_n(ci->pCode, 761, code.begin());
        dest = std::copy(std::begin(constants), std::end(constants), dest);
        dest = std::copy(ci->pCode + 761, ci->pCode + 3070, dest);
        dest = std::copy(std::begin(position), std::end(position), dest);
        std::copy(ci->pCode + 3070, ci->pCode + presentWords, dest);
        code[3] = 600;
        code[3074 + std::size(constants) + std::size(position)] = 599;
        VkShaderModuleCreateInfo patched = *ci;
        patched.pCode = code.data();
        patched.codeSize = code.size() * sizeof(uint32_t);
        if (create(device, &patched, alloc, out) == VK_SUCCESS) {
            cg::Log("ultrawide test: Vulkan presentation shader replacement accepted");
            return VK_SUCCESS;
        }
        return create(device, ci, alloc, out);
    }
    if (ci->codeSize == feedbackWords * sizeof(uint32_t) && hash == 0xa13156e4d8aa7202ULL) {
        // Match the scene-copy sample coordinates to the centered 0.75 viewport
        // transform. The inserted SPIR-V only remaps UVs on 4096x3584 inputs.
        constexpr size_t declarationsEnd = 603;
        constexpr size_t inputConstruct = 696;
        constexpr size_t inputConstructEnd = 708;
        constexpr uint32_t constants[] = {
            0x4002b, 0x3, 0x1c8, 0x3f400000, 0x4002b, 0x3, 0x1c9, 0x3e000000,
            0x4002b, 0x8, 0x1ca, 0x1000, 0x4002b, 0x8, 0x1cb, 0xe00,
        };
        constexpr uint32_t remappedInputs[] = {
            0x4003d, 0x4, 0x1cc, 0xd, 0x50067, 0x41, 0x1cd, 0x1cc,
            0x33, 0x50051, 0x8, 0x1ce, 0x1cd, 0x0, 0x50051, 0x8,
            0x1cf, 0x1cd, 0x1, 0x500aa, 0xc, 0x1d0, 0x1ce, 0x1ca,
            0x500aa, 0xc, 0x1d1, 0x1cf, 0x1cb, 0x500a7, 0xc, 0x1d2,
            0x1d0, 0x1d1, 0x50051, 0x3, 0x1d3, 0x18, 0x0, 0x50085,
            0x3, 0x1d4, 0x1d3, 0x1c8, 0x50081, 0x3, 0x1d5, 0x1d4,
            0x1c9, 0x60052, 0x7, 0x1d6, 0x1d5, 0x18, 0x0, 0x600a9,
            0x7, 0x1d7, 0x1d2, 0x1d6, 0x18, 0x50051, 0x3, 0x1d8,
            0x29, 0x0, 0x50085, 0x3, 0x1d9, 0x1d8, 0x1c8, 0x50081,
            0x3, 0x1da, 0x1d9, 0x1c9, 0x60052, 0x7, 0x1db, 0x1da,
            0x29, 0x0, 0x600a9, 0x7, 0x1dc, 0x1d2, 0x1db, 0x29,
            0xc0050, 0xa, 0x12, 0x15, 0x1d7, 0x1a, 0x1d, 0x1f,
            0x22, 0x24, 0x27, 0x1dc,
        };
        std::array<uint32_t, feedbackWords + std::size(constants) + std::size(remappedInputs)
            - (inputConstructEnd - inputConstruct)> code;
        auto dest = std::copy_n(ci->pCode, declarationsEnd, code.begin());
        dest = std::copy(std::begin(constants), std::end(constants), dest);
        dest = std::copy(ci->pCode + declarationsEnd, ci->pCode + inputConstruct, dest);
        dest = std::copy(std::begin(remappedInputs), std::end(remappedInputs), dest);
        std::copy(ci->pCode + inputConstructEnd, ci->pCode + feedbackWords, dest);
        code[3] = 477;
        VkShaderModuleCreateInfo patched = *ci;
        patched.pCode = code.data();
        patched.codeSize = code.size() * sizeof(uint32_t);
        if (create(device, &patched, alloc, out) == VK_SUCCESS) {
            cg::Log("ultrawide test: Vulkan scene-copy shader replacement accepted");
            return VK_SUCCESS;
        }
        return create(device, ci, alloc, out);
    }
    if (ci->codeSize == currentFeedbackWords * sizeof(uint32_t) && hash == 0xf1bf00fe4bc1d827ULL) {
        // Match the scene-copy sample coordinates to the centered 0.75 viewport
        // transform. The inserted SPIR-V only remaps UVs on 4096x3584 inputs.
        constexpr size_t declarationsEnd = 654;
        constexpr size_t inputConstruct = 752;
        constexpr size_t inputConstructEnd = 764;
        constexpr uint32_t constants[] = {
            0x4002b, 0x3, 0x21f, 0x3f400000, 0x4002b, 0x3, 0x220, 0x3e000000,
            0x4002b, 0x8, 0x221, 0x1000, 0x4002b, 0x8, 0x222, 0xe00,
        };
        constexpr uint32_t remappedInputs[] = {
            0x4003d, 0x4, 0x223, 0xd, 0x50067, 0x41, 0x224, 0x223,
            0x33, 0x50051, 0x8, 0x225, 0x224, 0x0, 0x50051, 0x8,
            0x226, 0x224, 0x1, 0x500aa, 0xc, 0x227, 0x225, 0x221,
            0x500aa, 0xc, 0x228, 0x226, 0x222, 0x500a7, 0xc, 0x229,
            0x227, 0x228, 0x50051, 0x3, 0x22a, 0x18, 0x0, 0x50085,
            0x3, 0x22b, 0x22a, 0x21f, 0x50081, 0x3, 0x22c, 0x22b,
            0x220, 0x60052, 0x7, 0x22d, 0x22c, 0x18, 0x0, 0x600a9,
            0x7, 0x22e, 0x229, 0x22d, 0x18, 0x50051, 0x3, 0x22f,
            0x29, 0x0, 0x50085, 0x3, 0x230, 0x22f, 0x21f, 0x50081,
            0x3, 0x231, 0x230, 0x220, 0x60052, 0x7, 0x232, 0x231,
            0x29, 0x0, 0x600a9, 0x7, 0x233, 0x229, 0x232, 0x29,
            0xc0050, 0xa, 0x12, 0x15, 0x22e, 0x1a, 0x1d, 0x1f,
            0x22, 0x24, 0x27, 0x233,
        };
        std::array<uint32_t, currentFeedbackWords + std::size(constants) + std::size(remappedInputs)
            - (inputConstructEnd - inputConstruct)> code;
        auto dest = std::copy_n(ci->pCode, declarationsEnd, code.begin());
        dest = std::copy(std::begin(constants), std::end(constants), dest);
        dest = std::copy(ci->pCode + declarationsEnd, ci->pCode + inputConstruct, dest);
        dest = std::copy(std::begin(remappedInputs), std::end(remappedInputs), dest);
        std::copy(ci->pCode + inputConstructEnd, ci->pCode + currentFeedbackWords, dest);
        code[3] = 564;
        VkShaderModuleCreateInfo patched = *ci;
        patched.pCode = code.data();
        patched.codeSize = code.size() * sizeof(uint32_t);
        if (create(device, &patched, alloc, out) == VK_SUCCESS) {
            cg::Log("ultrawide test: Vulkan scene-copy shader replacement accepted");
            return VK_SUCCESS;
        }
        return create(device, ci, alloc, out);
    }
    if (hash != 0xb25268a4d3fc774aULL)
        return create(device, ci, alloc, out);

    constexpr size_t functionStart = 437;
    constexpr size_t positionStore = 625;
    // SPIR-V constants: 0.75, 1, and vec4(0.75, 1, 1, 1).
    constexpr uint32_t constants[] = {
        0x4002b, 3, 97, 0x3f400000,
        0x4002b, 3, 98, 0x3f800000,
        0x7002c, 4, 99, 97, 98, 98, 98,
    };
    // Multiply the original Position value by the vector, then store it.
    constexpr uint32_t position[] = {0x50085, 4, 100, 88, 99, 0x3003e, 33, 100};
    std::array<uint32_t, sourceWords + std::size(constants) + std::size(position) - 3> code;
    auto dest = std::copy_n(ci->pCode, functionStart, code.begin());
    dest = std::copy(std::begin(constants), std::end(constants), dest);
    dest = std::copy(ci->pCode + functionStart, ci->pCode + positionStore, dest);
    dest = std::copy(std::begin(position), std::end(position), dest);
    std::copy(ci->pCode + positionStore + 3, ci->pCode + sourceWords, dest);
    code[3] = 101; // SPIR-V bound includes the four new result IDs.

    if (EdgeChatEnabled()) {
#include "ultrawide_chat_spirv.inc"
        std::array<uint32_t, sourceWords + std::size(constants) + std::size(chatBackdropDeclarations)
            + 5 + std::size(chatBackdropPosition) - 3> chatCode;
        auto tail = std::copy_n(ci->pCode, functionStart, chatCode.begin());
        tail = std::copy(std::begin(constants), std::end(constants), tail);
        tail = std::copy(std::begin(chatBackdropDeclarations), std::end(chatBackdropDeclarations), tail);
        tail = std::copy(ci->pCode + functionStart, ci->pCode + positionStore, tail);
        tail = std::copy_n(position, 5, tail);
        tail = std::copy(std::begin(chatBackdropPosition), std::end(chatBackdropPosition), tail);
        std::copy(ci->pCode + positionStore + 3, ci->pCode + sourceWords, tail);
        chatCode[3] = chatBackdropBound;
        VkShaderModuleCreateInfo chatModule = *ci;
        chatModule.pCode = chatCode.data();
        chatModule.codeSize = chatCode.size() * sizeof(uint32_t);
        const VkResult result = create(device, &chatModule, alloc, out);
        if (result == VK_SUCCESS) {
            cg::Log("ultrawide test: Vulkan edge chat shader accepted");
            return result;
        }
        cg::Log("ultrawide test: Vulkan edge chat shader refused (%d)", int(result));
    }

    VkShaderModuleCreateInfo patched = *ci;
    patched.pCode = code.data();
    patched.codeSize = code.size() * sizeof(uint32_t);
    const VkResult result = create(device, &patched, alloc, out);
    if (result == VK_SUCCESS) {
        cg::Log("ultrawide test: Vulkan vertex shader replacement accepted");
        return result;
    }
    cg::Log("ultrawide test: Vulkan vertex shader replacement refused (%d); using original", int(result));
    return create(device, ci, alloc, out);
}
#endif

PFN_vkVoidFunction DeviceHook(const char* name)
{
    CG_HOOK(DestroyDevice)
    CG_HOOK(GetDeviceQueue)
    CG_HOOK(GetDeviceQueue2)
    CG_HOOK(CreateSwapchainKHR)
    CG_HOOK(DestroySwapchainKHR)
    CG_HOOK(QueuePresentKHR)
#ifdef CG_ULTRAWIDE
    CG_HOOK(CreateShaderModule)
    CG_HOOK(CmdSetViewport)
    CG_HOOK(EndCommandBuffer)
    CG_HOOK(CmdSetScissor)
#endif
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL CG_GetDeviceProcAddr(VkDevice device, const char* name)
{
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)&CG_GetDeviceProcAddr;
    if (PFN_vkVoidFunction f = DeviceHook(name))
        return f;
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

#ifdef CG_ULTRAWIDE
namespace cg::ultrawide {
#ifdef CG_ULTRAWIDE
bool PluginEnabledAtLaunch()
{
    static const bool enabled = UltrawidePluginEnabled();
    return enabled;
}
#endif

void SetDx12ChatControls(uint32_t controls)
{
    visibleDx12ChatControls.store(controls);
}

bool RouteChatMouse(HWND window, UINT message, LPARAM& position)
{
    const bool dx12 = renderer::Active() == renderer::Dx12;
    if ((!dx12 && !EdgeChatEnabled()) || (message != WM_MOUSEMOVE && message != WM_LBUTTONDOWN &&
        message != WM_LBUTTONUP && message != WM_LBUTTONDBLCLK))
        return false;

    RECT client{};
    if (!GetClientRect(window, &client) || client.right != 2560 || client.bottom != 1080)
        return false;
    const uint32_t controls = dx12 ? visibleDx12ChatControls.load() : visibleChatControls.load();
    const int screenX = static_cast<short>(LOWORD(position));
    const int screenY = static_cast<short>(HIWORD(position));
    const int x = screenX * 4096 / 1920;
    const int y = screenY * 3584 / 1080;
    if (screenX < 0 || screenY < 0)
        return false;

    constexpr int tabs[] = {8, 192, 360, 552, 720, 912};
    bool hit = false;
    for (uint32_t i = 0; i < 5; ++i) {
        if (x >= tabs[i] && x < tabs[i+1]) {
            hit = (y >= 2197 && y < 2283 && (controls & (1u << i))) ||
                  (y >= 2283 && y < 2368 && (controls & (1u << (i+5))));
            break;
        }
    }
    if (x >= 8 && x < 150) {
        hit |= y >= 2821 && y < 2907 && (controls & (1u << 10));
        constexpr int rows[] = {2564, 2650, 2736, 2821};
        for (uint32_t i = 0; i < 3; ++i)
            hit |= y >= rows[i] && y < rows[i+1] && (controls & (1u << (i+11)));
    }
    if (hit)
        position = MAKELPARAM(screenX + 320, screenY);
    return hit;
}
}
#endif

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
