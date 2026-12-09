#include "textures.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_impl_vulkan.h"
#include "log.h"
#include "perf.h"

namespace cg::textures {
namespace {

constexpr size_t kMaxBytes = size_t(64) << 20;
constexpr size_t kBatchBytes = size_t(16) << 20;
// Images alive on the GPU, retired ones included; the backend's pool holds kMaxTextures + 64 sets.
constexpr uint32_t kImageBudget = kMaxTextures + 48;
constexpr int kSlots = 3;
constexpr int kMaxRefusalLogs = 8;

#define CG_TEX_FUNCS(X) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) \
    X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(FlushMappedMemoryRanges) X(CreateCommandPool) \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdPipelineBarrier) X(CmdCopyBufferToImage) X(QueueSubmit) X(CreateFence) X(DestroyFence) X(GetFenceStatus) \
    X(ResetFences) X(GetPhysicalDeviceMemoryProperties)

struct Vk {
#define CG_TEX_DECLARE(n) PFN_vk##n n = nullptr;
    CG_TEX_FUNCS(CG_TEX_DECLARE)
#undef CG_TEX_DECLARE
};

struct Gpu {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
};

struct Tex {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> pixels;
    bool dirty = true;
    // A copy into the image has been submitted, so it is in SHADER_READ_ONLY_OPTIMAL and drawable.
    bool submitted = false;
    Gpu gpu;
};

struct Slot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    std::vector<Gpu> retired;
    bool busy = false;
};

// Guards the table; Create/Update/Destroy may come from any thread.
std::mutex g_lock;
std::unordered_map<uint32_t, std::unique_ptr<Tex>> g_tex;
std::vector<Gpu> g_retire;
uint32_t g_next = 1;
size_t g_bytes = 0;
std::atomic<int> g_refusals{0};

// Render thread only, under the overlay's render lock.
Vk g_vk;
bool g_vkLoaded = false;
bool g_ready = false;
bool g_failed = false;
VkDevice g_device = VK_NULL_HANDLE;
VkQueue g_queue = VK_NULL_HANDLE;
VkFormat g_format = VK_FORMAT_UNDEFINED;
VkPhysicalDeviceMemoryProperties g_mem{};
VkCommandPool g_pool = VK_NULL_HANDLE;
Slot g_slots[kSlots];
uint32_t g_images = 0;

uint32_t Refuse(const char* why, uint32_t w, uint32_t h)
{
    if (g_refusals.fetch_add(1) < kMaxRefusalLogs)
        Log("textures: refused %ux%u (%s)", w, h, why);
    return 0;
}

bool Fail(const char* why, VkResult r = VK_SUCCESS)
{
    if (!g_failed)
        Log("textures: %s (VkResult %d); plugin images stay off until the device is recreated", why, (int)r);
    g_failed = true;
    return false;
}

bool CopyRows(std::vector<uint8_t>& dst, uint32_t w, uint32_t h, const void* rgba, uint32_t stride)
{
    const size_t row = size_t(w) * 4;
    const size_t pitch = stride ? stride : row;
    if (pitch < row)
        return false;
    dst.resize(row * h);
    const auto* src = static_cast<const uint8_t*>(rgba);
    if (pitch == row) {
        memcpy(dst.data(), src, dst.size());
        return true;
    }
    for (uint32_t y = 0; y < h; ++y)
        memcpy(dst.data() + row * y, src + pitch * y, row);
    return true;
}

uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < g_mem.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (g_mem.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

void FreeGpu(Gpu& g)
{
    if (g.set)
        ImGui_ImplVulkan_RemoveTexture(g.set);
    if (g.view)
        g_vk.DestroyImageView(g_device, g.view, nullptr);
    if (g.image) {
        g_vk.DestroyImage(g_device, g.image, nullptr);
        --g_images;
    }
    if (g.memory)
        g_vk.FreeMemory(g_device, g.memory, nullptr);
    g = Gpu{};
}

void FreeStaging(Slot& s)
{
    if (s.staging)
        g_vk.DestroyBuffer(g_device, s.staging, nullptr);
    if (s.stagingMemory)
        g_vk.FreeMemory(g_device, s.stagingMemory, nullptr);
    s.staging = VK_NULL_HANDLE;
    s.stagingMemory = VK_NULL_HANDLE;
}

void Reclaim(Slot& s)
{
    FreeStaging(s);
    for (Gpu& g : s.retired)
        FreeGpu(g);
    s.retired.clear();
    g_vk.ResetFences(g_device, 1, &s.fence);
    s.busy = false;
}

// Device functions shared by plugin images and the ImGui texture pass.
const char* LoadDevice(const overlay::FrameTarget& t)
{
    if (g_vkLoaded)
        return nullptr;
    g_vk = Vk{};
#define CG_TEX_LOAD(n) \
    if (!(g_vk.n = (PFN_vk##n)overlay::BackendLoader("vk" #n, t.deviceKey))) \
        return "vk" #n " is unavailable";
    CG_TEX_FUNCS(CG_TEX_LOAD)
#undef CG_TEX_LOAD
    g_device = t.device;
    g_queue = t.queue;
    g_vk.GetPhysicalDeviceMemoryProperties(t.physical, &g_mem);
    g_vkLoaded = true;
    return nullptr;
}

bool Init(const overlay::FrameTarget& t)
{
    if (const char* why = LoadDevice(t))
        return Fail(why);
    // Sampling an _SRGB image yields linear values, which is what an sRGB render target expects.
    g_format = overlay::StyleLinear() ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = t.family;
    if (VkResult r = g_vk.CreateCommandPool(g_device, &pci, nullptr, &g_pool); r != VK_SUCCESS)
        return Fail("command pool", r);
    VkCommandBuffer cmds[kSlots]{};
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g_pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = kSlots;
    if (VkResult r = g_vk.AllocateCommandBuffers(g_device, &cai, cmds); r != VK_SUCCESS)
        return Fail("command buffers", r);
    for (int i = 0; i < kSlots; ++i) {
        g_slots[i].cmd = cmds[i];
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (VkResult r = g_vk.CreateFence(g_device, &fci, nullptr, &g_slots[i].fence); r != VK_SUCCESS)
            return Fail("fence", r);
    }
    g_ready = true;
    Log("textures: ready (%s images)", g_format == VK_FORMAT_R8G8B8A8_SRGB ? "sRGB" : "UNORM");
    return true;
}

bool CreateGpu(Tex& x)
{
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = g_format;
    ii.extent = {x.w, x.h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VkResult r = g_vk.CreateImage(g_device, &ii, nullptr, &x.gpu.image); r != VK_SUCCESS) {
        x.gpu.image = VK_NULL_HANDLE;
        return Fail("image", r);
    }
    ++g_images;
    VkMemoryRequirements req{};
    g_vk.GetImageMemoryRequirements(g_device, x.gpu.image, &req);
    uint32_t type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX)
        type = MemoryType(req.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (VkResult r = g_vk.AllocateMemory(g_device, &mai, nullptr, &x.gpu.memory); r != VK_SUCCESS) {
        x.gpu.memory = VK_NULL_HANDLE;
        return Fail("image memory", r);
    }
    if (VkResult r = g_vk.BindImageMemory(g_device, x.gpu.image, x.gpu.memory, 0); r != VK_SUCCESS)
        return Fail("bind image memory", r);
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = x.gpu.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = g_format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (VkResult r = g_vk.CreateImageView(g_device, &vci, nullptr, &x.gpu.view); r != VK_SUCCESS) {
        x.gpu.view = VK_NULL_HANDLE;
        return Fail("image view", r);
    }
    // The backend binds its linear clamp-to-edge sampler for every draw.
    x.gpu.set = ImGui_ImplVulkan_AddTexture(x.gpu.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!x.gpu.set)
        return Fail("descriptor set");
    return true;
}

bool FillStaging(Slot& s, const std::vector<Tex*>& batch, size_t total)
{
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = total;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (VkResult r = g_vk.CreateBuffer(g_device, &bci, nullptr, &s.staging); r != VK_SUCCESS) {
        s.staging = VK_NULL_HANDLE;
        return Fail("staging buffer", r);
    }
    VkMemoryRequirements req{};
    g_vk.GetBufferMemoryRequirements(g_device, s.staging, &req);
    uint32_t type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX)
        type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (type == UINT32_MAX)
        return Fail("no host-visible memory");
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (VkResult r = g_vk.AllocateMemory(g_device, &mai, nullptr, &s.stagingMemory); r != VK_SUCCESS) {
        s.stagingMemory = VK_NULL_HANDLE;
        return Fail("staging memory", r);
    }
    if (VkResult r = g_vk.BindBufferMemory(g_device, s.staging, s.stagingMemory, 0); r != VK_SUCCESS)
        return Fail("bind staging memory", r);
    uint8_t* map = nullptr;
    if (VkResult r = g_vk.MapMemory(g_device, s.stagingMemory, 0, VK_WHOLE_SIZE, 0, (void**)&map); r != VK_SUCCESS)
        return Fail("map staging memory", r);
    size_t offset = 0;
    for (const Tex* x : batch) {
        memcpy(map + offset, x->pixels.data(), x->pixels.size());
        offset += x->pixels.size();
    }
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = s.stagingMemory;
    range.size = VK_WHOLE_SIZE;
    g_vk.FlushMappedMemoryRanges(g_device, 1, &range);
    g_vk.UnmapMemory(g_device, s.stagingMemory);
    return true;
}

void RecordCopies(VkCommandBuffer cmd, VkBuffer staging, const std::vector<Tex*>& batch)
{
    VkDeviceSize offset = 0;
    for (const Tex* x : batch) {
        VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toCopy.srcAccessMask = 0;
        toCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toCopy.oldLayout = x->submitted ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy.image = x->gpu.image;
        toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        // Waits for earlier overlay frames still sampling the old pixels.
        const VkPipelineStageFlags src = x->submitted ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        g_vk.CmdPipelineBarrier(cmd, src, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toCopy);

        VkBufferImageCopy region{};
        region.bufferOffset = offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {x->w, x->h, 1};
        g_vk.CmdCopyBufferToImage(cmd, staging, x->gpu.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        VkImageMemoryBarrier toRead = toCopy;
        toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        g_vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                nullptr, 1, &toRead);
        offset += x->pixels.size();
    }
}

// ---------------------------------------------------------------- ImGui textures
// The backend's own upload ends in vkQueueWaitIdle on the game's queue; this pass leaves it nothing to do.

// Same members and order as ImGui_ImplVulkan_Texture in imgui_impl_vulkan.cpp, allocated with IM_NEW, so the backend can
// free one at shutdown or upload into one if this pass falls back.
struct UiTex {
    VkDeviceMemory memory;
    VkImage image;
    VkImageView view;
    VkDescriptorSet set;
};
static_assert(sizeof(UiTex) == 4 * sizeof(uint64_t), "UiTex must match ImGui_ImplVulkan_Texture");
static_assert(IMGUI_VERSION_NUM == 19310, "check UiTex member order against ImGui_ImplVulkan_Texture");

struct UiSlot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    VkDeviceSize capacity = 0;
    bool coherent = true;
    std::vector<UiTex> retired;
    bool busy = false;
};

constexpr int kUiSlots = 4;
constexpr VkDeviceSize kUiMinStaging = VkDeviceSize(1) << 20;
// Larger staging buffers (a whole atlas on create) are freed once their upload is done.
constexpr VkDeviceSize kUiKeepStaging = VkDeviceSize(8) << 20;

VkCommandPool g_uiPool = VK_NULL_HANDLE;
UiSlot g_uiSlots[kUiSlots];
std::vector<UiTex> g_uiRetire;
std::vector<ImTextureData*> g_uiBatch;
bool g_uiReady = false;
bool g_uiFailed = false;
bool g_uiBusyLogged = false;

void UiFail(const char* why, VkResult r = VK_SUCCESS)
{
    if (!g_uiFailed)
        Log("textures: ImGui texture pass off (%s, VkResult %d); the backend uploads them and waits for the queue", why, (int)r);
    g_uiFailed = true;
}

void FreeUiTex(const UiTex& x)
{
    if (x.set)
        ImGui_ImplVulkan_RemoveTexture(x.set);
    if (x.view)
        g_vk.DestroyImageView(g_device, x.view, nullptr);
    if (x.image)
        g_vk.DestroyImage(g_device, x.image, nullptr);
    if (x.memory)
        g_vk.FreeMemory(g_device, x.memory, nullptr);
}

void FreeUiStaging(UiSlot& s)
{
    if (s.map)
        g_vk.UnmapMemory(g_device, s.stagingMemory);
    if (s.staging)
        g_vk.DestroyBuffer(g_device, s.staging, nullptr);
    if (s.stagingMemory)
        g_vk.FreeMemory(g_device, s.stagingMemory, nullptr);
    s.map = nullptr;
    s.staging = VK_NULL_HANDLE;
    s.stagingMemory = VK_NULL_HANDLE;
    s.capacity = 0;
}

void ReclaimUi(UiSlot& s)
{
    for (const UiTex& x : s.retired)
        FreeUiTex(x);
    perf::texFreedTotal.fetch_add(s.retired.size(), std::memory_order_relaxed);
    s.retired.clear();
    if (s.capacity > kUiKeepStaging)
        FreeUiStaging(s);
    g_vk.ResetFences(g_device, 1, &s.fence);
    s.busy = false;
}

bool UiInit(const overlay::FrameTarget& t)
{
    if (const char* why = LoadDevice(t)) {
        UiFail(why);
        return false;
    }
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = t.family;
    if (VkResult r = g_vk.CreateCommandPool(g_device, &pci, nullptr, &g_uiPool); r != VK_SUCCESS) {
        g_uiPool = VK_NULL_HANDLE;
        UiFail("command pool", r);
        return false;
    }
    VkCommandBuffer cmds[kUiSlots]{};
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g_uiPool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = kUiSlots;
    if (VkResult r = g_vk.AllocateCommandBuffers(g_device, &cai, cmds); r != VK_SUCCESS) {
        UiFail("command buffers", r);
        return false;
    }
    for (int i = 0; i < kUiSlots; ++i) {
        g_uiSlots[i].cmd = cmds[i];
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (VkResult r = g_vk.CreateFence(g_device, &fci, nullptr, &g_uiSlots[i].fence); r != VK_SUCCESS) {
            g_uiSlots[i].fence = VK_NULL_HANDLE;
            UiFail("fence", r);
            return false;
        }
    }
    g_uiReady = true;
    Log("textures: ImGui textures upload without queue waits");
    return true;
}

bool GrowUiStaging(UiSlot& s, VkDeviceSize need)
{
    FreeUiStaging(s);
    VkDeviceSize size = kUiMinStaging;
    while (size < need)
        size *= 2;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (VkResult r = g_vk.CreateBuffer(g_device, &bci, nullptr, &s.staging); r != VK_SUCCESS) {
        s.staging = VK_NULL_HANDLE;
        Log("textures: ImGui staging buffer of %llu bytes refused (VkResult %d)", (unsigned long long)size, (int)r);
        return false;
    }
    VkMemoryRequirements req{};
    g_vk.GetBufferMemoryRequirements(g_device, s.staging, &req);
    uint32_t type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    s.coherent = type != UINT32_MAX;
    if (type == UINT32_MAX)
        type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (type != UINT32_MAX) {
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type;
        r = g_vk.AllocateMemory(g_device, &mai, nullptr, &s.stagingMemory);
        if (r != VK_SUCCESS)
            s.stagingMemory = VK_NULL_HANDLE;
    }
    if (r == VK_SUCCESS)
        r = g_vk.BindBufferMemory(g_device, s.staging, s.stagingMemory, 0);
    if (r == VK_SUCCESS)
        r = g_vk.MapMemory(g_device, s.stagingMemory, 0, VK_WHOLE_SIZE, 0, (void**)&s.map);
    if (r != VK_SUCCESS) {
        s.map = nullptr;
        FreeUiStaging(s);
        Log("textures: ImGui staging memory of %llu bytes refused (VkResult %d)", (unsigned long long)size, (int)r);
        return false;
    }
    s.capacity = size;
    return true;
}

// RGBA8 UNORM like the backend's.
UiTex* CreateUiTex(ImTextureData* tex)
{
    UiTex x{};
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {(uint32_t)tex->Width, (uint32_t)tex->Height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = g_vk.CreateImage(g_device, &ii, nullptr, &x.image);
    if (r != VK_SUCCESS)
        x.image = VK_NULL_HANDLE;
    if (r == VK_SUCCESS) {
        VkMemoryRequirements req{};
        g_vk.GetImageMemoryRequirements(g_device, x.image, &req);
        uint32_t type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX)
            type = MemoryType(req.memoryTypeBits, 0);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type;
        r = g_vk.AllocateMemory(g_device, &mai, nullptr, &x.memory);
        if (r != VK_SUCCESS)
            x.memory = VK_NULL_HANDLE;
    }
    if (r == VK_SUCCESS)
        r = g_vk.BindImageMemory(g_device, x.image, x.memory, 0);
    if (r == VK_SUCCESS) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = x.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        r = g_vk.CreateImageView(g_device, &vci, nullptr, &x.view);
        if (r != VK_SUCCESS)
            x.view = VK_NULL_HANDLE;
    }
    if (r == VK_SUCCESS) {
        x.set = ImGui_ImplVulkan_AddTexture(x.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!x.set)
            r = VK_ERROR_OUT_OF_POOL_MEMORY;
    }
    if (r != VK_SUCCESS) {
        FreeUiTex(x);
        Log("textures: ImGui texture %dx%d not created here (VkResult %d); the backend tries", tex->Width, tex->Height, (int)r);
        return nullptr;
    }
    UiTex* out = IM_NEW(UiTex)();
    *out = x;
    return out;
}

// Never sampled once ImGui asks for its destroy; the next fence of this pass covers every earlier frame that drew it.
void RetireUiTex(ImTextureData* tex)
{
    if (auto* x = static_cast<UiTex*>(tex->BackendUserData)) {
        g_uiRetire.push_back(*x);
        IM_DELETE(x);
    }
    tex->SetTexID(ImTextureID_Invalid);
    tex->BackendUserData = nullptr;
    tex->SetStatus(ImTextureStatus_Destroyed);
}

struct UiRect {
    int x, y, w, h;
};

UiRect UploadRect(const ImTextureData* tex)
{
    const UiRect full{0, 0, tex->Width, tex->Height};
    if (tex->Status == ImTextureStatus_WantCreate)
        return full;
    const ImTextureRect& u = tex->UpdateRect;
    if (u.w == 0 || u.h == 0 || u.x + u.w > tex->Width || u.y + u.h > tex->Height)
        return full;
    return {u.x, u.y, u.w, u.h};
}

VkDeviceSize UploadBytes(const UiRect& r) { return (VkDeviceSize(r.w) * r.h * 4 + 15) & ~VkDeviceSize(15); }

void RecordUiUpload(VkCommandBuffer cmd, UiSlot& s, VkDeviceSize offset, ImTextureData* tex, const UiRect& r, bool create)
{
    const auto* x = static_cast<const UiTex*>(tex->BackendUserData);
    const size_t pitch = size_t(r.w) * 4;
    for (int row = 0; row < r.h; ++row)
        memcpy(s.map + offset + pitch * row, tex->GetPixelsAt(r.x, r.y + row), pitch);

    VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toCopy.srcAccessMask = 0;
    toCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toCopy.oldLayout = create ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toCopy.image = x->image;
    toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // Earlier frames on this queue may still sample the texture.
    const VkPipelineStageFlags src = create ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    g_vk.CmdPipelineBarrier(cmd, src, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toCopy);

    VkBufferImageCopy region{};
    region.bufferOffset = offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {r.x, r.y, 0};
    region.imageExtent = {(uint32_t)r.w, (uint32_t)r.h, 1};
    g_vk.CmdCopyBufferToImage(cmd, s.staging, x->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier toRead = toCopy;
    toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    g_vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                            &toRead);
}

} // namespace

uint32_t Create(uint32_t w, uint32_t h, const void* rgba, uint32_t stride)
{
    if (!rgba || w == 0 || h == 0 || w > kMaxSize || h > kMaxSize)
        return Refuse("size", w, h);
    auto x = std::make_unique<Tex>();
    x->w = w;
    x->h = h;
    if (!CopyRows(x->pixels, w, h, rgba, stride))
        return Refuse("stride", w, h);
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_tex.size() >= kMaxTextures)
        return Refuse("texture limit", w, h);
    if (g_bytes + x->pixels.size() > kMaxBytes)
        return Refuse("memory limit", w, h);
    while (g_next == 0 || g_tex.count(g_next))
        ++g_next;
    const uint32_t handle = g_next++;
    g_bytes += x->pixels.size();
    g_tex.emplace(handle, std::move(x));
    return handle;
}

uint8_t Update(uint32_t handle, const void* rgba, uint32_t stride)
{
    if (!rgba)
        return 0;
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_tex.find(handle);
    if (it == g_tex.end())
        return 0;
    Tex& x = *it->second;
    if (!CopyRows(x.pixels, x.w, x.h, rgba, stride))
        return 0;
    x.dirty = true;
    return 1;
}

void Destroy(uint32_t handle)
{
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_tex.find(handle);
    if (it == g_tex.end())
        return;
    Tex& x = *it->second;
    if (x.gpu.image || x.gpu.set)
        g_retire.push_back(x.gpu);
    g_bytes -= x.pixels.size();
    g_tex.erase(it);
}

uint64_t TexId(uint32_t handle)
{
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_tex.find(handle);
    if (it == g_tex.end() || !it->second->submitted)
        return 0;
    return (uint64_t)(uintptr_t)it->second->gpu.set;
}

void Process(const overlay::FrameTarget& t)
{
    if (g_failed)
        return;
    if (g_ready) {
        for (Slot& s : g_slots)
            if (s.busy && g_vk.GetFenceStatus(g_device, s.fence) == VK_SUCCESS)
                Reclaim(s);
    }

    std::lock_guard<std::mutex> lk(g_lock);
    bool work = !g_retire.empty();
    for (auto it = g_tex.begin(); !work && it != g_tex.end(); ++it)
        work = it->second->dirty;
    if (!work)
        return;
    if (!g_ready && !Init(t))
        return;
    Slot* slot = nullptr;
    for (Slot& s : g_slots)
        if (!s.busy) {
            slot = &s;
            break;
        }
    if (!slot)
        return;

    std::vector<Tex*> batch;
    size_t total = 0;
    for (auto& [handle, x] : g_tex) {
        if (!x->dirty)
            continue;
        if (!batch.empty() && total + x->pixels.size() > kBatchBytes)
            break;
        if (!x->gpu.image) {
            if (g_images >= kImageBudget)
                continue;
            if (!CreateGpu(*x))
                return;
        }
        batch.push_back(x.get());
        total += x->pixels.size();
    }
    if (batch.empty() && g_retire.empty())
        return;
    if (total && !FillStaging(*slot, batch, total)) {
        FreeStaging(*slot);
        return;
    }

    g_vk.ResetCommandBuffer(slot->cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g_vk.BeginCommandBuffer(slot->cmd, &bi);
    RecordCopies(slot->cmd, slot->staging, batch);
    g_vk.EndCommandBuffer(slot->cmd);

    // Overlay frames that drew a retired texture were submitted earlier on this queue, so this fence covers them.
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot->cmd;
    if (VkResult r = g_vk.QueueSubmit(g_queue, 1, &si, slot->fence); r != VK_SUCCESS) {
        FreeStaging(*slot);
        Fail("upload submit", r);
        return;
    }
    slot->busy = true;
    slot->retired = std::move(g_retire);
    g_retire.clear();
    for (Tex* x : batch) {
        x->dirty = false;
        x->submitted = true;
    }
}

void ProcessImGui(const overlay::FrameTarget& t, uint32_t framesInFlight)
{
#ifdef CG_TEST
    // Control for the harness: the backend uploads, so its queue waits must be counted.
    static const bool backendOnly = GetEnvironmentVariableW(L"CHAOSGATE_TEST_BACKEND_UPLOADS", nullptr, 0) > 0;
    if (backendOnly) {
        g_uiFailed = true;
        return;
    }
#endif
    if (g_uiReady)
        for (UiSlot& s : g_uiSlots)
            if (s.busy && g_vk.GetFenceStatus(g_device, s.fence) == VK_SUCCESS)
                ReclaimUi(s);
    ImVector<ImTextureData*>& list = ImGui::GetPlatformIO().Textures;
    bool work = false;
    for (ImTextureData* tex : list)
        work = work || (tex->Status != ImTextureStatus_OK && tex->Status != ImTextureStatus_Destroyed);
    if (!work || g_uiFailed || (!g_uiReady && !UiInit(t)))
        return;
    const int64_t t0 = perf::Now();

    UiSlot* slot = nullptr;
    for (UiSlot& s : g_uiSlots)
        if (!s.busy) {
            slot = &s;
            break;
        }
    g_uiBatch.clear();
    VkDeviceSize total = 0;
    for (ImTextureData* tex : list) {
        if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames >= (int)framesInFlight && slot) {
            RetireUiTex(tex);
            continue;
        }
        const bool create = tex->Status == ImTextureStatus_WantCreate;
        if (!create && tex->Status != ImTextureStatus_WantUpdates)
            continue;
        if (tex->Format != ImTextureFormat_RGBA32 || tex->Width <= 0 || tex->Height <= 0 || (create == (tex->BackendUserData != nullptr)))
            continue;
        g_uiBatch.push_back(tex);
        total += UploadBytes(UploadRect(tex));
    }
    if (g_uiBatch.empty() && g_uiRetire.empty())
        return;
    // The backend then uploads these in RenderDrawData, with its wait.
    auto fallBack = [&](const char* why) {
        perf::texFallback.fetch_add(g_uiBatch.size(), std::memory_order_relaxed);
        perf::texFallbackTotal.fetch_add(g_uiBatch.size(), std::memory_order_relaxed);
        if (!g_uiBusyLogged && !g_uiBatch.empty()) {
            g_uiBusyLogged = true;
            Log("textures: ImGui upload left to the backend once (%s); it waits for the queue", why);
        }
    };
    if (!slot)
        return fallBack("all upload slots busy");
    if (total > slot->capacity && !GrowUiStaging(*slot, total))
        return fallBack("no staging memory");

    uint32_t created = 0;
    for (size_t i = 0; i < g_uiBatch.size();) {
        ImTextureData* tex = g_uiBatch[i];
        if (tex->Status == ImTextureStatus_WantCreate) {
            UiTex* x = CreateUiTex(tex);
            if (!x) {
                g_uiBatch.erase(g_uiBatch.begin() + (ptrdiff_t)i);
                continue;
            }
            tex->BackendUserData = x;
            tex->SetTexID((ImTextureID)x->set);
            created++;
        }
        ++i;
    }

    VkCommandBuffer cmd = slot->cmd;
    VkResult r = VK_SUCCESS;
    if (!g_uiBatch.empty()) {
        g_vk.ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        r = g_vk.BeginCommandBuffer(cmd, &bi);
        if (r == VK_SUCCESS) {
            VkDeviceSize offset = 0;
            for (ImTextureData* tex : g_uiBatch) {
                const UiRect rect = UploadRect(tex);
                RecordUiUpload(cmd, *slot, offset, tex, rect, tex->Status == ImTextureStatus_WantCreate);
                offset += UploadBytes(rect);
            }
            r = g_vk.EndCommandBuffer(cmd);
        }
        if (r == VK_SUCCESS && !slot->coherent) {
            VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            range.memory = slot->stagingMemory;
            range.size = VK_WHOLE_SIZE;
            r = g_vk.FlushMappedMemoryRanges(g_device, 1, &range);
        }
    }
    // Same queue as every viewport's submit, so the copies land before any draw that samples them.
    if (r == VK_SUCCESS) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = g_uiBatch.empty() ? 0 : 1;
        si.pCommandBuffers = &cmd;
        r = g_vk.QueueSubmit(t.queue, 1, &si, slot->fence);
    }
    if (r != VK_SUCCESS) {
        // Nothing reached the GPU: images made above are freed now and their textures stay WantCreate.
        for (ImTextureData* tex : g_uiBatch) {
            if (tex->Status != ImTextureStatus_WantCreate)
                continue;
            if (auto* x = static_cast<UiTex*>(tex->BackendUserData)) {
                FreeUiTex(*x);
                IM_DELETE(x);
            }
            tex->BackendUserData = nullptr;
            tex->SetTexID(ImTextureID_Invalid);
        }
        UiFail("upload submit", r);
        return;
    }
    slot->busy = true;
    slot->retired.swap(g_uiRetire);
    g_uiRetire.clear();
    for (ImTextureData* tex : g_uiBatch)
        tex->SetStatus(ImTextureStatus_OK);
    const uint64_t uploaded = g_uiBatch.size();
    perf::texUploads.fetch_add(uploaded, std::memory_order_relaxed);
    perf::texCreatedTotal.fetch_add(created, std::memory_order_relaxed);
    perf::texUpdatedTotal.fetch_add(uploaded - created, std::memory_order_relaxed);
    perf::texPasses.Add(perf::Since(t0));
}

void ReleaseGpu()
{
    // Device idle: everything this pass submitted has finished.
    for (UiSlot& s : g_uiSlots) {
        for (const UiTex& x : s.retired)
            FreeUiTex(x);
        perf::texFreedTotal.fetch_add(s.retired.size(), std::memory_order_relaxed);
        FreeUiStaging(s);
        if (s.fence)
            g_vk.DestroyFence(g_device, s.fence, nullptr);
        s = UiSlot{};
    }
    for (const UiTex& x : g_uiRetire)
        FreeUiTex(x);
    perf::texFreedTotal.fetch_add(g_uiRetire.size(), std::memory_order_relaxed);
    g_uiRetire.clear();
    if (g_uiPool)
        g_vk.DestroyCommandPool(g_device, g_uiPool, nullptr);
    g_uiPool = VK_NULL_HANDLE;
    if (g_uiReady || g_uiFailed)
        Log("textures: ImGui textures this session: %llu created, %llu updated, %llu freed, %llu left to the backend; %llu queue waits",
            (unsigned long long)perf::texCreatedTotal.load(), (unsigned long long)perf::texUpdatedTotal.load(),
            (unsigned long long)perf::texFreedTotal.load(), (unsigned long long)perf::texFallbackTotal.load(),
            (unsigned long long)perf::queueWaitsTotal.load());
    g_uiReady = false;
    g_uiFailed = false;
    g_uiBusyLogged = false;

    std::lock_guard<std::mutex> lk(g_lock);
    for (Slot& s : g_slots) {
        FreeStaging(s);
        for (Gpu& g : s.retired)
            FreeGpu(g);
        s.retired.clear();
        if (s.fence)
            g_vk.DestroyFence(g_device, s.fence, nullptr);
        s = Slot{};
    }
    if (g_pool)
        g_vk.DestroyCommandPool(g_device, g_pool, nullptr);
    g_pool = VK_NULL_HANDLE;
    for (Gpu& g : g_retire)
        FreeGpu(g);
    g_retire.clear();
    for (auto& [handle, x] : g_tex) {
        FreeGpu(x->gpu);
        x->dirty = true;
        x->submitted = false;
    }
    g_images = 0;
    g_ready = false;
    g_failed = false;
    g_vkLoaded = false;
    g_device = VK_NULL_HANDLE;
    g_queue = VK_NULL_HANDLE;
}

} // namespace cg::textures
