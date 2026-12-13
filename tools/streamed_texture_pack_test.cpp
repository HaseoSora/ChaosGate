#include "../overlay/src/texswap_pack.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <vulkan/vulkan.h>
#include <windows.h>

static void check(VkResult r, const char *step) {
    if (r != VK_SUCCESS) {
        std::fprintf(stderr, "%s: %d\n", step, int(r));
        std::exit(1);
    }
}
#define CHECK(x) check((x), #x)
#define INS(fn)                                                                                                   \
    auto fn = reinterpret_cast<PFN_##fn>(imp(instance, #fn));                                                     \
    if (!fn)                                                                                                      \
    return 2
#define DEV(fn)                                                                                                   \
    auto fn = reinterpret_cast<PFN_##fn>(dp(device, #fn));                                                        \
    if (!fn)                                                                                                      \
    return 3

int main() {
    auto loader = LoadLibraryW(L"vulkan-1.dll");
    if (!loader)
        return 4;
    auto imp = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
    if (!imp)
        return 5;
    VkInstance instance{};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Texture stream verification";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    INS(vkCreateInstance);
    CHECK(vkCreateInstance(&ici, nullptr, &instance));
    INS(vkEnumeratePhysicalDevices);
    INS(vkGetPhysicalDeviceMemoryProperties);
    INS(vkGetPhysicalDeviceQueueFamilyProperties);
    INS(vkCreateDevice);
    INS(vkDestroyInstance);
    uint32_t count = 0;
    CHECK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    std::vector<VkPhysicalDevice> physical(count);
    CHECK(vkEnumeratePhysicalDevices(instance, &count, physical.data()));
    if (!count)
        return 6;
    auto gpu = physical[0];
    uint32_t qcount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qcount, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qcount);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qcount, qs.data());
    uint32_t family = 0;
    while (family < qcount && !(qs[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        family++;
    if (family == qcount)
        return 7;
    float pri = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &pri;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    VkDevice device{};
    CHECK(vkCreateDevice(gpu, &di, nullptr, &device));
    auto dp = reinterpret_cast<PFN_vkGetDeviceProcAddr>(imp(instance, "vkGetDeviceProcAddr"));
    if (!dp)
        return 8;
    DEV(vkGetDeviceQueue);
    DEV(vkCreateBuffer);
    DEV(vkGetBufferMemoryRequirements);
    DEV(vkAllocateMemory);
    DEV(vkBindBufferMemory);
    DEV(vkMapMemory);
    DEV(vkUnmapMemory);
    DEV(vkCreateImage);
    DEV(vkGetImageMemoryRequirements);
    DEV(vkBindImageMemory);
    DEV(vkCreateCommandPool);
    DEV(vkAllocateCommandBuffers);
    DEV(vkBeginCommandBuffer);
    DEV(vkCmdPipelineBarrier);
    DEV(vkCmdCopyBufferToImage);
    DEV(vkEndCommandBuffer);
    DEV(vkQueueSubmit);
    DEV(vkQueueWaitIdle);
    DEV(vkDestroyDevice);
    DEV(vkCreateImageView);
    DEV(vkDestroyImageView);
    DEV(vkDestroyImage);
    DEV(vkDestroyBuffer);
    DEV(vkFreeMemory);
    DEV(vkDestroyCommandPool);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
    auto alloc = [&](VkMemoryRequirements req, VkMemoryPropertyFlags flags) {
        uint32_t i = 0;
        while (i < mp.memoryTypeCount &&
               (!(req.memoryTypeBits & (1u << i)) || (mp.memoryTypes[i].propertyFlags & flags) != flags))
            i++;
        if (i == mp.memoryTypeCount)
            std::exit(9);
        VkMemoryAllocateInfo m{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        m.allocationSize = req.size;
        m.memoryTypeIndex = i;
        VkDeviceMemory mem{};
        CHECK(vkAllocateMemory(device, &m, nullptr, &mem));
        return mem;
    };
    constexpr uint32_t w = 256, h = 256;
    constexpr size_t bytes = w * h * 4;
    std::vector<uint8_t> original(bytes, 47), replacement(bytes, 220);
    for (size_t i = 3; i < bytes; i += 4)
        original[i] = replacement[i] = 255;
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (uint8_t b : original)
        hash = (hash ^ b) * 0x100000001b3ULL;
    wchar_t temp[MAX_PATH]{}, path[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"cgt", 0, path))
        return 11;
    struct Cleanup {
        const wchar_t *path;
        ~Cleanup() { DeleteFileW(path); }
    } cleanup{path};
    auto *file = _wfopen(path, L"wb");
    if (!file)
        return 12;
    const auto stored = fwrite(replacement.data(), 1, replacement.size(), file);
    fclose(file);
    if (stored != replacement.size())
        return 13;
    using Row = cg::texswap::core::StreamTexture;
    auto layer = GetModuleHandleW(L"chaosgate_overlay.dll");
    if (!layer)
        return 14;
    auto open = reinterpret_cast<uint32_t (*)(const wchar_t *, const Row *, uint32_t, uint32_t)>(
        GetProcAddress(layer, "cg_test_stream_open"));
    auto close = reinterpret_cast<void (*)(uint32_t)>(GetProcAddress(layer, "cg_test_stream_close"));
    if (!open || !close)
        return 15;
    const Row row{hash, 0, w, h, w, h};
    const Row invalid{hash, 1, w, h, w, h};
    const Row duplicates[2]{row, row};
    if (open(path, &invalid, 1, 4) || open(path, duplicates, 2, 4))
        return 16;
    auto pack = open(path, &row, 1, 4);
    if (!pack)
        return 17;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer buf{};
    CHECK(vkCreateBuffer(device, &bi, nullptr, &buf));
    VkMemoryRequirements br{};
    vkGetBufferMemoryRequirements(device, buf, &br);
    auto bm = alloc(br, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(vkBindBufferMemory(device, buf, bm, 0));
    void *ptr = nullptr;
    CHECK(vkMapMemory(device, bm, 0, br.size, 0, &ptr));
    memcpy(ptr, original.data(), bytes);
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImage image{};
    CHECK(vkCreateImage(device, &ii, nullptr, &image));
    VkMemoryRequirements ir{};
    vkGetImageMemoryRequirements(device, image, &ir);
    auto im = alloc(ir, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CHECK(vkBindImageMemory(device, image, im, 0));
    VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    ci.queueFamilyIndex = family;
    VkCommandPool pool{};
    CHECK(vkCreateCommandPool(device, &ci, nullptr, &pool));
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ca.commandPool = pool;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    CHECK(vkAllocateCommandBuffers(device, &ca, &cmd));
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &barrier);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cmd, buf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &barrier);
    CHECK(vkEndCommandBuffer(cmd));
    VkQueue q{};
    vkGetDeviceQueue(device, family, 0, &q);
    VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    sub.commandBufferCount = 1;
    sub.pCommandBuffers = &cmd;
    CHECK(vkQueueSubmit(q, 1, &sub, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(q));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ii.format;
    vi.subresourceRange = barrier.subresourceRange;
    VkImageView view{};
    CHECK(vkCreateImageView(device, &vi, nullptr, &view));
    close(pack);
    CHECK(vkQueueSubmit(q, 0, nullptr, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(q));
    vkDestroyImageView(device, view, nullptr);
    vkDestroyCommandPool(device, pool, nullptr);
    vkDestroyImage(device, image, nullptr);
    vkFreeMemory(device, im, nullptr);
    vkUnmapMemory(device, bm);
    vkDestroyBuffer(device, buf, nullptr);
    vkFreeMemory(device, bm, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);
    return 0;
}
