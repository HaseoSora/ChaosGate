// Vulkan backend of texture swap.
#include "texswap.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "log.h"
#include "perf.h"
#include "safemem.h"
#include "texswap_core.h"
#include "texswap_pack.h"
#include "textpage.h"

namespace cg::texswap {
namespace {

using namespace core;

template <typename T> void* DispatchKey(T handle) { return *reinterpret_cast<void**>(handle); }


#define CG_TS_NEXT(X) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(MapMemory2) X(MapMemory2KHR) X(UnmapMemory) X(UnmapMemory2) \
    X(UnmapMemory2KHR) X(CreateBuffer) X(DestroyBuffer) X(BindBufferMemory) X(BindBufferMemory2) X(BindBufferMemory2KHR) \
    X(CreateImage) X(DestroyImage) X(CmdCopyBufferToImage) X(CmdCopyBufferToImage2) X(CmdCopyBufferToImage2KHR) \
    X(FlushMappedMemoryRanges) X(CreateImageView) X(DestroyImageView) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(GetBufferMemoryRequirements) X(CmdPipelineBarrier) X(CmdPipelineBarrier2) X(CmdPipelineBarrier2KHR) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(QueueSubmit) X(QueueSubmit2) X(QueueSubmit2KHR) X(CreateCommandPool) \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(FreeCommandBuffers) X(CreateFence) X(DestroyFence) X(GetFenceStatus) \
    X(WaitForFences) X(CmdClearColorImage) X(ResetFences) X(ResetCommandPool) X(CmdBlitImage) X(CmdCopyBuffer) \
    X(InvalidateMappedMemoryRanges) X(GetBufferMemoryRequirements2) X(GetBufferMemoryRequirements2KHR) \
    X(GetDeviceBufferMemoryRequirements) X(GetDeviceBufferMemoryRequirementsKHR) X(CmdCopyImageToBuffer) X(CmdExecuteCommands)

struct Mem {
    VkDeviceSize size = 0;
    VkMemoryPropertyFlags flags = 0;
    bool coherent = false;
    uint8_t* map = nullptr;
    VkDeviceSize mapOffset = 0, mapSize = 0;
};

struct Buf {
    VkDeviceSize size = 0;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
};

struct Img {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageType type = VK_IMAGE_TYPE_2D;
    VkExtent3D extent{};
    uint32_t mips = 1, layers = 1;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageUsageFlags usage = 0;
    VkImageCreateFlags flags = 0;
    VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;
    VkSharingMode sharing = VK_SHARING_MODE_EXCLUSIVE;
    uint32_t uploads = 0;
    uint32_t misses = 0;
    bool viewed = false;
    // Late search: a plain texture the layer can copy from. Its layout after the last submitted command buffer that
    // touched it and that buffer's queue; writes counts the copies into it, and the hashes were read back at readAt.
    bool late = false;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t writes = 0, readAt = 0;
    uint64_t readExact = 0, readMask = 0;
    // A layer read of it is recorded; cleared when that read finished.
    bool lateReading = false;
    // Copies into it recorded in command buffers not yet submitted; it is not read back while any is.
    uint32_t pending = 0;
    // Tells this image from a later one with the same handle.
    uint64_t serial = 0;
};

struct Staging {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
};

// A game image whose views are built on a layer-owned HD image. The HD image leaves SHADER_READ_ONLY_OPTIMAL
// only inside the layer's own barriers, so its layout needs no tracking.
struct Promo {
    VkImage hd = VK_NULL_HANDLE;
    VkDeviceMemory hdMem = VK_NULL_HANDLE;
    std::vector<Staging> staging;
    uint32_t w = 0, h = 0, k = 1;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = 0;
    // Exact hash of the game upload the HD image stands for.
    uint64_t content = 0;
    std::string name;
    bool active = true, gameAlive = true, viewBuilt = false, staleLogged = false;
    // The command buffer holding the first HD upload was submitted; until then a live write could run before it.
    bool uploadSubmitted = false;
    // Queue of the last submitted HD upload; live writes go only there.
    VkQueue uploadQueue = VK_NULL_HANDLE;
    uint32_t views = 0, reuploads = 0;
};

// A game image seen at its upload, which the layer can rewrite while the game runs.
struct Live {
    VkImage game = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    // The game's upload, in the image's channel order. Changed only with g_regLock and d->lock held; orig is rewritten in
    // place only while no Fill holds it. Null when the budget was used up: art can still be written, not the game's pixels.
    uint64_t exact = 0, mask = 0;
    std::shared_ptr<std::vector<uint8_t>> orig;
    // Bytes counted against the budget.
    size_t origBytes = 0;
    std::shared_ptr<Promo> promo;
    // Fields below: d->lock.
    // Entry id shown, 0 = the game's own pixels, kShownUnknown until the upload is submitted.
    uint32_t shown = kShownUnknown;
    // Without promo: layout after the last submitted command buffer that touched the image, and its queue.
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t inflight = 0, waits = 0;
    // failed: no further live writes. tracked: counted in trackCount. noHd: a later start would not promote it either.
    // stream: orig counts against the texture pack budget instead of kMaxLiveBytes.
    bool failed = false, tracked = false, noHd = false, stream = false;
    // blitSrc: without orig, the game image can be blitted into the HD image, so its layout is tracked too.
    bool blitSrc = false, keptArtNoted = false;
    // In Dev::waitArt / Dev::waitSubmit (kListArt, kListSubmit).
    uint8_t listed = 0;
    // d->opLock: a Fill is staging a write for it.
    bool filling = false;
};

enum : uint8_t { kListArt = 1, kListSubmit = 2 };

void ReleaseOrig(Live& lv)
{
    if (lv.stream)
        StreamLiveRelease(lv.origBytes);
    else
        g_liveBytes -= lv.origBytes;
    lv.origBytes = 0;
}

enum : uint8_t { kRecLayout = 1, kRecShown = 2, kRecHdUpload = 4 };

// What a recorded command buffer leaves behind for a live image once it is submitted.
struct Rec {
    std::shared_ptr<Live> live;
    VkImageLayout layout;
    uint32_t shown;
    uint8_t what;
};

// ---------------------------------------------------------------- text page resources

// Device memory for HD text images, split into equal slots: one vkAllocateMemory serves many pages.
struct PoolBlock {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint32_t type = 0;
    VkDeviceSize slot = 0;
    uint32_t slots = 0, used = 0;
    // GetTickCount64 when the last slot was freed; empty blocks are released after kIdleMs.
    ULONGLONG emptySince = 0;
    std::vector<uint32_t> free;
};

struct PoolSlot {
    PoolBlock* block = nullptr;
    uint32_t index = 0;
};

struct RingSpan {
    VkDeviceSize off = 0, len = 0;
    uint64_t id = 0;
    uint32_t ring = 0;
};

// One persistently mapped staging buffer; spans are released when the layer command buffer that read them completed.
struct Ring {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    VkDeviceSize size = 0, head = 0;
    bool coherent = true, failed = false;
    uint64_t nextId = 1;
    ULONGLONG emptySince = 0;
    std::deque<std::pair<RingSpan, bool>> live;
};

// A reusable command buffer for text writes, with its own pool so recording one never races allocating another.
struct TextSlot {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    uint32_t family = 0;
    bool busy = false;
    // 1x images (RGBA, BGRA) the slot's GPU upscales copy the staged page into before blitting it to the HD image.
    VkImage scratch[2]{};
    VkDeviceMemory scratchMem[2]{};
};

// An HD image showing a decoded text page; game images with the same content share it.
struct TextPage {
    VkImage hd = VK_NULL_HANDLE;
    PoolSlot slot;
    uint32_t h = 0, k = 2;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = 0;
    uint32_t pal[16]{};
    std::vector<uint8_t> levels;
    // Key in Dev::textByContent, 0 = not listed there.
    uint64_t key = 0;
    // Look (TextCfg::look) of the composition the image holds or is about to hold.
    uint64_t look = 0;
    // Set under d->lock once no game image or view uses the page.
    std::atomic<bool> dead{false};
    // Fields below: d->lock.
    uint32_t games = 0, views = 0, inflight = 0;
    bool uploaded = false, queued = false;
    // levels, key and the content listing are set; until then the page only shows its GPU upscale. Set once.
    std::atomic<bool> decoded{false};
    // Under d->opLock: the staged pixels a GPU first write copies for decoding, released once decoded. A page that is
    // never decoded keeps its upscale.
    RingSpan rb;
};

// A composed page waiting for the layer's next command buffer. first: the image has never been written. gpu: a first
// write that upscales the game's staged page on the GPU; src is valid only until the game submits gameCmd (then lost).
struct TextWrite {
    std::shared_ptr<TextPage> page;
    RingSpan span;
    uint32_t lines[textpage::kMaxLines];
    uint32_t blocks = 0;
    uint64_t look = 0;
    bool first = false;
    bool gpu = false, lost = false;
    VkBuffer src = VK_NULL_HANDLE;
    VkDeviceSize srcOff = 0;
    uint32_t srcRow = 0;
    VkCommandBuffer gameCmd = VK_NULL_HANDLE;
    // The staged rows on the CPU side, read if the GPU write cannot be sent.
    VkDeviceMemory srcMem = VK_NULL_HANDLE;
    VkDeviceSize srcStart = 0;
    size_t srcPitch = 0;
};

// A layer-owned command buffer in flight on the app's queue.
struct Op {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    std::vector<Staging> staging;
    std::vector<std::shared_ptr<Live>> lives;
    std::vector<RingSpan> spans;
    std::vector<std::shared_ptr<TextPage>> pages;
    // Index in Dev::textSlots: the command buffer and fence are reused, not freed.
    int textSlot = -1;
};

// A live write staged row band by row band, up to kStreamBytesPerSubmit a submit; recorded once every row is in.
struct Fill {
    std::shared_ptr<Live> live;
    // Pixels at sw x sh, which CheapScale turns into tw x th: the entry's art, or the live image's game pixels.
    std::shared_ptr<const std::vector<uint8_t>> px;
    uint32_t sw = 0, sh = 0, tw = 0, th = 0;
    // Entry id shown once written, and the game content the write was made for.
    uint32_t id = 0;
    uint64_t exact = 0;
    // fromGame: no staging; the HD image is blitted from the game image.
    bool hd = false, art = false, fromGame = false;
    // In Dev::liveRing, or in its own buffer when the ring stayed full.
    RingSpan span;
    Staging own;
    uint8_t* ownMap = nullptr;
    bool ownCoherent = true;
    uint32_t rows = 0, ringWaits = 0;
};

// Lock order: d->opLock, g_regLock, g_textLock, g_devLock, d->resLock, d->lock, g_logLock. The texture pack cache and
// queue locks are leaves under g_regLock.
// A read-back buffer being made on its own thread; vkAllocateMemory can take a millisecond.
struct LateMake {
    size_t bytes = 0;
    Staging buf;
    uint8_t* map = nullptr;
    bool coherent = true;
    const char* why = nullptr;
    std::atomic<bool> done{false};
};

// A finished read-back being hashed on its own thread.
struct LateJob {
    struct Span {
        VkDeviceSize off;
        uint32_t w, h;
        bool ok = false;
        uint64_t exact = 0, mask = 0;
        long long us = 0;
        size_t at = 0;
    };
    std::vector<Span> spans;
    const uint8_t* map = nullptr;
    std::vector<uint8_t> px;
    std::atomic<bool> done{false};
};

struct Dev {
    VkDevice device = VK_NULL_HANDLE;
    VkDeviceSize atom = 1;
    uint32_t maxSide = 4096;
    VkPhysicalDeviceMemoryProperties memProps{};
    PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
#define CG_TS_DECLARE(n) PFN_vk##n n = nullptr;
    CG_TS_NEXT(CG_TS_DECLARE)
#undef CG_TS_DECLARE
    std::mutex lock;
    std::unordered_map<VkDeviceMemory, Mem> mems;
    std::unordered_map<VkBuffer, Buf> bufs;
    std::unordered_map<VkImage, Img> imgs;
    std::unordered_map<VkImage, std::shared_ptr<Promo>> promos;
    std::unordered_map<VkImageView, std::shared_ptr<Promo>> hdViews;
    std::unordered_map<VkQueue, uint32_t> queues;
    std::unordered_map<VkImage, std::shared_ptr<Live>> lives;
    std::unordered_map<VkCommandBuffer, std::vector<Rec>> recs;
    std::atomic<uint32_t> promoCount{0}, liveCount{0}, trackCount{0}, recCount{0}, opsInFlight{0};

    // Guards ops, pools and the layer's command pool use.
    std::mutex opLock;
    std::vector<Op> ops;
    std::vector<std::pair<uint32_t, VkCommandPool>> pools;
    // Reused by Pump, which may run on every submit while a write waits for its image to settle.
    std::vector<std::shared_ptr<Live>> pumpLives;
    // HD images a layer write may still use after a wait timed out; freed at device close.
    std::vector<std::shared_ptr<Promo>> stuck;
    std::atomic<uint64_t> seenGen{0}, seenReady{0};
    // The next pass walks every live image.
    std::atomic<bool> retry{false};
    // Live writes being staged, over one submit or several (d->opLock).
    std::vector<Fill> fills;
    std::atomic<uint32_t> fillCount{0};
    // Under d->lock: lives a pass looks at without walking all of them. waitArt: once the ready count moves; waitSubmit:
    // at the next submit.
    std::vector<std::shared_ptr<Live>> waitArt, waitSubmit;
    std::atomic<uint32_t> waitArtCount{0}, waitSubmitCount{0};

    // Text pages. resLock guards the pool, the rings and the slots; never taken while d->lock is held.
    std::mutex resLock;
    std::vector<std::unique_ptr<PoolBlock>> blocks;
    VkDeviceSize poolBytes = 0;
    Ring rings[kMaxRings];
    std::vector<TextSlot> textSlots;
    ULONGLONG textTrimAt = 0;
    // Set while an empty block or an extra ring may be waiting for its idle free, so idle submits still trim.
    std::atomic<bool> textIdleWork{false};
    // Queue family of the app's submits, for the slot a new page reserves.
    std::atomic<uint32_t> textFamily{UINT32_MAX};
    // Under d->lock.
    std::unordered_map<VkImage, std::shared_ptr<TextPage>> textOf;
    std::unordered_map<VkImageView, std::shared_ptr<TextPage>> textViews;
    std::unordered_map<TextPage*, std::shared_ptr<TextPage>> textPages;
    std::unordered_map<uint64_t, TextPage*> textByContent;
    std::vector<TextWrite> textQueue;
    std::vector<std::shared_ptr<TextPage>> textDead;
    // Pages whose GPU first write finished: their staged pixels wait in rb for decoding.
    std::vector<std::shared_ptr<TextPage>> textReads;
    // Under d->opLock: pages a write may still use after a wait timed out; freed at device close.
    std::vector<std::shared_ptr<TextPage>> textStuck;
    size_t textLevelBytes = 0;
    std::atomic<uint32_t> textCount{0}, textQueued{0}, textDeadCount{0}, textReadCount{0}, textGpuQueued{0};
    // Under resLock.
    Ring rb;
    // Staging for live writes, made at the first one and kept until device close.
    Ring liveRing;
    std::atomic<uint64_t> textSeenLook{0}, hdBytes{0};
    std::atomic<bool> textRetry{false};
    std::atomic<int64_t> textFrameUs{0};

    // Upload staging steering, fixed at device creation: memory type bits a staging buffer keeps, the cached coherent and
    // device-local types among them.
    bool uploadSteer = false;
    uint32_t uploadKeep = ~0u, uploadCached = 0, uploadDl = 0;
    std::atomic<uint64_t> uploadMoved{0};

    // HD copies of game pixels by a nearest blit in the game's command buffer: formats that can be blitted (bits as in
    // OnCreateDevice) and queue family flags. 0 once a command buffer could not be classified.
    std::atomic<uint32_t> blitFormats{0};
    std::vector<VkQueueFlags> familyFlags;
    // Under lock: the app's command pools (true: family with graphics), and its command buffers from pools without
    // graphics or of unknown family, where a blit is invalid.
    std::unordered_map<VkCommandPool, bool> appPools;
    std::unordered_map<VkCommandBuffer, VkCommandPool> noGraphicsCmds;
    std::atomic<uint32_t> noGraphicsCount{0};

    // Late search. Under lock: layouts of late images per recorded command buffer, applied at submit.
    struct LateRec {
        VkImage image;
        uint64_t serial;
        VkImageLayout layout;
        bool copy, applied;
    };
    std::unordered_map<VkCommandBuffer, std::vector<LateRec>> lateRecs;
    // Under lock: the app's command buffers and their pools, so a destroyed pool's records go with it.
    std::unordered_map<VkCommandPool, std::vector<VkCommandBuffer>> poolCmds;
    uint64_t imgSerial = 0;
    std::atomic<uint32_t> lateRecCount{0}, lateImages{0};
    // Under opLock: images to read back, and the one read in flight.
    struct LateWant {
        VkImage image;
        uint64_t serial;
        uint32_t waits;
    };
    struct LateRead {
        VkImage image;
        uint64_t serial;
        uint32_t w, h, writes;
        VkFormat f;
        VkDeviceSize off;
    };
    std::vector<LateWant> lateQueue;
    std::vector<LateRead> lateReads;
    VkCommandBuffer lateCmd = VK_NULL_HANDLE;
    VkCommandPool latePool = VK_NULL_HANDLE;
    VkFence lateFence = VK_NULL_HANDLE;
    Staging lateBuf;
    uint8_t* lateMap = nullptr;
    bool lateCoherent = true;
    size_t lateBufBytes = 0, lateNeedBytes = 0;
    std::shared_ptr<LateMake> lateMake;
    // Registry generation the queue was built for; set while a queue or a read is pending.
    std::atomic<uint64_t> lateGen{0};
    std::atomic<bool> lateBusy{false};
    std::shared_ptr<LateJob> lateJob;
};

std::mutex g_devLock;
std::unordered_map<void*, Dev*> g_devs;
// Lookup without the lock while there is one device; barrier and submit hooks run often.
std::atomic<void*> g_oneKey{nullptr};
std::atomic<Dev*> g_oneDev{nullptr};

Dev* FindDev(void* key)
{
    if (key && key == g_oneKey.load(std::memory_order_acquire))
        return g_oneDev.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_devLock);
    auto it = g_devs.find(key);
    return it == g_devs.end() ? nullptr : it->second;
}

// Called with g_devLock held.
void RefreshOneDev()
{
    g_oneKey.store(nullptr, std::memory_order_release);
    if (g_devs.size() == 1) {
        g_oneDev.store(g_devs.begin()->second, std::memory_order_relaxed);
        g_oneKey.store(g_devs.begin()->first, std::memory_order_release);
    }
}



// ---------------------------------------------------------------- HD promotion


uint32_t MemType(const Dev* d, uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < d->memProps.memoryTypeCount && i < 32; ++i)
        if ((bits & (1u << i)) && (d->memProps.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

void FreeStaging(Dev* d, const Staging& s)
{
    if (s.buf)
        d->DestroyBuffer(d->device, s.buf, nullptr);
    if (s.mem)
        d->FreeMemory(d->device, s.mem, nullptr);
}

// Caller has removed p from every map, and the GPU no longer uses it.
void FreePromo(Dev* d, Promo& p)
{
    std::vector<Staging> staging;
    VkImage hd;
    VkDeviceMemory hdMem;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        staging.swap(p.staging);
        hd = p.hd;
        hdMem = p.hdMem;
        p.hd = VK_NULL_HANDLE;
        p.hdMem = VK_NULL_HANDLE;
    }
    if (hd)
        d->DestroyImage(d->device, hd, nullptr);
    if (hdMem)
        d->FreeMemory(d->device, hdMem, nullptr);
    for (auto& s : staging)
        FreeStaging(d, s);
}

// Returns null on success, else the reason. Leaves partial objects in p for FreePromo.
const char* CreateHdImage(Dev* d, const Img& img, Promo& p)
{
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = img.flags;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = img.format;
    ci.extent = {p.w, p.h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = p.usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage hd = VK_NULL_HANDLE;
    if (d->CreateImage(d->device, &ci, nullptr, &hd) != VK_SUCCESS || !hd)
        return "HD image creation failed";
    p.hd = hd;
    VkMemoryRequirements req{};
    d->GetImageMemoryRequirements(d->device, hd, &req);
    uint32_t type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX)
        type = MemType(d, req.memoryTypeBits, 0);
    if (type == UINT32_MAX)
        return "no memory type for the HD image";
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (d->AllocateMemory(d->device, &ai, nullptr, &mem) != VK_SUCCESS || !mem)
        return "HD image memory allocation failed";
    p.hdMem = mem;
    if (d->BindImageMemory(d->device, hd, mem, 0) != VK_SUCCESS)
        return "HD image memory bind failed";
    return nullptr;
}

// A host-visible TRANSFER_SRC buffer holding src scaled to w x h. Returns null on success, else the reason.
const char* MakeStaging(Dev* d, uint32_t w, uint32_t h, const uint8_t* src, uint32_t sw, uint32_t sh, bool swapRb, Staging* out)
{
    const size_t row = size_t(w) * 4, bytes = row * h;
    Staging s;
    auto undo = [&](const char* why) {
        FreeStaging(d, s);
        return why;
    };
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d->CreateBuffer(d->device, &bi, nullptr, &s.buf) != VK_SUCCESS || !s.buf) {
        s.buf = VK_NULL_HANDLE;
        return undo("staging buffer creation failed");
    }
    VkMemoryRequirements req{};
    d->GetBufferMemoryRequirements(d->device, s.buf, &req);
    bool coherent = true;
    uint32_t type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX) {
        type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        coherent = false;
    }
    if (type == UINT32_MAX)
        return undo("no host-visible memory for a staging buffer");
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (d->AllocateMemory(d->device, &ai, nullptr, &s.mem) != VK_SUCCESS || !s.mem) {
        s.mem = VK_NULL_HANDLE;
        return undo("staging memory allocation failed");
    }
    if (d->BindBufferMemory(d->device, s.buf, s.mem, 0) != VK_SUCCESS)
        return undo("staging memory bind failed");
    void* map = nullptr;
    if (d->MapMemory(d->device, s.mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS || !map)
        return undo("staging memory map failed");
    if (!FillRows(static_cast<uint8_t*>(map), row, w, h, src, sw, sh, swapRb)) {
        d->UnmapMemory(d->device, s.mem);
        return undo("art could not be scaled to the image");
    }
    if (!coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = s.mem;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        if (d->FlushMappedMemoryRanges(d->device, 1, &range) != VK_SUCCESS) {
            d->UnmapMemory(d->device, s.mem);
            return undo("staging flush failed");
        }
    }
    d->UnmapMemory(d->device, s.mem);
    *out = s;
    return nullptr;
}

// Returns null on success, else the reason; the buffer is owned by p from then on.
const char* AddStaging(Dev* d, Promo& p, const uint8_t* src, uint32_t sw, uint32_t sh, bool swapRb, VkBuffer* out)
{
    Staging s;
    if (const char* why = MakeStaging(d, p.w, p.h, src, sw, sh, swapRb, &s))
        return why;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        try {
            p.staging.push_back(s);
        } catch (...) {
            FreeStaging(d, s);
            return "out of memory";
        }
    }
    *out = s.buf;
    return nullptr;
}

// Barrier into TRANSFER_DST, full copy, barrier into finalLayout, all inside cmd.
void RecordWrite(Dev* d, VkCommandBuffer cmd, VkImage image, uint32_t w, uint32_t h, VkBuffer staging, VkImageLayout oldLayout,
                 VkImageLayout finalLayout, VkPipelineStageFlags firstStage, VkAccessFlags firstAccess, VkDeviceSize offset = 0)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = firstAccess;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = oldLayout;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    d->CmdPipelineBarrier(cmd, firstStage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.bufferOffset = offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    d->CmdCopyBufferToImage(cmd, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = finalLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ? VK_ACCESS_SHADER_READ_BIT
                                                                             : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = finalLayout;
    // ALL_COMMANDS is valid on any queue type and covers every stage that reads the image next.
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// The HD image is in SHADER_READ_ONLY after its first upload; a refresh waits for earlier samples from any stage.
void RecordHdUpload(Dev* d, VkCommandBuffer cmd, const Promo& p, VkBuffer staging, VkImageLayout oldLayout)
{
    const bool first = oldLayout == VK_IMAGE_LAYOUT_UNDEFINED;
    RecordWrite(d, cmd, p.hd, p.w, p.h, staging, oldLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                first ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
}

// An HD copy of game pixels made by the GPU: a nearest blit from the game image, recorded in the game's command buffer
// right after its copy into that image.
struct GpuCopy {
    VkImage game = VK_NULL_HANDLE, hd = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0, k = 1;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    // refresh: in a layer command buffer, from the game image's tracked layout.
    bool first = false, refresh = false;
    // Set by Inspect: the command buffer's pool is on a queue family without graphics, where a blit is invalid.
    bool noGraphics = false;
};

uint32_t BlitBit(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return 1;
    case VK_FORMAT_R8G8B8A8_SRGB: return 2;
    case VK_FORMAT_B8G8R8A8_UNORM: return 4;
    case VK_FORMAT_B8G8R8A8_SRGB: return 8;
    default: return 0;
    }
}

// Null when the GPU can make the HD copy of this upload, else why not.
const char* GpuCopyUnfit(Dev* d, bool noGraphics, VkFormat format, VkImageUsageFlags usage, VkImageLayout layout)
{
#ifdef CG_TEST
    if (GpuCopyOff())
        return "GPU copy off for the test";
#endif
    if (!d->CmdBlitImage)
        return "no blit entry point";
    if (noGraphics)
        return "the upload is recorded for a queue without graphics";
    if (!(d->blitFormats.load(std::memory_order_relaxed) & BlitBit(format)))
        return "the format cannot be blitted";
    if (!(usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return "the game image is not a copy source";
    if (layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && layout != VK_IMAGE_LAYOUT_GENERAL)
        return "the upload's layout is not TRANSFER_DST or GENERAL";
    return nullptr;
}

void NoteCopyPath(const char* why)
{
    if (!FirstSighting(Fnv(kFnvOffset, why ? why : "gpu", strlen(why ? why : "gpu"))))
        return;
    if (why)
        Log("texswap: HD copies of game pixels are made on the CPU (%s)", why);
    else
        Log("texswap: HD copies of game pixels are made on the GPU");
}

// Whether a layer command buffer can later blit the game image into its HD image.
bool RefreshFits(const Dev* d, VkFormat format, VkImageUsageFlags usage)
{
    return !GpuCopyOff() && d->CmdBlitImage && (d->blitFormats.load(std::memory_order_relaxed) & BlitBit(format)) &&
           (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
}

// After the game's copy: its image goes from the upload's layout to a blit source and back, the HD image is written whole.
void RecordGpuCopy(Dev* d, VkCommandBuffer cmd, const GpuCopy& c)
{
    const bool general = c.layout == VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout srcLayout = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageMemoryBarrier b[2]{};
    for (auto& x : b) {
        x.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        x.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        x.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    b[0].srcAccessMask = c.refresh ? VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[0].oldLayout = c.layout;
    b[0].newLayout = srcLayout;
    b[0].image = c.game;
    b[1].srcAccessMask = 0;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].oldLayout = c.first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].image = c.hd;
    // A refresh also waits for earlier samples of the HD image from any stage.
    d->CmdPipelineBarrier(cmd, c.first ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(c.w), int32_t(c.h), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {int32_t(c.w * c.k), int32_t(c.h * c.k), 1};
    d->CmdBlitImage(cmd, c.game, srcLayout, c.hd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    b[0].srcAccessMask = 0;
    b[0].dstAccessMask = c.refresh ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    b[0].oldLayout = srcLayout;
    b[0].newLayout = c.layout;
    b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
}

constexpr VkImageUsageFlags kPlainUsage =
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
constexpr VkImageCreateFlags kPlainFlags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;

// ---------------------------------------------------------------- live images

// Called with d->lock held.
void AddRec(Dev* d, VkCommandBuffer cmd, const std::shared_ptr<Live>& lv, VkImageLayout layout, uint8_t what, uint32_t shown = 0)
{
    try {
        d->recs[cmd].push_back(Rec{lv, layout, shown, what});
    } catch (...) {
        lv->failed = true;
    }
    d->recCount = (uint32_t)d->recs.size();
}

// Called with d->lock held. A live image that is replaced or dropped leaves the wait lists, which would otherwise keep it.
void UnlistWaitLocked(Dev* d, const Live* lv)
{
    auto drop = [lv](std::vector<std::shared_ptr<Live>>& v, std::atomic<uint32_t>& count) {
        v.erase(std::remove_if(v.begin(), v.end(), [lv](const std::shared_ptr<Live>& x) { return x.get() == lv; }), v.end());
        count = (uint32_t)v.size();
    };
    if (lv->listed & kListArt)
        drop(d->waitArt, d->waitArtCount);
    if (lv->listed & kListSubmit)
        drop(d->waitSubmit, d->waitSubmitCount);
}

// Called with g_regLock held. Remembers px (t_copy when null) as the image's game pixels. reserved: the caller already took
// the pack budget for them; it is given back here on failure. Past the budget an HD image is still tracked for art, without them.
std::shared_ptr<Live> MakeLive(Dev* d, VkImage image, uint32_t w, uint32_t h, VkFormat f, uint64_t exact, uint64_t mask,
                               const std::shared_ptr<Promo>& promo, bool failed = false, bool noHd = false, bool stream = false,
                               bool reserved = false, const uint8_t* px = nullptr)
{
    const size_t bytes = size_t(w) * h * 4;
    bool keep = true;
    if (stream ? !(reserved || StreamLiveReserve(bytes)) : g_liveBytes.load() + bytes > MaxLiveBytes()) {
        if (stream || !promo) {
            HdNote("texture cannot change while the game runs:",
                   stream ? "memory limit for texture pack textures" : "memory limit for remembered textures", w, h);
            return nullptr;
        }
        keep = false;
    }
    std::shared_ptr<Live> lv;
    try {
        lv = std::make_shared<Live>();
    } catch (...) {
        if (stream)
            StreamLiveRelease(bytes);
        return nullptr;
    }
    if (keep)
        try {
            const uint8_t* from = px ? px : t_copy.data();
            lv->orig = std::make_shared<std::vector<uint8_t>>(from, from + bytes);
            lv->origBytes = bytes;
        } catch (...) {
            if (stream) {
                StreamLiveRelease(bytes);
                return nullptr;
            }
            if (!promo)
                return nullptr;
            keep = false;
        }
    if (!keep)
        HdNote("HD texture cannot go back to its game pixels while the game runs:", "memory limit for remembered textures", w, h);
    lv->stream = stream;
    lv->game = image;
    lv->w = w;
    lv->h = h;
    lv->format = f;
    lv->exact = exact;
    lv->mask = mask;
    lv->promo = promo;
    lv->failed = failed;
    lv->tracked = !promo && !failed;
    lv->noHd = noHd || failed;
    std::lock_guard<std::mutex> lk(d->lock);
    if (promo && !keep && !failed) {
        auto ii = d->imgs.find(image);
        lv->blitSrc = lv->tracked = ii != d->imgs.end() && RefreshFits(d, f, ii->second.usage);
    }
    try {
        auto& slot = d->lives[image];
        if (slot) {
            ReleaseOrig(*slot);
            if (slot->tracked)
                d->trackCount--;
            UnlistWaitLocked(d, slot.get());
        }
        slot = lv;
    } catch (...) {
        if (stream)
            StreamLiveRelease(bytes);
        return nullptr;
    }
    if (!stream)
        g_liveBytes += lv->origBytes;
    if (lv->tracked)
        d->trackCount++;
    d->liveCount = (uint32_t)d->lives.size();
    return lv;
}

void DropLiveLocked(Dev* d, VkImage image)
{
    auto it = d->lives.find(image);
    if (it == d->lives.end())
        return;
    const Live* gone = it->second.get();
    ReleaseOrig(*it->second);
    if (it->second->tracked)
        d->trackCount--;
    UnlistWaitLocked(d, gone);
    d->lives.erase(it);
    d->liveCount = (uint32_t)d->lives.size();
    // Command buffers the app freed without beginning again would otherwise keep the pixels alive.
    for (auto ri = d->recs.begin(); ri != d->recs.end();) {
        auto& v = ri->second;
        v.erase(std::remove_if(v.begin(), v.end(), [&](const Rec& r) { return r.live.get() == gone; }), v.end());
        ri = v.empty() ? d->recs.erase(ri) : std::next(ri);
    }
    d->recCount = (uint32_t)d->recs.size();
}

// Called with d->lock held. The next pass looks at lv: at the next submit, or once the ready count moves.
void ListWaitLocked(Dev* d, const std::shared_ptr<Live>& lv, uint8_t list)
{
    if (lv->listed & list)
        return;
    auto& v = list == kListArt ? d->waitArt : d->waitSubmit;
    try {
        v.push_back(lv);
    } catch (...) {
        d->retry = true;
        return;
    }
    lv->listed |= list;
    (list == kListArt ? d->waitArtCount : d->waitSubmitCount) = (uint32_t)v.size();
}

void DropLive(Dev* d, VkImage image)
{
    std::lock_guard<std::mutex> lk(d->lock);
    DropLiveLocked(d, image);
}

void LiveNote(const char* why, uint32_t w, uint32_t h) { HdNote("live change not applied; texture keeps its current look:", why, w, h); }

// Called with g_regLock held. Promotes the image to a k-times HD image holding art (scaled), or the game's pixels
// upscaled when art is null. pack: a texture pack row whose art a live write brings once loaded. False after a fallback,
// or when pack art cannot follow; both are logged. *gpu is set when the caller records the upscale after the game's copy.
bool Promote(Dev* d, VkCommandBuffer cmd, VkImage gameImg, uint32_t k, Entry* art, uint64_t exact, uint64_t mask, long long us,
             bool* forGood, VkImageLayout layout, GpuCopy* gpu, Entry* pack = nullptr)
{
    *forGood = true;
    Img img;
    const char* why = nullptr;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(gameImg);
        if (ii == d->imgs.end())
            why = "image no longer tracked";
        else if (ii->second.viewed)
            why = "a view of the image existed before the upload";
        else if (d->promos.count(gameImg))
            why = "image was promoted before";
        if (ii != d->imgs.end())
            img = ii->second;
    }
    const uint32_t gw = img.extent.width, gh = img.extent.height;
    auto fallback = [&](const char* reason) {
        HdNote(art ? "HD art not used; shown at the texture's size:" : "HD copy not made; texture stays as uploaded:", reason, gw, gh);
        return false;
    };
    if (why)
        return fallback(why);
    if (!IsRgba8(img.format) && !IsBgra8(img.format))
        return fallback("format is not 8-bit RGBA or BGRA");
    if ((img.usage & ~kPlainUsage) || !(img.usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return fallback("image is not a plain sampled texture");
    if (img.flags & ~kPlainFlags)
        return fallback("image has create flags the layer does not copy");
    if (img.tiling != VK_IMAGE_TILING_OPTIMAL || img.sharing != VK_SHARING_MODE_EXCLUSIVE)
        return fallback("image is not optimal-tiled and exclusive");
    if (gw * k > d->maxSide || gh * k > d->maxSide || gw * k > kMaxSide || gh * k > kMaxSide)
        return fallback("HD size is over the device's image limit");
    // Failures past this point depend on memory or timing, not on the image.
    *forGood = false;
    // The pack budget is taken before the HD image exists, so a listed HD image always gets its live state.
    struct Hold {
        size_t bytes = 0;
        ~Hold()
        {
            if (bytes)
                StreamLiveRelease(bytes);
        }
    } hold;
    if (pack) {
        if (!StreamLiveReserve(size_t(gw) * gh * 4))
            return fallback("memory limit for texture pack textures");
        hold.bytes = size_t(gw) * gh * 4;
    }

    std::shared_ptr<Promo> p;
    try {
        p = std::make_shared<Promo>();
        p->name = art ? art->name : pack ? pack->name : "game pixels";
    } catch (...) {
        return fallback("out of memory");
    }
    p->w = gw * k;
    p->h = gh * k;
    p->k = k;
    p->format = img.format;
    p->usage = img.usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    p->content = exact;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    VkBuffer staging = VK_NULL_HANDLE;
    const char* cpuWhy = art ? nullptr : GpuCopyUnfit(d, gpu->noGraphics, img.format, img.usage, layout);
    const bool onGpu = !art && !cpuWhy;
    why = CreateHdImage(d, img, *p);
    if (!why && !onGpu)
        why = art ? AddStaging(d, *p, art->rgba->data(), art->artW, art->artH, IsBgra8(img.format), &staging)
                  : AddStaging(d, *p, t_copy.data(), gw, gh, false, &staging);
    if (why) {
        FreePromo(d, *p);
        return fallback(why);
    }
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(gameImg);
        if (ii == d->imgs.end() || ii->second.viewed || d->promos.count(gameImg)) {
            why = "the image changed while its HD copy was made";
        } else {
            try {
                d->promos[gameImg] = p;
                d->promoCount = (uint32_t)d->promos.size();
            } catch (...) {
                why = "out of memory";
            }
        }
    }
    if (why) {
        FreePromo(d, *p);
        return fallback(why);
    }
    // Once listed, the HD image goes only with the game image or its last view: the view hook may already use it.
    if (onGpu)
        *gpu = GpuCopy{gameImg, p->hd, gw, gh, k, layout, true};
    else
        RecordHdUpload(d, cmd, *p, staging, VK_IMAGE_LAYOUT_UNDEFINED);
    if (!art)
        NoteCopyPath(cpuWhy);
    hold.bytes = 0;
    if (auto lv = MakeLive(d, gameImg, gw, gh, img.format, exact, mask, p, false, false, pack != nullptr, pack != nullptr)) {
        std::lock_guard<std::mutex> lk(d->lock);
        AddRec(d, cmd, lv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kRecHdUpload | kRecShown, art ? art->id : 0);
        if (lv->tracked)
            AddRec(d, cmd, lv, layout, kRecLayout);
        if (pack)
            ListWaitLocked(d, lv, kListArt);
    } else if (pack) {
        // Pack art reaches the HD image only through a live write.
        g_promoted++;
        HdNote("texture pack art not used; HD copy shows the game's pixels:", "its game pixels could not be kept", gw, gh);
        return false;
    }
    g_promoted++;
    if (art) {
        art->hits++;
        art->lastFormat = (uint32_t)img.format;
    }
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: promoted %ux%u fmt=%d %s=%016llx to %ux%u with '%s'%s (id %u, image=%p hd=%p, hash us=%lld, hd us=%lld)", gw, gh,
            (int)img.format, art && art->key.match == AlphaMask ? "mask" : "exact",
            (unsigned long long)(art ? art->key.hash : exact), p->w, p->h, p->name.c_str(), pack ? ", art follows once loaded" : "",
            art ? art->id : pack ? pack->id : 0, (void*)gameImg, (void*)p->hd, us, (long long)MicrosSince(t0));
    return true;
}

// Before the view exists a dropped promotion leaves the texture vanilla; after it, the HD image can only keep its art.
void PromoUnreadable(Dev* d, Promo& p, VkImage gameImg, const char* why, uint32_t w, uint32_t h)
{
    bool dropped = false, stale = false;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        if (!p.viewBuilt) {
            dropped = p.active;
            p.active = false;
            DropLiveLocked(d, gameImg);
        } else if (!p.staleLogged) {
            p.staleLogged = stale = true;
        }
    }
    if (dropped)
        HdNote("HD promotion dropped, texture stays vanilla: unreadable re-upload", why, w, h);
    if (stale)
        Log("texswap: HD image of %p (%ux%u) keeps its art after an upload it cannot follow (%s)", (void*)gameImg, w, h, why);
}

// Re-upload into a promoted image; t_copy holds the new pixels. Same content: the HD image already shows what the
// registry asks for. Other content after the view exists refreshes it with matching art, else a nearest upscale.
void PromotedUpload(Dev* d, VkCommandBuffer cmd, VkImage gameImg, const std::shared_ptr<Promo>& p, uint64_t exact, uint64_t mask,
                    uint32_t w, uint32_t h, VkFormat f, const Img& img, VkImageLayout layout, GpuCopy* gpu)
{
    bool viewBuilt, dropped = false;
    uint32_t reuploads;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        if (exact == p->content)
            return;
        viewBuilt = p->viewBuilt;
        reuploads = p->reuploads;
        if (!viewBuilt) {
            dropped = p->active;
            p->active = false;
            DropLiveLocked(d, gameImg);
        }
    }
    if (!viewBuilt) {
        if (dropped)
            HdNote("HD promotion dropped, texture stays vanilla:", "uploaded again with other content before its view", w, h);
        return;
    }
    if (reuploads >= kMaxReuploads)
        return PromoUnreadable(d, *p, gameImg, "re-upload limit reached", w, h);

    std::lock_guard<std::mutex> rl(g_regLock);
    Entry* hit = Desired(w, h, f, exact, mask);
    // Pack art, and art that only an area average or a shrink fits to the HD size, come with a live write once the pack
    // worker has them; until then the HD image shows the game's pixels.
    Entry* later = hit && (IsStream(*hit) || !CheapScale(p->w, p->h, hit->artW, hit->artH)) ? hit : nullptr;
    if (later)
        hit = nullptr;
    const char* cpuWhy = hit ? nullptr : GpuCopyUnfit(d, gpu->noGraphics, img.format, img.usage, layout);
    VkBuffer staging = VK_NULL_HANDLE;
    if (hit || cpuWhy) {
        const char* why = hit ? AddStaging(d, *p, hit->rgba->data(), hit->artW, hit->artH, IsBgra8(f), &staging)
                              : AddStaging(d, *p, t_copy.data(), w, h, false, &staging);
        if (why)
            return PromoUnreadable(d, *p, gameImg, why, w, h);
    }
    std::shared_ptr<Live> lv;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        p->content = exact;
        p->reuploads++;
        auto li = d->lives.find(gameImg);
        if (li != d->lives.end()) {
            lv = li->second;
            lv->exact = exact;
            lv->mask = mask;
            const size_t bytes = size_t(w) * h * 4;
            if (lv->orig && lv->orig->size() == bytes) {
                // A Fill may still be staging the old pixels from its own reference.
                if (lv->orig.use_count() == 1) {
                    memcpy(lv->orig->data(), t_copy.data(), bytes);
                } else {
                    try {
                        lv->orig = std::make_shared<std::vector<uint8_t>>(t_copy.begin(), t_copy.begin() + bytes);
                    } catch (...) {
                        ReleaseOrig(*lv);
                        lv->orig.reset();
                    }
                }
            }
        }
    }
    // Its game pixels did not fit the budget at the promotion: tracked now, at least for art.
    if (!lv)
        lv = MakeLive(d, gameImg, w, h, f, exact, mask, p);
    if (lv) {
        std::lock_guard<std::mutex> lk(d->lock);
        AddRec(d, cmd, lv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kRecHdUpload | kRecShown, hit ? hit->id : 0);
        if (lv->tracked)
            AddRec(d, cmd, lv, layout, kRecLayout);
        if (later)
            ListWaitLocked(d, lv, kListArt);
    }
    if (staging)
        RecordHdUpload(d, cmd, *p, staging, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    else
        *gpu = GpuCopy{gameImg, p->hd, w, h, p->k, layout, false};
    if (!hit)
        NoteCopyPath(cpuWhy);
    if (later)
        WantArt(*later, p->w, p->h);
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: HD image of %p refreshed after a re-upload (exact=%016llx, %s)", (void*)gameImg, (unsigned long long)exact,
            hit ? hit->name.c_str() : later ? "upscaled game pixels, art follows" : "upscaled game pixels");
}

struct Staged {
    uint8_t* src;
    size_t pitch;
    uint32_t w, h, count;
    VkFormat f;
    Mem mem;
    VkDeviceMemory memory;
    VkDeviceSize start, span;
};

// Overwrites the staged rows with w x h RGBA (channel-swapped for BGRA), flushing non-coherent memory.
bool WriteStaged(Dev* d, const Staged& s, const uint8_t* rgba)
{
    const bool bgra = IsBgra8(s.f);
    if (!s.mem.coherent || g_cfg.forceNonCoherent) {
        const VkDeviceSize atom = d->atom ? d->atom : 1;
        VkDeviceSize lo = s.start / atom * atom, hi = (s.start + s.span + atom - 1) / atom * atom;
        VkDeviceSize size = hi - lo;
        if (lo < s.mem.mapOffset) {
            Skip("flush range below the mapping", s.w, s.h, s.f, s.count);
            return false;
        }
        if (hi > s.mem.mapOffset + s.mem.mapSize) {
            if (s.mem.mapOffset + s.mem.mapSize != s.mem.size) {
                Skip("flush range past the mapping", s.w, s.h, s.f, s.count);
                return false;
            }
            size = VK_WHOLE_SIZE;
        }
        if (!safemem::WriteRows(s.src, rgba, s.w, s.h, s.pitch, bgra)) {
            Skip("staging memory not writable", s.w, s.h, s.f, s.count);
            return false;
        }
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = s.memory;
        range.offset = lo;
        range.size = size;
        const VkResult fr = d->FlushMappedMemoryRanges(d->device, 1, &range);
        if (fr != VK_SUCCESS)
            Log("texswap: vkFlushMappedMemoryRanges failed (%d) for %ux%u", fr, s.w, s.h);
        return true;
    }
    if (!safemem::WriteRows(s.src, rgba, s.w, s.h, s.pitch, bgra)) {
        Skip("staging memory not writable", s.w, s.h, s.f, s.count);
        return false;
    }
    return true;
}

// Pump records the layer's command buffers and runs inside the app's vkQueueSubmit; without either nothing is written.
bool LiveWritesRun(const Dev* d) { return d->setLoaderData && d->QueueSubmit; }

// Called with g_regLock held. Writes the entry's art at the texture's size into the staged upload. With follows, art that
// needs a shrink or an area average comes from the pack worker: false with *later set while it is made, and a live
// write brings it. Without, or when the worker could not make it, it is scaled here.
bool WriteHit1x(Dev* d, Entry& e, const Staged& s, long long us, bool follows, bool* later)
{
    *later = false;
    const uint8_t* px = e.rgba->data();
    ArtSrc src;
    bool scaleHere = e.scale != 1;
    if (follows && LiveWritesRun(d) && !CheapScale(s.w, s.h, e.artW, e.artH)) {
        const ArtState st = LiveArt(e, s.w, s.h, &src);
        if (st == ArtState::Waiting) {
            *later = true;
            return false;
        }
        if (st == ArtState::Ready) {
            px = src.px->data();
            scaleHere = false;
        }
    }
    if (scaleHere) {
        try {
            t_base.resize(size_t(s.w) * s.h * 4);
        } catch (...) {
            return false;
        }
        if (!FillRows(t_base.data(), size_t(s.w) * 4, s.w, s.h, e.rgba->data(), e.artW, e.artH, false))
            return false;
        px = t_base.data();
    }
    if (!WriteStaged(d, s, px))
        return false;
    e.hits++;
    e.lastFormat = (uint32_t)s.f;
    g_replaced++;
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: replaced %ux%u fmt=%d %s=%016llx with '%s'%s (id %u, hit %llu, mem=0x%x, hash us=%lld)", s.w, s.h, (int)s.f,
            e.key.match == AlphaMask ? "mask" : "exact", (unsigned long long)e.key.hash, e.name.c_str(),
            e.scale != 1 ? " at the texture's size" : "", e.id, (unsigned long long)e.hits, (unsigned)s.mem.flags, us);
    return true;
}

// ---------------------------------------------------------------- text pages

thread_local std::vector<uint8_t> t_levels;

void PollOps(Dev* d);

VkDeviceSize AlignUp(VkDeviceSize v, VkDeviceSize a) { return a > 1 ? (v + a - 1) / a * a : v; }


// Ring index of Dev::liveRing in RingSpan::ring.
constexpr uint32_t kLiveRing = kMaxRings;
constexpr VkDeviceSize kLiveRingBytes = VkDeviceSize(16) << 20;

Ring* RingAt(Dev* d, uint32_t idx) { return idx < kMaxRings ? &d->rings[idx] : idx == kLiveRing ? &d->liveRing : nullptr; }

// Called with d->resLock held.
const char* RingCreate(Dev* d, Ring& r, VkDeviceSize size)
{
    if (r.map)
        return nullptr;
    if (r.failed)
        return "staging ring unavailable";
    r.failed = true;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d->CreateBuffer(d->device, &bi, nullptr, &r.buf) != VK_SUCCESS || !r.buf) {
        r.buf = VK_NULL_HANDLE;
        return "staging ring creation failed";
    }
    VkMemoryRequirements req{};
    d->GetBufferMemoryRequirements(d->device, r.buf, &req);
    // System memory first: the ring is written by the CPU and read once by a copy.
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < d->memProps.memoryTypeCount && i < 32 && type == UINT32_MAX; ++i) {
        const VkMemoryPropertyFlags fl = d->memProps.memoryTypes[i].propertyFlags;
        if ((req.memoryTypeBits & (1u << i)) && (fl & want) == want && !(fl & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = i;
    }
    if (type == UINT32_MAX)
        type = MemType(d, req.memoryTypeBits, want);
    r.coherent = type != UINT32_MAX;
#ifdef CG_TEST
    if (g_cfg.forceNonCoherent)
        r.coherent = false;
#endif
    if (type == UINT32_MAX)
        type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    const char* why = nullptr;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    void* map = nullptr;
    if (type == UINT32_MAX)
        why = "no host-visible memory for the staging ring";
    else if (d->AllocateMemory(d->device, &ai, nullptr, &r.mem) != VK_SUCCESS || !r.mem)
        why = (r.mem = VK_NULL_HANDLE, "staging ring allocation failed");
    else if (d->BindBufferMemory(d->device, r.buf, r.mem, 0) != VK_SUCCESS)
        why = "staging ring bind failed";
    else if (d->MapMemory(d->device, r.mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS || !map)
        why = "staging ring map failed";
    if (why) {
        d->DestroyBuffer(d->device, r.buf, nullptr);
        if (r.mem)
            d->FreeMemory(d->device, r.mem, nullptr);
        r.buf = VK_NULL_HANDLE;
        r.mem = VK_NULL_HANDLE;
        return why;
    }
    r.map = static_cast<uint8_t*>(map);
    r.size = size;
    r.failed = false;
    r.emptySince = GetTickCount64();
    return nullptr;
}

// Called with d->resLock held.
const char* RingInit(Dev* d, uint32_t idx)
{
    Ring& r = d->rings[idx];
    if (r.map)
        return nullptr;
    const int64_t t0 = perf::Now();
    if (const char* why = RingCreate(d, r, RingBytes()))
        return why;
    d->textIdleWork.store(true, std::memory_order_relaxed);
    g_tc.ringInits++;
    perf::Max(g_tc.allocUs, perf::Since(t0));
    return nullptr;
}

// Called with d->resLock held.
void RingDestroy(Dev* d, Ring& r)
{
    if (r.mem) {
        d->UnmapMemory(d->device, r.mem);
        d->DestroyBuffer(d->device, r.buf, nullptr);
        d->FreeMemory(d->device, r.mem, nullptr);
    }
    r = Ring{};
}

// Called with d->resLock held. Spans are handed out in order and released in any order; space is reused oldest first.
bool RingAllocIn(Ring& r, VkDeviceSize len, RingSpan* out)
{
    if (!r.map || !len || len > r.size)
        return false;
    VkDeviceSize off;
    if (r.live.empty()) {
        off = 0;
    } else {
        const VkDeviceSize tail = r.live.front().first.off;
        if (r.head > tail)
            off = r.head + len <= r.size ? r.head : (len < tail ? 0 : r.size);
        else
            off = r.head + len < tail ? r.head : r.size;
        if (off == r.size)
            return false;
    }
    try {
        r.live.emplace_back(RingSpan{off, len, r.nextId, 0}, false);
    } catch (...) {
        return false;
    }
    *out = RingSpan{off, len, r.nextId++, 0};
    r.head = off + len;
    return true;
}

// Called with d->resLock held. Tries the rings in order and adds one while under kMaxRings.
const char* RingAlloc(Dev* d, VkDeviceSize len, RingSpan* out)
{
    len = AlignUp(len, kRingAlign);
    for (uint32_t i = 0; i < kMaxRings; ++i) {
        Ring& r = d->rings[i];
        if (!r.map) {
            if (const char* why = RingInit(d, i))
                return i == 0 ? why : "staging ring full";
        }
        if (RingAllocIn(r, len, out)) {
            out->ring = i;
            r.live.back().first.ring = i;
            g_tc.ringBytes += len;
            return nullptr;
        }
    }
    return "staging ring full";
}

// Called with d->resLock held. True when r is empty now.
bool ReleaseIn(Ring& r, const RingSpan& s)
{
    for (auto& e : r.live)
        if (e.first.id == s.id) {
            e.second = true;
            break;
        }
    while (!r.live.empty() && r.live.front().second)
        r.live.pop_front();
    if (!r.live.empty())
        return false;
    r.head = 0;
    return true;
}

// Called with d->resLock held.
void RingRelease(Dev* d, const RingSpan& s)
{
    Ring* r = RingAt(d, s.ring);
    if (!s.len || !r)
        return;
    if (ReleaseIn(*r, s) && s.ring != kLiveRing) {
        r->emptySince = GetTickCount64();
        d->textIdleWork.store(true, std::memory_order_relaxed);
    }
}

void ReleaseSpan(Dev* d, const RingSpan& s)
{
    if (!s.len)
        return;
    std::lock_guard<std::mutex> lk(d->resLock);
    RingRelease(d, s);
}

void FlushSpan(Dev* d, const RingSpan& s)
{
    const Ring* rp = RingAt(d, s.ring);
    if (!rp || rp->coherent || !s.len)
        return;
    const Ring& r = *rp;
    const VkDeviceSize atom = d->atom ? d->atom : 1;
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = r.mem;
    range.offset = s.off / atom * atom;
    const VkDeviceSize hi = AlignUp(s.off + s.len, atom);
    range.size = hi >= r.size ? VK_WHOLE_SIZE : hi - range.offset;
    if (d->FlushMappedMemoryRanges(d->device, 1, &range) != VK_SUCCESS)
        TextNote("staging ring flush failed");
}

// Called with d->resLock held. The readback ring: host-cached system memory, so decoding reads at cache speed.
const char* RbInit(Dev* d)
{
    Ring& r = d->rb;
    if (r.map)
        return nullptr;
    if (r.failed)
        return "readback ring unavailable";
    r.failed = true;
    const int64_t t0 = perf::Now();
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = ReadbackBytes();
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d->CreateBuffer(d->device, &bi, nullptr, &r.buf) != VK_SUCCESS || !r.buf) {
        r.buf = VK_NULL_HANDLE;
        return "readback ring creation failed";
    }
    VkMemoryRequirements req{};
    d->GetBufferMemoryRequirements(d->device, r.buf, &req);
    const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < d->memProps.memoryTypeCount && i < 32 && type == UINT32_MAX; ++i) {
        const VkMemoryPropertyFlags fl = d->memProps.memoryTypes[i].propertyFlags;
        if ((req.memoryTypeBits & (1u << i)) && (fl & cached) == cached && !(fl & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = i;
    }
    if (type == UINT32_MAX)
        type = MemType(d, req.memoryTypeBits, cached);
    if (type == UINT32_MAX)
        type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    const char* why = nullptr;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    void* map = nullptr;
    if (type == UINT32_MAX)
        why = "no host-visible memory for the readback ring";
    else if (d->AllocateMemory(d->device, &ai, nullptr, &r.mem) != VK_SUCCESS || !r.mem)
        why = (r.mem = VK_NULL_HANDLE, "readback ring allocation failed");
    else if (d->BindBufferMemory(d->device, r.buf, r.mem, 0) != VK_SUCCESS)
        why = "readback ring bind failed";
    else if (d->MapMemory(d->device, r.mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS || !map)
        why = "readback ring map failed";
    if (why) {
        d->DestroyBuffer(d->device, r.buf, nullptr);
        if (r.mem)
            d->FreeMemory(d->device, r.mem, nullptr);
        r.buf = VK_NULL_HANDLE;
        r.mem = VK_NULL_HANDLE;
        return why;
    }
    r.coherent = (d->memProps.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    r.map = static_cast<uint8_t*>(map);
    r.size = ReadbackBytes();
    r.failed = false;
    perf::Max(g_tc.allocUs, perf::Since(t0));
    return nullptr;
}

// Called with d->resLock held.
bool RbAlloc(Dev* d, VkDeviceSize len, RingSpan* out)
{
    if (RbInit(d))
        return false;
    return RingAllocIn(d->rb, AlignUp(len, kRingAlign), out);
}

void RbRelease(Dev* d, RingSpan& s)
{
    if (!s.len)
        return;
    {
        std::lock_guard<std::mutex> lk(d->resLock);
        ReleaseIn(d->rb, s);
    }
    s = RingSpan{};
}

// Makes the GPU's writes to s visible to the CPU when the ring is not coherent.
void RbInvalidate(Dev* d, const RingSpan& s)
{
    const Ring& r = d->rb;
    if (r.coherent || !s.len)
        return;
    const VkDeviceSize atom = d->atom ? d->atom : 1;
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = r.mem;
    range.offset = s.off / atom * atom;
    const VkDeviceSize hi = AlignUp(s.off + s.len, atom);
    range.size = hi >= r.size ? VK_WHOLE_SIZE : hi - range.offset;
    d->InvalidateMappedMemoryRanges(d->device, 1, &range);
}

// Called with d->resLock held. The slot's 1x image of the format for GPU upscales, made on first use.
bool EnsureScratch(Dev* d, TextSlot& t, VkFormat f)
{
    const int i = IsBgra8(f) ? 1 : 0;
    if (t.scratch[i])
        return true;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = i ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {textpage::kPageW, textpage::kMaxPageH, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    if (d->CreateImage(d->device, &ci, nullptr, &img) != VK_SUCCESS || !img)
        return false;
    VkMemoryRequirements req{};
    d->GetImageMemoryRequirements(d->device, img, &req);
    uint32_t type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX)
        type = MemType(d, req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (type == UINT32_MAX || d->AllocateMemory(d->device, &ai, nullptr, &mem) != VK_SUCCESS || !mem ||
        d->BindImageMemory(d->device, img, mem, 0) != VK_SUCCESS) {
        d->DestroyImage(d->device, img, nullptr);
        if (mem)
            d->FreeMemory(d->device, mem, nullptr);
        return false;
    }
    t.scratch[i] = img;
    t.scratchMem[i] = mem;
    return true;
}

// Called with d->resLock held.
void FreeBlockAt(Dev* d, size_t i)
{
    PoolBlock* b = d->blocks[i].get();
    d->FreeMemory(d->device, b->mem, nullptr);
    d->poolBytes -= b->slot * b->slots;
    d->hdBytes = d->poolBytes;
    d->blocks.erase(d->blocks.begin() + i);
    g_tc.blockFrees++;
}

// Called with d->resLock held. Frees empty blocks, all of them or those idle since before `before`.
void FreeEmptyBlocks(Dev* d, ULONGLONG before)
{
    for (size_t i = d->blocks.size(); i-- > 0;)
        if (!d->blocks[i]->used && d->blocks[i]->emptySince <= before)
            FreeBlockAt(d, i);
}

// Called with d->resLock held. Empty blocks do not count against kPoolMaxBytes: they are freed to make room.
const char* PoolAlloc(Dev* d, const VkMemoryRequirements& req, PoolSlot* out, VkDeviceMemory* mem, VkDeviceSize* off)
{
    const VkDeviceSize slot = AlignUp(req.size, req.alignment ? req.alignment : 1);
    uint32_t type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX)
        type = MemType(d, req.memoryTypeBits, 0);
    if (type == UINT32_MAX || !slot)
        return "no memory type for an HD text image";
    PoolBlock* b = nullptr;
    for (auto& x : d->blocks)
        if (x->type == type && x->slot == slot && !x->free.empty()) {
            b = x.get();
            break;
        }
    if (!b) {
        const uint32_t slots =
            slot >= kPoolBlockTarget ? 1u : (uint32_t)std::min<VkDeviceSize>(64, std::max<VkDeviceSize>(2, kPoolBlockTarget / slot));
        const VkDeviceSize bytes = slot * slots;
        if (d->poolBytes + bytes > kPoolMaxBytes)
            FreeEmptyBlocks(d, ~0ull);
        if (d->poolBytes + bytes > kPoolMaxBytes)
            return "HD text memory limit reached";
        std::unique_ptr<PoolBlock> nb;
        try {
            nb = std::make_unique<PoolBlock>();
            nb->free.reserve(slots);
            d->blocks.reserve(d->blocks.size() + 1);
        } catch (...) {
            return "out of memory";
        }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = bytes;
        ai.memoryTypeIndex = type;
        const int64_t t0 = perf::Now();
        if (d->AllocateMemory(d->device, &ai, nullptr, &nb->mem) != VK_SUCCESS || !nb->mem)
            return "HD text memory allocation failed";
        perf::Max(g_tc.allocUs, perf::Since(t0));
        nb->type = type;
        nb->slot = slot;
        nb->slots = slots;
        for (uint32_t i = slots; i-- > 0;)
            nb->free.push_back(i);
        d->poolBytes += bytes;
        d->hdBytes = d->poolBytes;
        b = nb.get();
        d->blocks.push_back(std::move(nb));
        g_tc.blockAllocs++;
    }
    out->block = b;
    out->index = b->free.back();
    b->free.pop_back();
    b->used++;
    *mem = b->mem;
    *off = slot * out->index;
    return nullptr;
}

// Called with d->resLock held. A block that empties is kept for reuse until it has been idle kIdleMs, or freed at once
// when another empty block of its size is kept.
void PoolFree(Dev* d, PoolSlot& s)
{
    PoolBlock* b = s.block;
    if (!b)
        return;
    s.block = nullptr;
    b->free.push_back(s.index);
    b->used--;
    if (b->used)
        return;
    b->emptySince = GetTickCount64();
    d->textIdleWork.store(true, std::memory_order_relaxed);
    size_t self = d->blocks.size();
    bool other = false;
    for (size_t i = 0; i < d->blocks.size(); ++i) {
        const PoolBlock* x = d->blocks[i].get();
        if (x == b)
            self = i;
        else if (x->type == b->type && x->slot == b->slot && x->used == 0)
            other = true;
    }
    if (other && self < d->blocks.size())
        FreeBlockAt(d, self);
}

// Called with d->resLock held. Releases idle empty blocks and idle extra rings.
void TrimTextResLocked(Dev* d)
{
    const ULONGLONG now = GetTickCount64();
    if (now < d->textTrimAt)
        return;
    d->textTrimAt = now + TrimEveryMs();
    if (now > IdleMs())
        FreeEmptyBlocks(d, now - IdleMs());
    for (uint32_t i = 1; i < kMaxRings; ++i) {
        Ring& r = d->rings[i];
        if (r.map && r.live.empty() && now - r.emptySince >= IdleMs())
            RingDestroy(d, r);
    }
    bool left = false;
    for (const auto& b : d->blocks)
        left = left || !b->used;
    for (uint32_t i = 1; i < kMaxRings && !left; ++i)
        left = d->rings[i].map != nullptr;
    d->textIdleWork.store(left, std::memory_order_relaxed);
}

// Called with d->resLock held. Adds a slot for the family; false when Vulkan refused.
bool AddTextSlotLocked(Dev* d, uint32_t family)
{
    const int64_t t0 = perf::Now();
    TextSlot t;
    t.family = family;
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pi.queueFamilyIndex = family;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    bool ok = false;
    try {
        d->textSlots.reserve(d->textSlots.size() + 1);
        ok = d->CreateCommandPool(d->device, &pi, nullptr, &t.pool) == VK_SUCCESS && t.pool;
    } catch (...) {
    }
    if (ok) {
        ai.commandPool = t.pool;
        ok = d->AllocateCommandBuffers(d->device, &ai, &t.cmd) == VK_SUCCESS && t.cmd && d->setLoaderData &&
             d->setLoaderData(d->device, t.cmd) == VK_SUCCESS && d->CreateFence(d->device, &fi, nullptr, &t.fence) == VK_SUCCESS &&
             t.fence;
    }
    if (!ok) {
        if (t.fence)
            d->DestroyFence(d->device, t.fence, nullptr);
        if (t.pool)
            d->DestroyCommandPool(d->device, t.pool, nullptr);
        return false;
    }
    d->textSlots.push_back(t);
    g_tc.slotAdds++;
    perf::Max(g_tc.allocUs, perf::Since(t0));
    return true;
}

// A new page needs a slot of the app's queue family to exist, so its first write never waits on an allocation.
bool ReserveTextSlot(Dev* d)
{
    uint32_t family = d->textFamily.load(std::memory_order_relaxed);
    if (family == UINT32_MAX) {
        // Before the first submit: the device's queues, when they share one family.
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& q : d->queues) {
            if (family != UINT32_MAX && q.second != family)
                return false;
            family = q.second;
        }
    }
    if (family == UINT32_MAX)
        return false;
    std::lock_guard<std::mutex> lk(d->resLock);
    for (auto& t : d->textSlots)
        if (t.family == family)
            return true;
    return AddTextSlotLocked(d, family);
}

// Returns null on success, else the reason; leaves partial objects in p for FreeTextPage.
const char* CreateTextImage(Dev* d, const Img& img, TextPage& p)
{
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = img.flags;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = img.format;
    ci.extent = {textpage::kPageW * p.k, p.h * p.k, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = p.usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d->CreateImage(d->device, &ci, nullptr, &p.hd) != VK_SUCCESS || !p.hd) {
        p.hd = VK_NULL_HANDLE;
        return "HD text image creation failed";
    }
    VkMemoryRequirements req{};
    d->GetImageMemoryRequirements(d->device, p.hd, &req);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize off = 0;
    {
        std::lock_guard<std::mutex> lk(d->resLock);
        if (const char* why = PoolAlloc(d, req, &p.slot, &mem, &off))
            return why;
    }
    if (d->BindImageMemory(d->device, p.hd, mem, off) != VK_SUCCESS)
        return "HD text image bind failed";
    return nullptr;
}

// Requirements of an HD page image the size of the client's text pages, for a pool block made ahead of them.
bool PageRequirements(Dev* d, uint32_t w, uint32_t h, VkMemoryRequirements* req)
{
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    if (d->CreateImage(d->device, &ci, nullptr, &img) != VK_SUCCESS || !img)
        return false;
    d->GetImageMemoryRequirements(d->device, img, req);
    d->DestroyImage(d->device, img, nullptr);
    return true;
}

// Makes the staging ring, the command slot and pool blocks for 128x128 and 128x512 pages before the first page,
// so no page pays for them. Unused blocks go with the idle trim.
void PrewarmText(Dev* d, uint32_t k)
{
    if (!d->setLoaderData || !d->CmdClearColorImage)
        return;
    const int64_t t0 = perf::Now();
    {
        std::lock_guard<std::mutex> lk(d->resLock);
        if (!d->rings[0].map && !d->rings[0].failed)
            RingInit(d, 0);
    }
    ReserveTextSlot(d);
    for (const uint32_t h : {128u, textpage::kMaxPageH}) {
        VkMemoryRequirements req{};
        if (textpage::kPageW * k > d->maxSide || h * k > d->maxSide || !PageRequirements(d, textpage::kPageW * k, h * k, &req))
            continue;
        std::lock_guard<std::mutex> lk(d->resLock);
        PoolSlot slot;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkDeviceSize off = 0;
        if (!PoolAlloc(d, req, &slot, &mem, &off))
            PoolFree(d, slot);
    }
    Log("texswap: text resources ready at %ux in %llu us", k, (unsigned long long)perf::Since(t0));
}


// No GPU work may still use p.
void FreeTextPage(Dev* d, TextPage& p)
{
    RbRelease(d, p.rb);
    if (p.hd)
        d->DestroyImage(d->device, p.hd, nullptr);
    p.hd = VK_NULL_HANDLE;
    if (p.slot.block) {
        std::lock_guard<std::mutex> lk(d->resLock);
        PoolFree(d, p.slot);
    }
}

// Called with d->lock held, when no game image or view uses p any more. Queued writes of p are dropped at the next
// PumpText, which releases their staging.
void UnlistTextLocked(Dev* d, const std::shared_ptr<TextPage>& p)
{
    p->dead.store(true);
    d->textPages.erase(p.get());
    if (p->key) {
        auto it = d->textByContent.find(p->key);
        if (it != d->textByContent.end() && it->second == p.get())
            d->textByContent.erase(it);
        p->key = 0;
    }
    d->textLevelBytes -= std::min(d->textLevelBytes, p->levels.size());
    d->textCount = (uint32_t)d->textPages.size();
}

// Called with d->lock held; p is unlisted. False when it could not be queued for freeing (kept until device close).
bool BuryTextLocked(Dev* d, const std::shared_ptr<TextPage>& p)
{
    try {
        d->textDead.push_back(p);
    } catch (...) {
        return false;
    }
    d->textDeadCount = (uint32_t)d->textDead.size();
    return true;
}

// Called with d->opLock held. Waits, 2 s in all, for layer command buffers writing p; false when one did not finish.
bool WaitTextOps(Dev* d, const TextPage* p)
{
    const ULONGLONG end = GetTickCount64() + 2000;
    bool ok = true;
    for (auto& op : d->ops) {
        bool hit = false;
        for (auto& q : op.pages)
            hit = hit || q.get() == p;
        if (!hit)
            continue;
        const ULONGLONG now = GetTickCount64();
        const uint64_t left = now < end ? (end - now) * 1000000ull : 0;
        if (d->WaitForFences(d->device, 1, &op.fence, VK_TRUE, left) != VK_SUCCESS)
            ok = false;
    }
    PollOps(d);
    return ok;
}

// Called with d->opLock held; p is unlisted and no game image or view uses it.
void FreeDeadText(Dev* d, std::shared_ptr<TextPage>& p)
{
    if (!WaitTextOps(d, p.get())) {
        Log("texswap: a text page write did not finish before its image was freed; kept until the device closes");
        try {
            d->textStuck.push_back(p);
        } catch (...) {
            new (std::nothrow) std::shared_ptr<TextPage>(p);
        }
        return;
    }
    FreeTextPage(d, *p);
    g_tc.freed++;
}

int64_t TextSpent(Dev* d, const LARGE_INTEGER& t0)
{
    const int64_t us = MicrosSince(t0);
    d->textFrameUs += us;
    int64_t prev = g_tc.slowestUs.load(std::memory_order_relaxed);
    while (us > prev && !g_tc.slowestUs.compare_exchange_weak(prev, us)) {
    }
    perf::Max(g_tc.minuteSlowestUs, us > 0 ? (uint64_t)us : 0);
    return us;
}

// Composes p with cfg into a new ring span. False when the rings are full. canPoll: the caller holds no lock, so
// finished layer writes may be retired (without waiting) to free ring space.
bool ComposeWrite(Dev* d, const TextCfg* cfg, const std::shared_ptr<TextPage>& p, TextWrite* w, bool canPoll,
                  textpage::Counts* counts = nullptr, bool quick = false)
{
    const uint32_t used = textpage::UsedLines(p->levels.data(), p->h);
    const VkDeviceSize len = VkDeviceSize(used ? used : 1) * textpage::LineBytes(p->k);
    uint8_t* map = nullptr;
    for (int attempt = 0; attempt < 2 && !map; ++attempt) {
        {
            std::lock_guard<std::mutex> lk(d->resLock);
            if (!RingAlloc(d, len, &w->span))
                map = d->rings[w->span.ring].map;
        }
        if (map || !canPoll || attempt || !d->opLock.try_lock())
            break;
        if (!d->ops.empty())
            PollOps(d);
        d->opLock.unlock();
    }
    if (!map) {
        g_tc.ringFull++;
        return false;
    }
    const textpage::Font* font = cfg ? cfg->font.get() : nullptr;
    const textpage::Glyphs* glyphs = !quick && cfg && cfg->mode == TextGlyphs ? cfg->glyphs.get() : nullptr;
    w->blocks =
        textpage::Compose(p->pal, font, glyphs, p->levels.data(), p->h, p->k, IsBgra8(p->format), map + w->span.off, w->lines, counts);
    FlushSpan(d, w->span);
    w->page = p;
    // Look 0 matches no published look, so the sweep recomposes a quick write.
    w->look = cfg && !quick ? cfg->look : 0;
    return true;
}

enum class TextResult { NotText, Done };

// Null when the game image can show an HD page at k, else why not.
const char* PageUnfit(Dev* d, const Img& img, const Staged& s, uint32_t k)
{
    if (!d->setLoaderData || !d->CmdClearColorImage)
        return "no layer command buffers on this device";
    if (img.viewed)
        return "a view of the image existed before the upload";
    if (s.f != VK_FORMAT_R8G8B8A8_UNORM && s.f != VK_FORMAT_B8G8R8A8_UNORM)
        return "format is not 8-bit UNORM RGBA or BGRA";
    if ((img.usage & ~kPlainUsage) || !(img.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || (img.flags & ~kPlainFlags))
        return "image is not a plain sampled texture";
    if (img.tiling != VK_IMAGE_TILING_OPTIMAL || img.sharing != VK_SHARING_MODE_EXCLUSIVE)
        return "image is not optimal-tiled and exclusive";
    if (textpage::kPageW * k > d->maxSide || s.h * k > d->maxSide)
        return "HD size is over the device's image limit";
    return nullptr;
}

// Where the game's copy reads the staged page, for a GPU first write.
struct StagedSrc {
    VkCommandBuffer cmd;
    VkBuffer buf;
    VkDeviceSize off;
    uint32_t rowTexels;
};

// A page past the frame budget: its HD image is made now and first written on the GPU (nearest upscale of the staged
// page, plus a copy into the readback ring); its levels are decoded and the page sharpened a submit or two later. False
// when the readback ring has no room, so the caller reads the page on the CPU instead.
bool GpuFirst(Dev* d, VkImage dstImage, const Img& img, const Staged& s, const textpage::Font& font, uint32_t k,
              const StagedSrc& src, const char** why)
{
    const VkImageUsageFlags usage = img.usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!ReserveTextSlot(d)) {
        *why = "no layer command buffer for text writes yet";
        return true;
    }
    RingSpan rb;
    {
        std::lock_guard<std::mutex> lk(d->resLock);
        if (!RbAlloc(d, VkDeviceSize(textpage::kPageW) * 4 * s.h, &rb))
            return false;
    }
    std::shared_ptr<TextPage> p;
    try {
        p = std::make_shared<TextPage>();
    } catch (...) {
        RbRelease(d, rb);
        *why = "out of memory";
        return true;
    }
    p->h = s.h;
    p->k = k;
    p->format = s.f;
    p->usage = usage;
    p->rb = rb;
    memcpy(p->pal, font.pal, sizeof p->pal);
    const int64_t phase = perf::Now();
    *why = CreateTextImage(d, img, *p);
    perf::Max(g_tc.imageUs, perf::Since(phase));
    TextWrite w;
    w.page = p;
    w.first = true;
    w.gpu = true;
    w.src = src.buf;
    w.srcOff = src.off;
    w.srcRow = src.rowTexels;
    w.gameCmd = src.cmd;
    w.srcMem = s.memory;
    w.srcStart = s.start;
    w.srcPitch = s.pitch;
    if (!*why) {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(dstImage);
        if (ii == d->imgs.end() || ii->second.viewed || d->textOf.count(dstImage))
            *why = "the image changed while its HD copy was made";
        else
            try {
                d->textQueue.push_back(w);
                try {
                    d->textPages.emplace(p.get(), p);
                    try {
                        d->textOf.emplace(dstImage, p);
                    } catch (...) {
                        d->textPages.erase(p.get());
                        throw;
                    }
                } catch (...) {
                    d->textQueue.pop_back();
                    throw;
                }
            } catch (...) {
                *why = "out of memory";
            }
        if (!*why) {
            p->games = 1;
            p->queued = true;
            d->textCount = (uint32_t)d->textPages.size();
            d->textQueued = (uint32_t)d->textQueue.size();
            d->textGpuQueued++;
        }
    }
    if (*why) {
        FreeTextPage(d, *p);
        return true;
    }
    g_tc.promoted++;
    g_tc.gpuFirst++;
    return true;
}

// A 128-wide upload while text pages are on, or a re-upload of a page shown in HD. Called with no lock held; t_copy is
// free to use. Pages are read rows-first: a texture that is not text costs about 4 KB of reads.
TextResult InspectText(Dev* d, VkImage dstImage, const Img& img, const Staged& s, const std::shared_ptr<TextPage>& existing,
                       const StagedSrc& src)
{
    using namespace textpage;
    const auto cfg = TextSnapshot();
    const bool bgra = IsBgra8(s.f);
    const size_t rowBytes = size_t(kPageW) * 4, bytes = rowBytes * s.h;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    try {
        if (t_copy.size() < bytes)
            t_copy.resize(bytes);
        if (t_levels.size() < size_t(kPageW) * s.h)
            t_levels.resize(size_t(kPageW) * kMaxPageH);
    } catch (...) {
        return TextResult::NotText;
    }

    if (existing) {
        // The client never re-uploads a cached page; this only keeps a stale HD image from showing other text.
        bool same = existing->decoded.load(std::memory_order_acquire) && existing->h == s.h &&
                    safemem::CopyRows(t_copy.data(), s.src, s.h, rowBytes, rowBytes, s.pitch);
        if (same)
            SlowRead(bytes, s.mem.flags);
        for (size_t i = 0; same && i < size_t(kPageW) * s.h; ++i) {
            uint32_t v;
            memcpy(&v, t_copy.data() + i * 4, 4);
            const uint32_t want = existing->pal[existing->levels[i]];
            same = v == (bgra ? SwapRb(want) : want);
        }
        TextSpent(d, t0);
        if (same)
            return TextResult::Done;
        bool kept = false;
        {
            std::lock_guard<std::mutex> lk(d->lock);
            auto ti = d->textOf.find(dstImage);
            if (ti != d->textOf.end() && ti->second == existing) {
                if (img.viewed) {
                    kept = true;
                } else {
                    d->textOf.erase(ti);
                    if (existing->games)
                        existing->games--;
                    if (!existing->games && !existing->views && !existing->dead) {
                        UnlistTextLocked(d, existing);
                        BuryTextLocked(d, existing);
                    }
                }
            }
        }
        if (kept && FirstSighting(Fnv(kFnvOffset, "text-reupload", 13)))
            Log("texswap: a text page was uploaded again after its view; its HD image keeps the earlier text");
        return TextResult::Done;
    }

    if (!cfg || !cfg->font || cfg->mode == TextOff)
        return TextResult::NotText;
    const Font& font = *cfg->font;
    g_tc.seen++;
    const int64_t spent = d->textFrameUs.load(std::memory_order_relaxed);
    // Past the budget the CPU reads only a few probe rows: staging can be uncached BAR memory at tens of MB/s.
    bool gpu = spent >= TextBudgetUs() && cfg->mode != TextCount && !g_cfg.noGpuFirst && d->CmdBlitImage && d->CmdCopyBuffer &&
               d->InvalidateMappedMemoryRanges && src.buf && src.cmd;
    if (!gpu && spent >= kTextFrameCapUs) {
        g_tc.budget++;
        g_tc.vanilla++;
        return TextResult::NotText;
    }
    const uint32_t probe = std::min<uint32_t>(gpu ? 4 : 8, s.h);
    uint8_t* levels = t_levels.data();
    if (!safemem::CopyRows(t_copy.data(), s.src, probe, rowBytes, rowBytes, s.pitch) ||
        (SlowRead(probe * rowBytes, s.mem.flags), !ToLevels(font, t_copy.data(), probe, bgra, levels))) {
        g_tc.notText++;
        TextSpent(d, t0);
        return TextResult::NotText;
    }
    const uint32_t k = cfg->k;
    if (gpu) {
        const char* why = PageUnfit(d, img, s, k);
        if (!why && GpuFirst(d, dstImage, img, s, font, k, src, &why)) {
            if (why) {
                TextNote(why);
                g_tc.vanilla++;
            }
            TextSpent(d, t0);
            return TextResult::Done;
        }
        if (why) {
            TextNote(why);
            g_tc.vanilla++;
            TextSpent(d, t0);
            return TextResult::Done;
        }
        // The readback ring is full: read on the CPU as without the GPU upscale.
        gpu = false;
        if (spent >= kTextFrameCapUs) {
            g_tc.budget++;
            g_tc.vanilla++;
            TextSpent(d, t0);
            return TextResult::Done;
        }
    }
    const bool quick = spent >= TextBudgetUs() && cfg->mode == TextGlyphs;
    if (s.h > probe && (!safemem::CopyRows(t_copy.data() + probe * rowBytes, s.src + probe * s.pitch, s.h - probe, rowBytes, rowBytes,
                                           s.pitch) ||
                        (SlowRead((s.h - probe) * rowBytes, s.mem.flags),
                         !ToLevels(font, t_copy.data() + probe * rowBytes, s.h - probe, bgra, levels + size_t(probe) * kPageW)))) {
        g_tc.notText++;
        TextSpent(d, t0);
        return TextResult::NotText;
    }
    g_tc.text++;
    perf::Max(g_tc.readUs, (uint64_t)MicrosSince(t0));
    const uint32_t used = UsedLines(levels, s.h);
    if (!used) {
        // A blank page looks the same either way.
        g_tc.blank++;
        TextSpent(d, t0);
        return TextResult::Done;
    }
    if (cfg->mode == TextCount) {
        const Counts c = Decode(font, levels, s.h);
        g_tc.glyphs += c.glyphs;
        g_tc.unknown += c.unknown;
        TextSpent(d, t0);
        return TextResult::Done;
    }

    auto vanilla = [&](const char* why) {
        TextNote(why);
        g_tc.vanilla++;
        TextSpent(d, t0);
        return TextResult::Done;
    };
    if (const char* why = PageUnfit(d, img, s, k))
        return vanilla(why);

    const size_t levelBytes = size_t(kPageW) * s.h;
    const VkImageUsageFlags usage = img.usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    uint64_t key = Fnv(kFnvOffset, levels, levelBytes);
    key = Fnv(key, &s.h, 4);
    key = Fnv(key, &k, 4);
    key = Fnv(key, &s.f, 4);
    key = Fnv(key, &usage, 4);
    key = Fnv(key, font.pal, sizeof font.pal);
    bool shared = false;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto it = d->textByContent.find(key);
        auto pi = it != d->textByContent.end() ? d->textPages.find(it->second) : d->textPages.end();
        if (pi != d->textPages.end()) {
            const std::shared_ptr<TextPage>& p = pi->second;
            auto ii = d->imgs.find(dstImage);
            if (!p->dead && p->k == k && p->h == s.h && p->format == s.f && p->usage == usage &&
                memcmp(p->pal, font.pal, sizeof p->pal) == 0 && memcmp(p->levels.data(), levels, levelBytes) == 0 && ii != d->imgs.end() && !ii->second.viewed &&
                !d->textOf.count(dstImage)) {
                try {
                    d->textOf.emplace(dstImage, p);
                    p->games++;
                    shared = true;
                } catch (...) {
                }
            }
        }
    }
    if (shared) {
        g_tc.shared++;
        TextSpent(d, t0);
        return TextResult::Done;
    }

    std::shared_ptr<TextPage> p;
    try {
        p = std::make_shared<TextPage>();
        p->levels.assign(levels, levels + levelBytes);
    } catch (...) {
        return vanilla("out of memory");
    }
    p->h = s.h;
    p->k = k;
    p->format = s.f;
    p->usage = usage;
    memcpy(p->pal, font.pal, sizeof p->pal);
    p->decoded.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(d->lock);
        if (d->textLevelBytes + levelBytes > kTextLevelBytes)
            return vanilla("memory limit for text pages reached");
    }
    // The view made next is redirected to the HD image, so its first write must be able to go out at the next submit.
    int64_t phase = perf::Now();
    if (!ReserveTextSlot(d))
        return vanilla("no layer command buffer for text writes yet");
    perf::Max(g_tc.slotUs, perf::Since(phase));
    TextWrite w;
    w.first = true;
    Counts c;
    phase = perf::Now();
    if (!ComposeWrite(d, cfg.get(), p, &w, true, &c, quick))
        return vanilla("staging ring full");
    perf::Max(g_tc.composeUs, perf::Since(phase));
    phase = perf::Now();
    const char* why = CreateTextImage(d, img, *p);
    perf::Max(g_tc.imageUs, perf::Since(phase));
    if (!why) {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(dstImage);
        if (ii == d->imgs.end() || ii->second.viewed || d->textOf.count(dstImage))
            why = "the image changed while its HD copy was made";
        else
            try {
                d->textQueue.push_back(w);
                try {
                    d->textPages.emplace(p.get(), p);
                    try {
                        d->textOf.emplace(dstImage, p);
                    } catch (...) {
                        d->textPages.erase(p.get());
                        throw;
                    }
                } catch (...) {
                    d->textQueue.pop_back();
                    throw;
                }
            } catch (...) {
                why = "out of memory";
            }
        if (!why) {
            p->games = 1;
            p->queued = true;
            try {
                if (d->textByContent.emplace(key, p.get()).second)
                    p->key = key;
            } catch (...) {
            }
            d->textLevelBytes += levelBytes;
            d->textCount = (uint32_t)d->textPages.size();
            d->textQueued = (uint32_t)d->textQueue.size();
        }
    }
    if (why) {
        ReleaseSpan(d, w.span);
        FreeTextPage(d, *p);
        return vanilla(why);
    }
    g_tc.glyphs += c.glyphs;
    g_tc.unknown += c.unknown;
    g_tc.promoted++;
    if (quick) {
        g_tc.quick++;
        d->textRetry = true;
    }
    TextSpent(d, t0);
    return TextResult::Done;
}

// Runs while the copy is being recorded: wgpu has already filled and flushed the staging buffer,
// and the GPU reads it only at the later vkQueueSubmit.
// *gpu is set when an HD copy is to be recorded right after the game's copy.
void Inspect(Dev* d, VkCommandBuffer cmd, VkBuffer srcBuffer, VkImage dstImage, VkImageLayout layout, uint32_t count,
             const VkBufferImageCopy* r, GpuCopy* gpu)
{
    const bool log = g_cfg.log;
    const bool swap = g_cfg.enabled && (g_regCount.load(std::memory_order_relaxed) > 0 || !g_cfg.promote.empty() || HasStreamPacks());
    const bool known = g_cfg.enabled && (d->promoCount.load(std::memory_order_relaxed) > 0 ||
                                         d->liveCount.load(std::memory_order_relaxed) > 0);
    const bool text = g_cfg.enabled && g_textActive.load(std::memory_order_relaxed);
    const bool textKnown = g_cfg.enabled && d->textCount.load(std::memory_order_relaxed) > 0;
    if (!log && !swap && !known && !text && !textKnown)
        return;
    g_uploads++;

    Img img;
    Buf buf;
    Mem mem;
    std::shared_ptr<Promo> promo;
    std::shared_ptr<Live> live;
    std::shared_ptr<TextPage> textPage;
    bool haveBuf = false, haveMem = false;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(dstImage);
        if (ii == d->imgs.end())
            return;
        img = ii->second;
        img.uploads = ++ii->second.uploads;
        if (known) {
            auto pi = d->promos.find(dstImage);
            if (pi != d->promos.end() && pi->second->active)
                promo = pi->second;
            auto li = d->lives.find(dstImage);
            if (li != d->lives.end())
                live = li->second;
        }
        if (textKnown) {
            auto ti = d->textOf.find(dstImage);
            if (ti != d->textOf.end())
                textPage = ti->second;
        }
        auto bi = d->bufs.find(srcBuffer);
        if (bi != d->bufs.end()) {
            buf = bi->second;
            haveBuf = buf.memory != VK_NULL_HANDLE;
            auto mi = haveBuf ? d->mems.find(buf.memory) : d->mems.end();
            if (mi != d->mems.end()) {
                mem = mi->second;
                haveMem = true;
            }
        }
        if (d->noGraphicsCount.load(std::memory_order_relaxed))
            gpu->noGraphics = d->noGraphicsCmds.count(cmd) != 0;
    }

    const uint32_t w = img.extent.width, h = img.extent.height;
    const VkFormat f = img.format;
    auto fail = [&](const char* why) {
        if (promo)
            PromoUnreadable(d, *promo, dstImage, why, w, h);
        else if (live)
            DropLive(d, dstImage);
        Skip(why, w, h, f, count);
    };
    if (count != 1)
        return fail("more than one region");
    if (img.type != VK_IMAGE_TYPE_2D || img.extent.depth != 1 || img.samples != VK_SAMPLE_COUNT_1_BIT)
        return fail("not a plain 2D image");
    if (img.mips != 1 || img.layers != 1)
        return fail("mipmapped or layered");
    if (r->imageSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || r->imageSubresource.mipLevel != 0 ||
        r->imageSubresource.baseArrayLayer != 0 || r->imageSubresource.layerCount != 1 || r->imageOffset.x != 0 ||
        r->imageOffset.y != 0 || r->imageOffset.z != 0 || r->imageExtent.width != w || r->imageExtent.height != h ||
        r->imageExtent.depth != 1)
        return fail("partial update");
    const uint32_t bpp = BytesPerTexel(f);
    if (!bpp)
        return fail("format not hashed");
    if (!haveBuf || !haveMem || !mem.map)
        return fail("source not host-mapped");

    const uint32_t rowTexels = r->bufferRowLength ? r->bufferRowLength : w;
    if (rowTexels < w)
        return fail("bad row length");
    if (w == 0 || h == 0 || w > 16384 || h > 16384)
        return fail("bad extent");
    const size_t rowBytes = size_t(w) * bpp, pitch = size_t(rowTexels) * bpp;
    const VkDeviceSize span = VkDeviceSize(pitch) * (h - 1) + rowBytes;
    if (r->bufferOffset > buf.size || span > buf.size - r->bufferOffset || buf.offset > mem.size ||
        r->bufferOffset > mem.size - buf.offset)
        return fail("copy outside the buffer");
    const VkDeviceSize start = buf.offset + r->bufferOffset;
    if (start < mem.mapOffset || start - mem.mapOffset > mem.mapSize || span > mem.mapSize - (start - mem.mapOffset))
        return fail("copy outside the mapping");
    uint8_t* src = mem.map + (start - mem.mapOffset);
    if ((promo || live) && bpp != 4)
        return fail("format not hashed");
    const Staged staged{src, pitch, w, h, count, f, mem, buf.memory, start, span};

    if (textPage || (text && !promo && !live && w == textpage::kPageW && h % textpage::kCellH == 0 && h >= textpage::kCellH &&
                     h <= textpage::kMaxPageH && bpp == 4 && (IsRgba8(f) || IsBgra8(f))))
        if (InspectText(d, dstImage, img, staged, textPage, StagedSrc{cmd, srcBuffer, r->bufferOffset, rowTexels}) == TextResult::Done)
            return;

    // Learned prefix states of every exact key of this size, when all of them are known.
    const size_t prefixBytes = PrefixBytes(rowBytes, h);
    Wants wants;
    if (swap && !promo && !live) {
        std::lock_guard<std::mutex> lk(g_regLock);
        CollectWants(w, h, f, prefixBytes, &wants);
    }
    bool& wantExact = wants.exact;
    bool& wantMask = wants.mask;
    if ((wantExact || wantMask) && img.misses >= kMaxMisses)
        wantExact = wantMask = false;
    const bool logThis = !promo && log && img.uploads <= kStreamedAfter && !g_logFull.load(std::memory_order_relaxed) &&
                         w <= kMaxLogSide && h <= kMaxLogSide && rowBytes * h <= kMaxHashBytes && WidthOpen(w);
    if (!promo && log && img.uploads == kStreamedAfter + 1 && FirstSighting(Fnv(kFnvOffset, &dstImage, sizeof(dstImage))))
        Log("texswap: image %p (%ux%u fmt=%d) is uploaded often; no longer hashed for the log", (void*)dstImage, w, h, (int)f);
    if (!logThis && !wantExact && !wantMask && !promo && !live)
        return;

    // Staging can sit in uncached BAR memory: copy it once with wide loads, then hash the cached copy.
    const size_t bytes = rowBytes * h;
    if (bytes > kMaxHashBytes)
        return fail("too large to hash");
    const int64_t t0 = perf::Now();
    try {
        if (t_copy.size() < bytes)
            t_copy.resize(bytes);
    } catch (...) {
        return fail("out of memory");
    }
    auto countMiss = [&] {
        bool last = false;
        {
            std::lock_guard<std::mutex> lk2(d->lock);
            auto ii = d->imgs.find(dstImage);
            last = ii != d->imgs.end() && ++ii->second.misses == kMaxMisses;
        }
        if (last && log)
            Log("texswap: image %p (%ux%u) matched no key %u times; no longer checked", (void*)dstImage, w, h, kMaxMisses);
    };
    // Only exact keys can match and each one's prefix is known: the first rows alone can rule them all out.
    const bool exactOnly = wantExact && !wantMask && !logThis && !promo && !live;
    if (exactOnly && wants.prefixKnown && (wants.prefixCount || wants.streamPrefix)) {
        const uint32_t rows = (uint32_t)(prefixBytes / rowBytes);
        if (safemem::CopyRows(t_copy.data(), src, rows, rowBytes, rowBytes, pitch)) {
            const uint64_t state = Fnv(kFnvOffset, t_copy.data(), prefixBytes);
            bool possible = false;
            for (size_t i = 0; i < wants.prefixCount && !possible; ++i)
                possible = wants.prefixStates[i] == state;
            if (!possible && wants.streamPrefix) {
                std::lock_guard<std::mutex> rl(g_regLock);
                possible = StreamPrefixPossible(w, h, state);
            }
            if (!possible) {
                perf::prefixRejects.fetch_add(1, std::memory_order_relaxed);
                if (FirstSighting(Fnv(kFnvOffset, "prefix", 6)))
                    Log("texswap: an upload of %ux%u was ruled out by its first rows; matches still get the full hash", w, h);
                countMiss();
                return;
            }
        }
    }
    if (!safemem::CopyRows(t_copy.data(), src, h, rowBytes, rowBytes, pitch))
        return fail("staging memory unreadable");
    const int64_t t1 = perf::Now();
    uint64_t exact = 0, mask = 0, prefixState = 0;
    // The mask pass runs here only when a mask key, the log, or a known image needs it; otherwise below, on a match.
    const bool maskNow = bpp == 4 && (wantMask || logThis || promo || live);
    const bool maskDone = maskNow || bpp != 4;
    HashCopy(t_copy.data(), bytes, prefixBytes, maskNow, &exact, &mask, &prefixState);
    const int64_t t2 = perf::Now();
    perf::hashCopy.Add(perf::Us(t0, t1));
    perf::hashFnv.Add(perf::Us(t1, t2));
    const long long us = (long long)perf::Us(t0, t2);

    if (promo)
        return PromotedUpload(d, cmd, dstImage, promo, exact, mask, w, h, f, img, layout, gpu);

    if (logThis)
        LogUpload(w, h, f, exact, mask, pitch, mem.flags, us, (void*)dstImage, img.uploads, bytes, bpp);

    if (live) {
        if (exact == live->exact) {
            // The game uploads the remembered pixels again: keep what the registry asks for.
            std::lock_guard<std::mutex> rl(g_regLock);
            Entry* want = Desired(w, h, f, exact, mask);
            bool follows, later = false;
            {
                std::lock_guard<std::mutex> lk(d->lock);
                follows = !live->failed;
            }
            const uint32_t shown = want && !IsStream(*want) && WriteHit1x(d, *want, staged, us, follows, &later) ? want->id : 0;
            {
                std::lock_guard<std::mutex> lk(d->lock);
                AddRec(d, cmd, live, layout, kRecLayout | kRecShown, shown);
                if (later)
                    ListWaitLocked(d, live, kListArt);
            }
            if (later)
                WantArt(*want, w, h);
            return;
        }
        DropLive(d, dstImage);
        live.reset();
        if (!swap)
            return;
        std::lock_guard<std::mutex> lk(g_regLock);
        CollectWants(w, h, f, prefixBytes, &wants);
    }
    if (!wantExact && !wantMask)
        return;

    std::lock_guard<std::mutex> lk(g_regLock);
    const MatchResult m = MatchLocked(w, h, f, exact, &mask, maskDone, bytes, prefixBytes, prefixState);
    if (!m.matched) {
        countMiss();
        return;
    }
    Entry* hit = m.hit;
    const uint32_t pk = m.promoteScale;
    if (bpp != 4)
        return;
    const uint32_t k = HdScale(pk, hit);
    bool noHd = false;
    if (hit && IsStream(*hit)) {
        // Promoted with the game's pixels; the art follows through Pump once the pack worker has it.
        if (Promote(d, cmd, dstImage, k, nullptr, exact, mask, us, &noHd, layout, gpu, hit))
            WantArt(*hit, w * k, h * k);
        else
            countMiss();
        return;
    }
    if (k >= kMinScale && Promote(d, cmd, dstImage, k, hit, exact, mask, us, &noHd, layout, gpu))
        return;
    // Live writes into the game's image use its tracked layout, which only plain sampled textures keep simple.
    const bool plain = !(img.usage & ~kPlainUsage) && img.sharing == VK_SHARING_MODE_EXCLUSIVE && img.tiling == VK_IMAGE_TILING_OPTIMAL;
    if (!plain)
        HdNote("texture cannot change while the game runs:", "image is not a plain optimal-tiled exclusive texture", w, h);
    std::shared_ptr<Live> lv = g_cfg.enabled ? MakeLive(d, dstImage, w, h, f, exact, mask, nullptr, !plain, noHd) : nullptr;
    bool later = false;
    const uint32_t shown = hit && WriteHit1x(d, *hit, staged, us, lv && plain, &later) ? hit->id : 0;
    if (lv) {
        std::lock_guard<std::mutex> lk2(d->lock);
        AddRec(d, cmd, lv, layout, kRecLayout | kRecShown, shown);
        if (later)
            ListWaitLocked(d, lv, kListArt);
    }
    if (later)
        WantArt(*hit, w, h);
}

// ---------------------------------------------------------------- live writes

// Called with d->opLock held.
VkCommandPool PoolFor(Dev* d, uint32_t family)
{
    for (auto& p : d->pools)
        if (p.first == family)
            return p.second;
    VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    ci.queueFamilyIndex = family;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (d->CreateCommandPool(d->device, &ci, nullptr, &pool) != VK_SUCCESS || !pool)
        return VK_NULL_HANDLE;
    try {
        d->pools.emplace_back(family, pool);
    } catch (...) {
        d->DestroyCommandPool(d->device, pool, nullptr);
        return VK_NULL_HANDLE;
    }
    return pool;
}

// Called with d->opLock held, after the op's fence signalled or the device went idle.
void FreeOp(Dev* d, Op& op)
{
    if (op.textSlot < 0) {
        if (op.cmd)
            d->FreeCommandBuffers(d->device, op.pool, 1, &op.cmd);
        if (op.fence)
            d->DestroyFence(d->device, op.fence, nullptr);
    }
    for (auto& s : op.staging)
        FreeStaging(d, s);
    if (!op.spans.empty() || op.textSlot >= 0) {
        std::lock_guard<std::mutex> lk(d->resLock);
        for (auto& s : op.spans)
            RingRelease(d, s);
        if (op.textSlot >= 0 && size_t(op.textSlot) < d->textSlots.size())
            d->textSlots[op.textSlot].busy = false;
    }
    {
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& lv : op.lives)
            if (lv->inflight)
                lv->inflight--;
        for (auto& p : op.pages) {
            if (p->inflight)
                p->inflight--;
            if (p->rb.len && !p->inflight && p->uploaded && !p->dead.load())
                try {
                    d->textReads.push_back(p);
                } catch (...) {
                }
        }
        d->textReadCount = (uint32_t)d->textReads.size();
    }
    op = Op{};
}

// Called with d->opLock held.
void PollOps(Dev* d)
{
    for (size_t i = 0; i < d->ops.size();) {
        const VkResult r = d->GetFenceStatus(d->device, d->ops[i].fence);
        if (r == VK_NOT_READY) {
            ++i;
            continue;
        }
        FreeOp(d, d->ops[i]);
        d->ops.erase(d->ops.begin() + i);
    }
    d->opsInFlight = (uint32_t)d->ops.size();
}

// Called with d->opLock held. Waits, 2 s in all, for queued layer writes touching a live image the predicate picks.
// False when one did not finish.
template <typename Touches>
bool WaitOpsLocked(Dev* d, Touches touches)
{
    const ULONGLONG end = GetTickCount64() + 2000;
    bool ok = true;
    for (auto& op : d->ops) {
        bool hit = false;
        for (auto& lv : op.lives)
            hit = hit || touches(*lv);
        if (!hit)
            continue;
        const ULONGLONG now = GetTickCount64();
        const uint64_t left = now < end ? (end - now) * 1000000ull : 0;
        if (d->WaitForFences(d->device, 1, &op.fence, VK_TRUE, left) != VK_SUCCESS)
            ok = false;
    }
    PollOps(d);
    return ok;
}

// Called with d->opLock held. An HD image a write may still use is kept until device close.
void Stash(Dev* d, std::shared_ptr<Promo>& p)
{
    try {
        d->stuck.push_back(p);
    } catch (...) {
        // Leaked on purpose: freeing it could pull memory from under the GPU.
        new (std::nothrow) std::shared_ptr<Promo>(p);
    }
    p.reset();
}

// A host-visible TRANSFER_SRC buffer of `bytes`, mapped until it is freed. Returns null on success, else the reason.
const char* MakeOwnStaging(Dev* d, VkDeviceSize bytes, Staging* out, uint8_t** map, bool* coherent)
{
    Staging s;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d->CreateBuffer(d->device, &bi, nullptr, &s.buf) != VK_SUCCESS || !s.buf)
        return "staging buffer creation failed";
    VkMemoryRequirements req{};
    d->GetBufferMemoryRequirements(d->device, s.buf, &req);
    *coherent = true;
    uint32_t type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX) {
        type = MemType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        *coherent = false;
    }
    const char* why = nullptr;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    void* p = nullptr;
    if (type == UINT32_MAX)
        why = "no host-visible memory for a staging buffer";
    else if (d->AllocateMemory(d->device, &ai, nullptr, &s.mem) != VK_SUCCESS || !s.mem)
        why = (s.mem = VK_NULL_HANDLE, "staging memory allocation failed");
    else if (d->BindBufferMemory(d->device, s.buf, s.mem, 0) != VK_SUCCESS)
        why = "staging memory bind failed";
    else if (d->MapMemory(d->device, s.mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p)
        why = "staging memory map failed";
    if (why) {
        FreeStaging(d, s);
        return why;
    }
    *out = s;
    *map = static_cast<uint8_t*>(p);
    return nullptr;
}

// Called with d->opLock held. Gives back what f staged; nothing of it reached the GPU.
void DropFill(Dev* d, Fill& f)
{
    if (f.span.len) {
        std::lock_guard<std::mutex> lk(d->resLock);
        RingRelease(d, f.span);
    }
    FreeStaging(d, f.own);
    f.span = RingSpan{};
    f.own = Staging{};
    f.live->filling = false;
}

// Called with d->lock held. Whether a write into lv can be recorded for this queue now; sets the image to write.
// False with *gaveUp after kMaxLiveWaits passes.
bool WritableLocked(Live& lv, VkQueue queue, VkImage* target, VkImageLayout* layout, bool* gaveUp)
{
    bool wait;
    if (lv.promo) {
        wait = !lv.promo->uploadSubmitted || lv.promo->uploadQueue != queue;
        *target = lv.promo->hd;
        *layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else {
        wait = lv.layout == VK_IMAGE_LAYOUT_UNDEFINED || lv.layout == VK_IMAGE_LAYOUT_PREINITIALIZED || lv.queue != queue;
        *target = lv.game;
        *layout = lv.layout;
    }
    *gaveUp = false;
    if (wait) {
        *gaveUp = ++lv.waits >= kMaxLiveWaits;
        lv.failed = lv.failed || *gaveUp;
    }
    return !wait;
}

// Called with d->lock held. Whether the game image's layout on this queue is known, for a blit from it.
bool GameReadableLocked(Live& lv, VkQueue queue, VkImageLayout* layout, bool* gaveUp)
{
    *layout = lv.layout;
    if (lv.layout != VK_IMAGE_LAYOUT_UNDEFINED && lv.layout != VK_IMAGE_LAYOUT_PREINITIALIZED && lv.queue == queue)
        return true;
    *gaveUp = ++lv.waits >= kMaxLiveWaits;
    lv.failed = lv.failed || *gaveUp;
    return false;
}

// Submits a full ring may wait before a write takes a buffer of its own.
constexpr uint32_t kMaxRingWaits = 8;

// Runs inside the app's vkQueueSubmit, before its batches: the queue is externally synchronised by the app here, and
// every command buffer submitted earlier is ordered before the layer's write. A registry change walks every live image;
// otherwise only those waiting for pack worker art (once it moved) or for a later submit are looked at.
void Pump(Dev* d, VkQueue queue)
{
    std::lock_guard<std::mutex> ol(d->opLock);
    if (!d->ops.empty())
        PollOps(d);
    const uint64_t gen = g_regGen.load(), ready = StreamReadyGen();
    const bool full = d->seenGen.load() != gen || d->retry.load();
    const bool artMoved = d->seenReady.load() != ready;
    if (!full && !(artMoved && d->waitArtCount.load()) && !d->waitSubmitCount.load() && d->fills.empty())
        return;
    d->seenGen = gen;
    d->seenReady = ready;
    d->retry = false;
    if (!d->setLoaderData) {
        if (d->liveCount.load())
            LiveNote("no loader callback for layer command buffers", 0, 0);
        return;
    }
    uint32_t family = UINT32_MAX;
    bool graphics = false;
    std::vector<std::shared_ptr<Live>>& lives = d->pumpLives;
    lives.clear();
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto qi = d->queues.find(queue);
        if (qi != d->queues.end())
            family = qi->second;
        if (family == UINT32_MAX) {
            d->retry = true;
            return;
        }
        graphics = family < d->familyFlags.size() && (d->familyFlags[family] & VK_QUEUE_GRAPHICS_BIT);
        auto take = [&](std::vector<std::shared_ptr<Live>>& v, uint8_t bit, std::atomic<uint32_t>& count) {
            for (auto& lv : v)
                lv->listed &= uint8_t(~bit);
            if (!full)
                lives.insert(lives.end(), v.begin(), v.end());
            v.clear();
            count = 0;
        };
        try {
            if (full) {
                lives.reserve(d->lives.size());
                for (auto& kv : d->lives)
                    lives.push_back(kv.second);
            } else {
                lives.reserve(d->waitSubmit.size() + (artMoved ? d->waitArt.size() : 0));
            }
            take(d->waitSubmit, kListSubmit, d->waitSubmitCount);
            if (full || artMoved)
                take(d->waitArt, kListArt, d->waitArtCount);
        } catch (...) {
            lives.clear();
            d->retry = true;
            return;
        }
    }
    struct Release {
        std::vector<std::shared_ptr<Live>>& v;
        ~Release() { v.clear(); }
    } release{lives};

    // The registry is read under g_regLock; staging, recording and the submit run without it.
    std::vector<uint32_t> wantIds;
    {
        std::unique_lock<std::mutex> rl(g_regLock);
        auto desired = [](const Live& lv) {
            Entry* want = Desired(lv.w, lv.h, lv.format, lv.exact, lv.mask);
            return want && IsStream(*want) && !lv.promo ? nullptr : want;
        };
        for (auto& lv : lives) {
            Entry* want = desired(*lv);
            const uint32_t id = want ? want->id : 0;
            VkImage target = VK_NULL_HANDLE;
            VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
            bool gaveUp = false, writable = false, hd = false, noOrig = false, fromGame = false, note = false;
            uint32_t tw = 0, th = 0;
            std::shared_ptr<const std::vector<uint8_t>> orig;
            {
                std::lock_guard<std::mutex> lk(d->lock);
                auto li = d->lives.find(lv->game);
                if (li == d->lives.end() || li->second != lv || lv->failed || lv->shown == id)
                    continue;
                if (lv->promo && (!lv->promo->active || !lv->promo->hd)) {
                    lv->failed = true;
                    continue;
                }
                hd = lv->promo != nullptr;
                tw = hd ? lv->promo->w : lv->w;
                th = hd ? lv->promo->h : lv->h;
                if (lv->filling)
                    continue;
                orig = lv->orig;
                noOrig = !want && !orig;
                fromGame = noOrig && hd && lv->blitSrc && graphics;
                if (!noOrig || fromGame) {
                    writable = WritableLocked(*lv, queue, &target, &layout, &gaveUp);
                    VkImageLayout gameLayout;
                    if (writable && fromGame)
                        writable = GameReadableLocked(*lv, queue, &gameLayout, &gaveUp);
                    if (!writable && !gaveUp)
                        ListWaitLocked(d, lv, kListSubmit);
                } else if (noOrig && hd && lv->blitSrc) {
                    // The refresh blit needs a graphics queue: wait for a submit to one.
                    ListWaitLocked(d, lv, kListSubmit);
                } else if (!lv->keptArtNoted) {
                    lv->keptArtNoted = note = true;
                }
            }
            if (note)
                HdNote("art removed, texture keeps it as its game pixels were not kept:", "memory limit for remembered textures", lv->w,
                       lv->h);
            if (gaveUp)
                LiveNote(hd ? "the game did not use the HD image's queue" : "the texture's layout stayed unknown on this queue", lv->w, lv->h);
            if (!writable)
                continue;
            Fill f;
            f.live = lv;
            f.id = id;
            f.exact = lv->exact;
            f.tw = tw;
            f.th = th;
            f.hd = hd;
            f.fromGame = fromGame;
            if (fromGame) {
                f.rows = th;
            } else if (want) {
                ArtSrc src;
                const ArtState st = LiveArt(*want, tw, th, &src);
                if (st == ArtState::Waiting) {
                    std::lock_guard<std::mutex> lk(d->lock);
                    ListWaitLocked(d, lv, kListArt);
                    continue;
                }
                if (st == ArtState::Failed) {
                    LiveNote("art could not be scaled to the image", lv->w, lv->h);
                    std::lock_guard<std::mutex> lk(d->lock);
                    lv->failed = true;
                    continue;
                }
                f.px = std::move(src.px);
                f.sw = src.w;
                f.sh = src.h;
                f.art = true;
            } else {
                f.px = std::move(orig);
                f.sw = lv->w;
                f.sh = lv->h;
            }
            try {
                d->fills.push_back(std::move(f));
            } catch (...) {
                d->retry = true;
                continue;
            }
            lv->filling = true;
        }
        try {
            wantIds.reserve(d->fills.size());
            for (Fill& f : d->fills) {
                Entry* want = f.live ? desired(*f.live) : nullptr;
                wantIds.push_back(want ? want->id : 0);
            }
        } catch (...) {
            wantIds.clear();
        }
    }
    if (wantIds.size() != d->fills.size()) {
        d->retry = true;
        return;
    }

    // Stage up to kStreamBytesPerSubmit of rows, oldest fill first; a fill that cannot get ring space holds back the
    // ones after it, so a large write is not starved by small ones.
    size_t budget = kStreamBytesPerSubmit;
    bool ringBlocked = false;
    std::vector<size_t> done;
    for (size_t i = 0; i < d->fills.size(); ++i) {
        Fill& f = d->fills[i];
        Live& lv = *f.live;
        bool alive, keep;
        {
            std::lock_guard<std::mutex> lk(d->lock);
            auto li = d->lives.find(lv.game);
            alive = li != d->lives.end() && li->second == f.live && !lv.failed;
            keep = alive && lv.exact == f.exact && (!lv.promo || (lv.promo->active && lv.promo->hd));
        }
        keep = keep && wantIds[i] == f.id;
        if (!keep) {
            DropFill(d, f);
            if (alive) {
                std::lock_guard<std::mutex> lk(d->lock);
                ListWaitLocked(d, f.live, kListSubmit);
            }
            f.live.reset();
            continue;
        }
        const size_t rowBytes = size_t(f.tw) * 4, bytes = rowBytes * f.th;
        if (!f.span.len && !f.own.buf && !f.fromGame) {
            // A write larger than the ring goes to its own buffer at once.
            const bool fits = AlignUp(bytes, kRingAlign) <= kLiveRingBytes;
            if (fits && ringBlocked)
                continue;
            const char* why = nullptr;
            if (fits) {
                std::lock_guard<std::mutex> lk(d->resLock);
                why = RingCreate(d, d->liveRing, kLiveRingBytes);
                if (!why && RingAllocIn(d->liveRing, AlignUp(bytes, kRingAlign), &f.span)) {
                    f.span.ring = kLiveRing;
                    d->liveRing.live.back().first.ring = kLiveRing;
                }
            }
            if (!f.span.len) {
                if (fits && !why && ++f.ringWaits < kMaxRingWaits) {
                    ringBlocked = true;
                    continue;
                }
                if (const char* own = MakeOwnStaging(d, bytes, &f.own, &f.ownMap, &f.ownCoherent)) {
                    LiveNote(own, lv.w, lv.h);
                    DropFill(d, f);
                    std::lock_guard<std::mutex> lk(d->lock);
                    lv.failed = true;
                    f.live.reset();
                    continue;
                }
            }
        }
        if (f.rows < f.th && budget >= rowBytes) {
            const uint32_t n = uint32_t(std::min<size_t>(f.th - f.rows, budget / rowBytes));
            uint8_t* base = f.span.len ? d->liveRing.map + f.span.off : f.ownMap;
            FillBand(base + size_t(f.rows) * rowBytes, rowBytes, f.tw, f.px->data(), f.sw, f.art && IsBgra8(lv.format), f.rows,
                     f.rows + n);
            f.rows += n;
            budget -= size_t(n) * rowBytes;
        }
        if (f.rows == f.th)
            try {
                done.push_back(i);
            } catch (...) {
            }
    }

    struct Ready {
        size_t fill;
        VkImage target;
        VkImageLayout layout, gameLayout;
    };
    std::vector<Ready> work;
    for (size_t i : done) {
        Fill& f = d->fills[i];
        VkImage target;
        VkImageLayout layout, gameLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bool gaveUp = false, writable;
        if (f.fromGame && !graphics) {
            // A blit is invalid on this queue: the next pass decides again.
            DropFill(d, f);
            std::lock_guard<std::mutex> lk(d->lock);
            ListWaitLocked(d, f.live, kListSubmit);
            f.live.reset();
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(d->lock);
            writable = WritableLocked(*f.live, queue, &target, &layout, &gaveUp);
            if (writable && f.fromGame)
                writable = GameReadableLocked(*f.live, queue, &gameLayout, &gaveUp);
        }
        if (gaveUp) {
            LiveNote(f.hd ? "the game did not use the HD image's queue" : "the texture's layout stayed unknown on this queue", f.live->w,
                     f.live->h);
            DropFill(d, f);
            f.live.reset();
            continue;
        }
        if (!writable)
            continue;
        try {
            work.push_back(Ready{i, target, layout, gameLayout});
        } catch (...) {
        }
    }
    auto prune = [&] {
        d->fills.erase(std::remove_if(d->fills.begin(), d->fills.end(), [](const Fill& f) { return !f.live; }), d->fills.end());
        d->fillCount = (uint32_t)d->fills.size();
    };
    if (work.empty()) {
        prune();
        return;
    }

    Op op;
    op.pool = PoolFor(d, family);
    const char* why = nullptr;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = op.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!op.pool)
        why = "command pool creation failed";
    else if (d->AllocateCommandBuffers(d->device, &ai, &op.cmd) != VK_SUCCESS || !op.cmd)
        why = (op.cmd = VK_NULL_HANDLE, "command buffer allocation failed");
    else if (d->setLoaderData(d->device, op.cmd) != VK_SUCCESS)
        why = "command buffer dispatch setup failed";
    else if (d->CreateFence(d->device, &fi, nullptr, &op.fence) != VK_SUCCESS || !op.fence)
        why = (op.fence = VK_NULL_HANDLE, "fence creation failed");
    else if (d->BeginCommandBuffer(op.cmd, &bi) != VK_SUCCESS)
        why = "command buffer begin failed";
    try {
        op.staging.reserve(work.size());
        op.spans.reserve(work.size());
        op.lives.reserve(work.size());
    } catch (...) {
        why = why ? why : "out of memory";
    }
    if (!why) {
        for (auto& w : work) {
            Fill& f = d->fills[w.fill];
            if (f.fromGame) {
                const Live& lv = *f.live;
                RecordGpuCopy(d, op.cmd, GpuCopy{lv.game, w.target, lv.w, lv.h, f.tw / lv.w, w.gameLayout, false, true});
                continue;
            }
            VkBuffer buf = f.own.buf;
            VkDeviceSize off = 0;
            if (f.span.len) {
                FlushSpan(d, f.span);
                buf = d->liveRing.buf;
                off = f.span.off;
            } else if (!f.ownCoherent || g_cfg.forceNonCoherent) {
                VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
                range.memory = f.own.mem;
                range.size = VK_WHOLE_SIZE;
                d->FlushMappedMemoryRanges(d->device, 1, &range);
            }
            if (f.hd)
                RecordWrite(d, op.cmd, w.target, f.tw, f.th, buf, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, off);
            else
                RecordWrite(d, op.cmd, w.target, f.tw, f.th, buf, w.layout, w.layout, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            VK_ACCESS_MEMORY_WRITE_BIT, off);
        }
        if (d->EndCommandBuffer(op.cmd) != VK_SUCCESS) {
            why = "command buffer end failed";
        } else {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &op.cmd;
            const VkResult sr = d->QueueSubmit(queue, 1, &si, op.fence);
            if (sr != VK_SUCCESS)
                why = "vkQueueSubmit failed";
        }
    }
    if (why) {
        // Nothing reached the queue: the images keep their current look.
        if (op.cmd)
            d->FreeCommandBuffers(d->device, op.pool, 1, &op.cmd);
        if (op.fence)
            d->DestroyFence(d->device, op.fence, nullptr);
        const uint32_t fw = d->fills[work[0].fill].live->w, fh = d->fills[work[0].fill].live->h;
        for (auto& w : work) {
            Fill& f = d->fills[w.fill];
            DropFill(d, f);
            {
                std::lock_guard<std::mutex> lk(d->lock);
                f.live->failed = true;
            }
            f.live.reset();
        }
        prune();
        LiveNote(why, fw, fh);
        return;
    }
    for (auto& w : work) {
        Fill& f = d->fills[w.fill];
        if (f.span.len)
            op.spans.push_back(f.span);
        else if (!f.fromGame)
            op.staging.push_back(f.own);
        op.lives.push_back(f.live);
        f.span = RingSpan{};
        f.own = Staging{};
    }
    {
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& w : work) {
            Fill& f = d->fills[w.fill];
            f.live->shown = f.id;
            f.live->inflight++;
            f.live->waits = 0;
            f.live->filling = false;
        }
    }
    for (auto& w : work) {
        Fill& f = d->fills[w.fill];
        g_liveWrites++;
        if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
            Log("texswap: live change of %p (%ux%u): shows %s%s at %s", (void*)f.live->game, f.live->w, f.live->h,
                f.id ? "id " : "the game's pixels", f.id ? std::to_string(f.id).c_str() : "", f.hd ? "HD" : "the texture's size");
        f.live.reset();
    }
    prune();
    try {
        d->ops.push_back(std::move(op));
    } catch (...) {
        // Cannot track the fence: wait here once rather than free objects the GPU may still use.
        d->WaitForFences(d->device, 1, &op.fence, VK_TRUE, 2000000000ull);
        FreeOp(d, op);
    }
    d->opsInFlight = (uint32_t)d->ops.size();
}

// Clear, copy of the composed lines, and the move to SHADER_READ_ONLY for each write, batched per step. The previous
// contents are discarded; ALL_COMMANDS as first scope orders the write after earlier samples of a rewritten page.
void RecordGpuFirst(Dev* d, VkCommandBuffer cmd, const TextWrite& w, VkImage scratch)
{
    const TextPage& p = *w.page;
    const VkDeviceSize row = VkDeviceSize(textpage::kPageW) * 4;
    VkBufferCopy rows[textpage::kMaxPageH];
    uint32_t n = 0;
    if (w.srcRow == textpage::kPageW) {
        rows[n++] = VkBufferCopy{w.srcOff, p.rb.off, row * p.h};
    } else {
        for (uint32_t y = 0; y < p.h; ++y)
            rows[n++] = VkBufferCopy{w.srcOff + VkDeviceSize(w.srcRow) * 4 * y, p.rb.off + row * y, row};
    }
    d->CmdCopyBuffer(cmd, w.src, d->rb.buf, n, rows);
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = scratch;
    b.subresourceRange = range;
    // The scratch image is reused for every GPU first write of the slot: the previous blit must have read it.
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy r{};
    r.bufferOffset = w.srcOff;
    r.bufferRowLength = w.srcRow;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {textpage::kPageW, p.h, 1};
    d->CmdCopyBufferToImage(cmd, w.src, scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(textpage::kPageW), int32_t(p.h), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {int32_t(textpage::kPageW * p.k), int32_t(p.h * p.k), 1};
    d->CmdBlitImage(cmd, scratch, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.hd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                    VK_FILTER_NEAREST);
}

// scratch: the slot's 1x images (RGBA, BGRA) for GPU first writes.
void RecordTextWrites(Dev* d, VkCommandBuffer cmd, const std::vector<TextWrite>& work, std::vector<VkImageMemoryBarrier>& bars,
                      std::vector<VkBufferImageCopy>& regions, const VkImage scratch[2])
{
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    bars.clear();
    for (const TextWrite& w : work) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = w.page->hd;
        b.subresourceRange = range;
        bars.push_back(b);
    }
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                          (uint32_t)bars.size(), bars.data());
    bool gpu = false;
    for (const TextWrite& w : work) {
        if (w.gpu) {
            gpu = true;
            continue;
        }
        VkClearColorValue clr{};
        for (int c = 0; c < 4; ++c)
            clr.float32[c] = float((w.page->pal[0] >> (8 * c)) & 0xFF) / 255.0f;
        d->CmdClearColorImage(cmd, w.page->hd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clr, 1, &range);
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    if (!g_cfg.textHazard)
        d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    for (const TextWrite& w : work) {
        if (!w.blocks)
            continue;
        const TextPage& p = *w.page;
        const VkDeviceSize block = textpage::LineBytes(p.k);
        regions.clear();
        for (uint32_t i = 0; i < w.blocks; ++i) {
            VkBufferImageCopy r{};
            r.bufferOffset = w.span.off + block * i;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageOffset = {0, int32_t((p.h - textpage::kCellH * (w.lines[i] + 1)) * p.k), 0};
            r.imageExtent = {textpage::kPageW * p.k, textpage::kCellH * p.k, 1};
            regions.push_back(r);
        }
        d->CmdCopyBufferToImage(cmd, d->rings[w.span.ring].buf, p.hd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)regions.size(),
                                regions.data());
    }
    if (gpu) {
        for (const TextWrite& w : work)
            if (w.gpu)
                RecordGpuFirst(d, cmd, w, scratch[IsBgra8(w.page->format) ? 1 : 0]);
        VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, nullptr, 0, nullptr);
    }
    for (auto& b : bars) {
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                          (uint32_t)bars.size(), bars.data());
}

bool TextBusy(Dev* d)
{
    return d->textQueued.load(std::memory_order_relaxed) || d->textDeadCount.load(std::memory_order_relaxed) ||
           d->textReadCount.load(std::memory_order_relaxed) ||
           d->textRetry.load(std::memory_order_relaxed) ||
           (d->textCount.load(std::memory_order_relaxed) &&
            d->textSeenLook.load(std::memory_order_relaxed) != g_textLook.load(std::memory_order_relaxed));
}

// Called with d->opLock held. An idle slot of the family, waiting for the oldest layer write when all are busy; -1 when
// the family has none and none can be made.
int AcquireTextSlot(Dev* d, uint32_t family)
{
    for (int round = 0; round < 3; ++round) {
        {
            std::lock_guard<std::mutex> lk(d->resLock);
            uint32_t mine = 0;
            for (size_t i = 0; i < d->textSlots.size(); ++i) {
                TextSlot& t = d->textSlots[i];
                if (t.family != family)
                    continue;
                mine++;
                if (!t.busy && d->ResetFences(d->device, 1, &t.fence) == VK_SUCCESS &&
                    d->ResetCommandPool(d->device, t.pool, 0) == VK_SUCCESS) {
                    t.busy = true;
                    return int(i);
                }
            }
            if (mine < MaxTextSlots() && AddTextSlotLocked(d, family)) {
                TextSlot& t = d->textSlots.back();
                t.busy = true;
                return int(d->textSlots.size() - 1);
            }
            if (!mine)
                return -1;
        }
        // Every slot of the family is in flight from an earlier submit, so this wait is short.
        g_tc.slotWaits++;
        VkFence oldest = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lk(d->resLock);
            for (auto& op : d->ops)
                if (op.textSlot >= 0 && size_t(op.textSlot) < d->textSlots.size() &&
                    d->textSlots[op.textSlot].family == family) {
                    oldest = op.fence;
                    break;
                }
        }
        if (oldest != VK_NULL_HANDLE)
            d->WaitForFences(d->device, 1, &oldest, VK_TRUE, 2000000000ull);
        PollOps(d);
    }
    return -1;
}

// Called with d->lock held. Gives p its decoded levels (lv is taken) and lists it by content; the sweep then sharpens it.
bool StoreLevelsLocked(Dev* d, const std::shared_ptr<TextPage>& p, std::vector<uint8_t>& lv)
{
    using namespace textpage;
    const size_t levelBytes = lv.size();
    if (p->dead.load())
        return false;
    if (d->textLevelBytes + levelBytes > kTextLevelBytes) {
        TextNote("memory limit for text pages reached");
        return false;
    }
    uint64_t key = Fnv(kFnvOffset, lv.data(), levelBytes);
    key = Fnv(key, &p->h, 4);
    key = Fnv(key, &p->k, 4);
    key = Fnv(key, &p->format, 4);
    key = Fnv(key, &p->usage, 4);
    key = Fnv(key, p->pal, sizeof p->pal);
    p->levels.swap(lv);
    d->textLevelBytes += levelBytes;
    try {
        if (d->textByContent.emplace(key, p.get()).second)
            p->key = key;
    } catch (...) {
    }
    p->look = 0;
    p->decoded.store(true, std::memory_order_release);
    return true;
}

// Called with d->opLock held. Decodes a page whose GPU first write finished from the readback ring; a page that is not
// text, blank, or drawn with another font keeps its upscale.
void DecodeRead(Dev* d, const TextCfg* cfg, const std::shared_ptr<TextPage>& p)
{
    using namespace textpage;
    if (p->dead.load() || !p->rb.len) {
        RbRelease(d, p->rb);
        return;
    }
    const textpage::Font* font = cfg ? cfg->font.get() : nullptr;
    const size_t levelBytes = size_t(kPageW) * p->h;
    std::vector<uint8_t> lv;
    bool ok = font && memcmp(font->pal, p->pal, sizeof p->pal) == 0;
    if (ok) {
        try {
            lv.resize(levelBytes);
        } catch (...) {
            ok = false;
        }
    }
    if (ok) {
        RbInvalidate(d, p->rb);
        ok = ToLevels(*font, d->rb.map + p->rb.off, p->h, IsBgra8(p->format), lv.data());
        if (!ok)
            g_tc.notText++;
    }
    RbRelease(d, p->rb);
    const bool blank = ok && !UsedLines(lv.data(), p->h);
    if (blank)
        g_tc.blank++;
    if (!ok || blank)
        return;
    g_tc.text++;
    std::lock_guard<std::mutex> lk(d->lock);
    StoreLevelsLocked(d, p, lv);
}

// Pages one game submit may read back on the CPU, and the time they may take, before the rest are cleared: the reads run
// on the game's thread under d->lock, and staging can be uncached memory.
constexpr uint32_t kMaxRescuesPerSubmit = 32;
constexpr int64_t kRescueBudgetUs = 12000;

struct RescueBudget {
    uint32_t left = kMaxRescuesPerSubmit;
    int64_t spentUs = 0;
};

// Called with d->lock held, before the game's submit of the copy that reads w's staged rows: they are still mapped, since
// an unmap is recorded under d->lock first. Decodes them on the CPU so the page is composed instead of left blank.
void RescueLocked(Dev* d, const TextCfg* cfg, TextWrite& w, RescueBudget& budget)
{
    using namespace textpage;
    if (!budget.left || budget.spentUs >= kRescueBudgetUs)
        return;
    budget.left--;
    const int64_t t0 = perf::Now();
    struct Spent {
        RescueBudget& b;
        int64_t t0;
        ~Spent()
        {
            const int64_t us = perf::Since(t0);
            b.spentUs += us;
            perf::Max(g_tc.rescueUs, us > 0 ? (uint64_t)us : 0);
        }
    } spent{budget, t0};
    const std::shared_ptr<TextPage>& p = w.page;
    const Font* font = cfg ? cfg->font.get() : nullptr;
    if (p->dead.load() || p->decoded.load() || !font || memcmp(font->pal, p->pal, sizeof p->pal) != 0)
        return;
    auto mi = d->mems.find(w.srcMem);
    if (mi == d->mems.end() || !mi->second.map)
        return;
    const Mem& m = mi->second;
    const size_t rowBytes = size_t(kPageW) * 4;
    const VkDeviceSize span = VkDeviceSize(w.srcPitch) * (p->h - 1) + rowBytes;
    if (w.srcStart < m.mapOffset || w.srcStart - m.mapOffset > m.mapSize || span > m.mapSize - (w.srcStart - m.mapOffset))
        return;
    std::vector<uint8_t> rows, lv;
    try {
        rows.resize(rowBytes * p->h);
        lv.resize(size_t(kPageW) * p->h);
    } catch (...) {
        return;
    }
    if (!safemem::CopyRows(rows.data(), m.map + (w.srcStart - m.mapOffset), p->h, rowBytes, rowBytes, w.srcPitch))
        return;
    SlowRead(rows.size(), m.flags);
    if (!ToLevels(*font, rows.data(), p->h, IsBgra8(p->format), lv.data()) || !UsedLines(lv.data(), p->h))
        return;
    if (StoreLevelsLocked(d, p, lv))
        g_tc.gpuSaved++;
}

// Called with d->opLock held. A lost GPU first write whose rows were read on the CPU goes out as a composed first write.
bool Rescued(Dev* d, const TextCfg* cfg, TextWrite& w)
{
    if (!w.page->decoded.load(std::memory_order_acquire))
        return false;
    TextWrite nw;
    if (!ComposeWrite(d, cfg, w.page, &nw, false))
        return false;
    RbRelease(d, w.page->rb);
    nw.first = true;
    w = nw;
    return true;
}

// Called with d->opLock held. A GPU first write that could not be sent and whose rows could not be read: the page is
// cleared to its background and stays blank: the client does not upload a cached page again.
void LoseGpuFirst(Dev* d, TextWrite& w)
{
    w.gpu = false;
    w.blocks = 0;
    RbRelease(d, w.page->rb);
    g_tc.gpuLost++;
    if (FirstSighting(Fnv(kFnvOffset, "gpu-first-lost", 14)))
        Log("texswap: a text page's GPU upscale could not be sent with the game's upload and its rows could not be read; "
            "the page shows blank");
}

// Called with d->lock held. A queued GPU first write reads the game's staging buffer, which is only safe before the
// game's own submit of the command buffer that copies it. cfg: TextSnapshot, taken before d->lock.
void LoseSourcesLocked(Dev* d, VkCommandBuffer cmd, const TextCfg* cfg, RescueBudget& budget)
{
    for (auto& w : d->textQueue)
        if (w.gpu && !w.lost && w.gameCmd == cmd) {
            w.lost = true;
            RescueLocked(d, cfg, w, budget);
            if (d->textGpuQueued.load())
                d->textGpuQueued--;
        }
}

void CountGpuQueuedLocked(Dev* d)
{
    uint32_t n = 0;
    for (auto& w : d->textQueue)
        n += w.gpu && !w.lost;
    d->textGpuQueued = n;
}

// Runs inside the app's vkQueueSubmit, before its batches, like Pump. First uploads of new pages all go out here, since
// the app's batches may sample them; rewrites after a look change share the frame budget and wait when it is spent.
// Assumes the client draws on one queue: with several, a first write could go out on a queue that runs after another
// queue's use of the page.
void PumpText(Dev* d, VkQueue queue)
{
    std::lock_guard<std::mutex> ol(d->opLock);
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    if (!d->ops.empty())
        PollOps(d);
    const auto cfg = TextSnapshot();
    const uint64_t look = cfg ? cfg->look : 0;
    auto overBudget = [&] { return d->textFrameUs.load(std::memory_order_relaxed) + MicrosSince(t0) >= TextBudgetUs(); };
    std::vector<TextWrite> queued, work;
    std::vector<std::shared_ptr<TextPage>> dead, stale, reads;
    uint32_t family = UINT32_MAX;
    bool retry = false;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        reads.swap(d->textReads);
        d->textReadCount = 0;
    }
    size_t decoded = 0;
    for (; decoded < reads.size() && !overBudget(); ++decoded)
        DecodeRead(d, cfg.get(), reads[decoded]);
    if (decoded)
        d->textRetry = true;
    if (decoded < reads.size()) {
        retry = true;
        std::lock_guard<std::mutex> lk(d->lock);
        try {
            d->textReads.insert(d->textReads.end(), reads.begin() + decoded, reads.end());
        } catch (...) {
            for (size_t i = decoded; i < reads.size(); ++i)
                RbRelease(d, reads[i]->rb);
        }
        d->textReadCount = (uint32_t)d->textReads.size();
    }
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto qi = d->queues.find(queue);
        if (qi != d->queues.end())
            family = qi->second;
        dead.swap(d->textDead);
        d->textDeadCount = 0;
        if (family != UINT32_MAX) {
            queued.swap(d->textQueue);
            d->textQueued = 0;
            d->textGpuQueued = 0;
            const bool sweep = d->textSeenLook.load() != look || d->textRetry.load();
            d->textRetry = false;
            if (sweep) {
                try {
                    stale.reserve(d->textPages.size());
                    for (auto& kv : d->textPages)
                        if (kv.second->uploaded && !kv.second->queued && kv.second->look != look &&
                            kv.second->decoded.load(std::memory_order_relaxed))
                            stale.push_back(kv.second);
                } catch (...) {
                    stale.clear();
                    retry = true;
                }
            }
        }
    }
    for (auto& p : dead)
        FreeDeadText(d, p);
    {
        std::lock_guard<std::mutex> lk(d->resLock);
        TrimTextResLocked(d);
    }
    if (family == UINT32_MAX) {
        d->textRetry = true;
        return;
    }
    try {
        work.reserve(queued.size() + std::min<size_t>(stale.size(), kMaxRewritesPerSubmit));
    } catch (...) {
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& w : queued)
            d->textQueue.push_back(w);
        d->textQueued = (uint32_t)d->textQueue.size();
        CountGpuQueuedLocked(d);
        d->textRetry = true;
        return;
    }
    for (auto& w : queued) {
        if (w.page->dead.load()) {
            ReleaseSpan(d, w.span);
            continue;
        }
        if (w.gpu) {
            if (w.lost && !Rescued(d, cfg.get(), w))
                LoseGpuFirst(d, w);
            work.push_back(w);
            continue;
        }
        // A first write composed with an older look goes out as it is when there is no time or room to redo it; the
        // sweep rewrites the page later.
        if (w.look != look) {
            TextWrite nw;
            if (!overBudget() && ComposeWrite(d, cfg.get(), w.page, &nw, false)) {
                ReleaseSpan(d, w.span);
                nw.first = true;
                w = nw;
            } else {
                g_tc.deferred++;
                retry = true;
            }
        }
        work.push_back(w);
    }
    const size_t firsts = work.size();
    size_t done = 0;
    for (auto& p : stale) {
        if (work.size() - firsts == kMaxRewritesPerSubmit || overBudget()) {
            g_tc.deferred += stale.size() - done;
            retry = true;
            break;
        }
        done++;
        TextWrite w;
        if (p->dead.load())
            continue;
        if (!ComposeWrite(d, cfg.get(), p, &w, false)) {
            retry = true;
            break;
        }
        work.push_back(w);
    }
    auto finish = [&] {
        const int64_t us = MicrosSince(t0);
        d->textFrameUs += us;
        perf::Max(g_tc.pumpUs, us > 0 ? (uint64_t)us : 0);
        if (retry)
            d->textRetry = true;
        else
            d->textSeenLook = look;
    };
    if (work.empty()) {
        finish();
        return;
    }

    Op op;
    const char* why = nullptr;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    std::vector<VkImageMemoryBarrier> bars;
    std::vector<VkBufferImageCopy> regions;
    try {
        bars.reserve(work.size());
        regions.reserve(textpage::kMaxLines);
        op.spans.reserve(work.size());
        op.pages.reserve(work.size());
    } catch (...) {
        why = "out of memory";
    }
    if (!why) {
        op.textSlot = AcquireTextSlot(d, family);
        if (op.textSlot < 0) {
            why = "no layer command buffer for text writes";
        } else {
            std::lock_guard<std::mutex> lk(d->resLock);
            const TextSlot& t = d->textSlots[op.textSlot];
            op.pool = t.pool;
            op.cmd = t.cmd;
            op.fence = t.fence;
        }
    }
    VkImage scratch[2]{};
    if (!why) {
        std::lock_guard<std::mutex> lk(d->resLock);
        TextSlot& t = d->textSlots[op.textSlot];
        for (size_t i = 0; i < firsts; ++i)
            if (work[i].gpu && !EnsureScratch(d, t, work[i].page->format))
                work[i].lost = true;
        scratch[0] = t.scratch[0];
        scratch[1] = t.scratch[1];
    }
    RescueBudget budget;
    for (size_t i = 0; i < firsts; ++i)
        if (work[i].gpu && work[i].lost) {
            {
                std::lock_guard<std::mutex> lk(d->lock);
                RescueLocked(d, cfg.get(), work[i], budget);
            }
            if (!Rescued(d, cfg.get(), work[i]))
                LoseGpuFirst(d, work[i]);
        }
    if (!why && d->BeginCommandBuffer(op.cmd, &bi) != VK_SUCCESS)
        why = "command buffer begin failed";
    if (!why) {
        RecordTextWrites(d, op.cmd, work, bars, regions, scratch);
        if (d->EndCommandBuffer(op.cmd) != VK_SUCCESS) {
            why = "command buffer end failed";
        } else {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &op.cmd;
            if (d->QueueSubmit(queue, 1, &si, op.fence) != VK_SUCCESS)
                why = "vkQueueSubmit failed";
        }
    }
    if (why) {
        if (op.textSlot >= 0) {
            std::lock_guard<std::mutex> lk(d->resLock);
            d->textSlots[op.textSlot].busy = false;
        }
        // First uploads stay queued: the pages exist and must be written before they are sampled.
        {
            std::lock_guard<std::mutex> lk(d->lock);
            for (size_t i = 0; i < firsts; ++i)
                try {
                    d->textQueue.push_back(work[i]);
                } catch (...) {
                }
            d->textQueued = (uint32_t)d->textQueue.size();
            CountGpuQueuedLocked(d);
        }
        for (size_t i = firsts; i < work.size(); ++i)
            ReleaseSpan(d, work[i].span);
        retry = true;
        finish();
        TextNote(why);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& w : work) {
            w.page->inflight++;
            w.page->look = w.look;
            if (w.first) {
                w.page->uploaded = true;
                w.page->queued = false;
            }
            op.spans.push_back(w.span);
            op.pages.push_back(w.page);
        }
    }
    g_tc.rewrites += work.size() - firsts;
    try {
        d->ops.push_back(std::move(op));
    } catch (...) {
        d->WaitForFences(d->device, 1, &op.fence, VK_TRUE, 2000000000ull);
        FreeOp(d, op);
    }
    d->opsInFlight = (uint32_t)d->ops.size();
    finish();
}


// Called with d->lock held. Applies what a submitted command buffer did to live images.
void ApplyRecs(Dev* d, VkQueue queue, VkCommandBuffer cmd)
{
    auto it = d->recs.find(cmd);
    if (it == d->recs.end())
        return;
    for (const Rec& r : it->second) {
        Live& lv = *r.live;
        if ((r.what & kRecHdUpload) && lv.promo) {
            lv.promo->uploadSubmitted = true;
            lv.promo->uploadQueue = queue;
        }
        if (r.what & kRecLayout) {
            lv.layout = r.layout;
            lv.queue = queue;
        }
        // A write Pump queued before this batch may be overwritten by it; the next submit reconciles.
        if ((r.what & kRecShown) && lv.shown != r.shown) {
            lv.shown = r.shown;
            ListWaitLocked(d, r.live, kListSubmit);
        }
    }
}

bool LiveBusy(Dev* d)
{
    return d->opsInFlight.load(std::memory_order_relaxed) || d->fillCount.load(std::memory_order_relaxed) ||
           (d->liveCount.load(std::memory_order_relaxed) &&
            (d->seenGen.load(std::memory_order_relaxed) != g_regGen.load(std::memory_order_relaxed) ||
             d->retry.load(std::memory_order_relaxed) || d->waitSubmitCount.load(std::memory_order_relaxed) ||
             (d->waitArtCount.load(std::memory_order_relaxed) && d->seenReady.load(std::memory_order_relaxed) != StreamReadyGen())));
}

// ---------------------------------------------------------------- late search

bool LateBusy(Dev* d)
{
    return d->lateBusy.load(std::memory_order_relaxed) ||
           (d->lateImages.load(std::memory_order_relaxed) &&
            d->lateGen.load(std::memory_order_relaxed) != g_regGen.load(std::memory_order_relaxed));
}

// A host-visible TRANSFER_DST buffer of `bytes`, cached memory first, mapped until it is freed. Null on success, else why not.
const char* MakeReadback(Dev* d, VkDeviceSize bytes, Staging* out, uint8_t** map, bool* coherent)
{
    Staging s;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d->CreateBuffer(d->device, &bi, nullptr, &s.buf) != VK_SUCCESS || !s.buf)
        return "read-back buffer creation failed";
    VkMemoryRequirements req{};
    d->GetBufferMemoryRequirements(d->device, s.buf, &req);
    constexpr VkMemoryPropertyFlags kHv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, kHc = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    kCached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    uint32_t type = UINT32_MAX;
    for (VkMemoryPropertyFlags want : {kHv | kCached | kHc, kHv | kCached, kHv | kHc})
        if (type == UINT32_MAX)
            type = MemType(d, req.memoryTypeBits, want);
    const char* why = nullptr;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    void* p = nullptr;
    if (type == UINT32_MAX)
        why = "no host-visible memory for a read-back buffer";
    else if (d->AllocateMemory(d->device, &ai, nullptr, &s.mem) != VK_SUCCESS || !s.mem)
        why = (s.mem = VK_NULL_HANDLE, "read-back memory allocation failed");
    else if (d->BindBufferMemory(d->device, s.buf, s.mem, 0) != VK_SUCCESS)
        why = "read-back memory bind failed";
    else if (d->MapMemory(d->device, s.mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p)
        why = "read-back memory map failed";
    if (why) {
        FreeStaging(d, s);
        return why;
    }
    *coherent = (d->memProps.memoryTypes[type].propertyFlags & kHc) != 0;
    *out = s;
    *map = static_cast<uint8_t*>(p);
    return nullptr;
}

// Called with d->opLock held, with no read or hash job using the buffer.
void LateDropBuffer(Dev* d)
{
    FreeStaging(d, d->lateBuf);
    d->lateBuf = Staging{};
    d->lateMap = nullptr;
    d->lateBufBytes = 0;
}

void LateNote(const char* why) { HdNote("late swap search skipped a texture:", why, 0, 0); }

// Called with d->opLock held. Images of the sizes of enabled keys that no live image matches yet. An image whose hashes
// were read back since its last upload is listed only when a key matches them.
void LatePlan(Dev* d)
{
    std::vector<Key> keys;
    {
        std::lock_guard<std::mutex> rl(g_regLock);
        LateKeys(&keys);
    }
    std::lock_guard<std::mutex> lk(d->lock);
    keys.erase(std::remove_if(keys.begin(), keys.end(),
                              [&](const Key& k) {
                                  for (auto& kv : d->lives)
                                      if (KeyMatches(k, kv.second->w, kv.second->h, kv.second->format, kv.second->exact, kv.second->mask))
                                          return true;
                                  return false;
                              }),
               keys.end());
    d->lateQueue.clear();
    if (keys.empty())
        return;
    for (auto& kv : d->imgs) {
        const Img& i = kv.second;
        if (!i.late || !i.writes || i.lateReading || d->lives.count(kv.first) || d->promos.count(kv.first) || d->textOf.count(kv.first))
            continue;
        const uint32_t w = i.extent.width, h = i.extent.height;
        const bool known = i.readAt == i.writes;
        bool sized = false, hit = false;
        for (const Key& k : keys)
            if (k.width == w && k.height == h && FormatAccepts(k.format, (uint32_t)i.format)) {
                sized = true;
                hit = hit || (known && KeyMatches(k, w, h, (uint32_t)i.format, i.readExact, i.readMask));
            }
        if (!sized || (known && !hit))
            continue;
        d->lateQueue.push_back(Dev::LateWant{kv.first, i.serial, 0});
        if (d->lateQueue.size() >= 4096)
            break;
    }
}

// Called with d->opLock held, inside the app's vkQueueSubmit before its batches. Copies up to kLateBytesPerPass of queued
// images whose layout on this queue is known into a read-back buffer; each goes back to that layout in the same buffer.
void LateRecord(Dev* d, VkQueue queue)
{
    struct Pick {
        VkImage image;
        uint64_t serial;
        uint32_t w, h, writes;
        VkFormat f;
        VkImageLayout layout;
    };
    std::vector<Pick> picks;
    uint32_t family = UINT32_MAX;
    size_t bytes = 0, bigger = 0;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto qi = d->queues.find(queue);
        if (qi == d->queues.end())
            return;
        family = qi->second;
        for (size_t n = 0; n < d->lateQueue.size();) {
            Dev::LateWant& want = d->lateQueue[n];
            auto ii = d->imgs.find(want.image);
            if (ii == d->imgs.end() || ii->second.serial != want.serial || !ii->second.late || ii->second.lateReading ||
                d->lives.count(want.image) ||
                d->promos.count(want.image) || d->textOf.count(want.image)) {
                d->lateQueue.erase(d->lateQueue.begin() + n);
                continue;
            }
            Img& g = ii->second;
            const size_t b = size_t(g.extent.width) * g.extent.height * 4;
            if (g.layout == VK_IMAGE_LAYOUT_UNDEFINED || g.layout == VK_IMAGE_LAYOUT_PREINITIALIZED || g.queue != queue || g.pending) {
                if (++want.waits >= kMaxLateWaits)
                    d->lateQueue.erase(d->lateQueue.begin() + n);
                else
                    ++n;
                continue;
            }
            if (b > d->lateBufBytes) {
                bigger = std::max(bigger, b);
                ++n;
                continue;
            }
            if (bytes + b > d->lateBufBytes) {
                ++n;
                continue;
            }
            picks.push_back(Pick{want.image, want.serial, g.extent.width, g.extent.height, g.writes, g.format, g.layout});
            g.lateReading = true;
            bytes += b;
            d->lateQueue.erase(d->lateQueue.begin() + n);
        }
    }
    if (picks.empty()) {
        if (bigger) {
            // Made again on the worker at the larger size.
            LateDropBuffer(d);
            d->lateNeedBytes = bigger;
        }
        return;
    }
    auto unmark = [&] {
        std::lock_guard<std::mutex> lk(d->lock);
        for (const Pick& p : picks) {
            auto ii = d->imgs.find(p.image);
            if (ii != d->imgs.end() && ii->second.serial == p.serial)
                ii->second.lateReading = false;
        }
    };
    const char* why = nullptr;
    VkCommandPool pool = PoolFor(d, family);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!pool)
        why = "command pool creation failed";
    else if (d->AllocateCommandBuffers(d->device, &ai, &cmd) != VK_SUCCESS || !cmd)
        why = (cmd = VK_NULL_HANDLE, "command buffer allocation failed");
    else if (d->setLoaderData(d->device, cmd) != VK_SUCCESS)
        why = "command buffer dispatch setup failed";
    else if (d->CreateFence(d->device, &fi, nullptr, &fence) != VK_SUCCESS || !fence)
        why = (fence = VK_NULL_HANDLE, "fence creation failed");
    else if (d->BeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
        why = "command buffer begin failed";
    std::vector<Dev::LateRead> reads;
    std::vector<VkImageMemoryBarrier> to, back;
    if (!why)
        try {
            reads.reserve(picks.size());
            to.reserve(picks.size());
            back.reserve(picks.size());
        } catch (...) {
            why = "out of memory";
        }
    if (!why) {
        VkDeviceSize off = 0;
        for (const Pick& p : picks) {
            reads.push_back(Dev::LateRead{p.image, p.serial, p.w, p.h, p.writes, p.f, off});
            off += VkDeviceSize(p.w) * p.h * 4;
            if (p.layout == VK_IMAGE_LAYOUT_GENERAL || p.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
                continue;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.oldLayout = p.layout;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = p.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            to.push_back(b);
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b.newLayout = p.layout;
            back.push_back(b);
        }
        if (!to.empty())
            d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                                  (uint32_t)to.size(), to.data());
        for (size_t n = 0; n < picks.size(); ++n) {
            const Pick& p = picks[n];
            VkBufferImageCopy region{};
            region.bufferOffset = reads[n].off;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {p.w, p.h, 1};
            const VkImageLayout src = p.layout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            d->CmdCopyImageToBuffer(cmd, p.image, src, d->lateBuf.buf, 1, &region);
        }
        VkBufferMemoryBarrier hb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hb.buffer = d->lateBuf.buf;
        hb.size = VK_WHOLE_SIZE;
        d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0, nullptr);
        if (!back.empty())
            d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                                  (uint32_t)back.size(), back.data());
        if (d->EndCommandBuffer(cmd) != VK_SUCCESS) {
            why = "command buffer end failed";
        } else {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            if (d->QueueSubmit(queue, 1, &si, fence) != VK_SUCCESS)
                why = "vkQueueSubmit failed";
        }
    }
    if (why) {
        // Nothing reached the queue.
        if (cmd)
            d->FreeCommandBuffers(d->device, pool, 1, &cmd);
        if (fence)
            d->DestroyFence(d->device, fence, nullptr);
        LateDropBuffer(d);
        unmark();
        LateNote(why);
        return;
    }
    d->lateReads.swap(reads);
    d->lateCmd = cmd;
    d->latePool = pool;
    d->lateFence = fence;
}

// Hashes a finished read off the game's threads; the read-back buffer stays mapped until done is set.
void LateHash(LateJob* j)
{
    try {
        size_t total = 0;
        for (const LateJob::Span& s : j->spans)
            total += size_t(s.w) * s.h * 4;
        j->px.resize(total);
        size_t at = 0;
        for (LateJob::Span& s : j->spans) {
            const size_t rowBytes = size_t(s.w) * 4, bytes = rowBytes * s.h;
            const int64_t t0 = perf::Now();
            s.ok = safemem::CopyRows(j->px.data() + at, j->map + s.off, s.h, rowBytes, rowBytes, rowBytes);
            if (s.ok) {
                uint64_t prefix = 0;
                HashCopy(j->px.data() + at, bytes, 0, true, &s.exact, &s.mask, &prefix);
            }
            s.us = (long long)perf::Us(t0, perf::Now());
            s.at = at;
            at += bytes;
        }
    } catch (...) {
        j->px.clear();
        for (LateJob::Span& s : j->spans)
            s.ok = false;
    }
    j->done.store(true, std::memory_order_release);
}

// Called with d->opLock held, once the read's fence signalled.
void LateStartHash(Dev* d, bool readOk)
{
    if (readOk && !d->lateCoherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = d->lateBuf.mem;
        range.size = VK_WHOLE_SIZE;
        d->InvalidateMappedMemoryRanges(d->device, 1, &range);
    }
    {
        std::lock_guard<std::mutex> lk(d->lock);
        for (const Dev::LateRead& r : d->lateReads) {
            auto ii = d->imgs.find(r.image);
            if (ii != d->imgs.end() && ii->second.serial == r.serial)
                ii->second.lateReading = false;
        }
    }
    std::shared_ptr<LateJob> j;
    try {
        j = std::make_shared<LateJob>();
        j->map = d->lateMap;
        for (const Dev::LateRead& r : d->lateReads)
            j->spans.push_back(LateJob::Span{r.off, r.w, r.h});
    } catch (...) {
        j.reset();
    }
    if (!j) {
        LateNote("out of memory");
        return;
    }
    if (!readOk) {
        j->done = true;
    } else {
        try {
            std::thread([j] { LateHash(j.get()); }).detach();
        } catch (...) {
            LateHash(j.get());
        }
    }
    d->lateJob = std::move(j);
}

// Called with d->opLock held, after the hash job is done. An image an enabled entry names becomes a live image holding
// the read pixels, and the next Pump writes the art into it.
void LateApply(Dev* d)
{
    LateJob& j = *d->lateJob;
    bool found = false;
    for (size_t n = 0; n < d->lateReads.size() && n < j.spans.size(); ++n) {
        const Dev::LateRead& r = d->lateReads[n];
        const LateJob::Span& s = j.spans[n];
        if (!s.ok)
            continue;
        {
            std::lock_guard<std::mutex> lk(d->lock);
            auto ii = d->imgs.find(r.image);
            if (ii == d->imgs.end() || ii->second.serial != r.serial || ii->second.writes != r.writes || ii->second.pending)
                continue;
            ii->second.readAt = r.writes;
            ii->second.readExact = s.exact;
            ii->second.readMask = s.mask;
        }
        std::lock_guard<std::mutex> rl(g_regLock);
        Entry* want = Desired(r.w, r.h, (uint32_t)r.f, s.exact, s.mask);
        if (!want || IsStream(*want))
            continue;
        std::shared_ptr<Live> lv =
            MakeLive(d, r.image, r.w, r.h, r.f, s.exact, s.mask, nullptr, false, false, false, false, j.px.data() + s.at);
        if (!lv)
            continue;
        bool kept;
        {
            // The image may have been destroyed or uploaded again since the check above; its own hooks drop the live
            // state only once it is listed.
            std::lock_guard<std::mutex> lk(d->lock);
            auto ii = d->imgs.find(r.image);
            auto li = d->lives.find(r.image);
            const bool ours = li != d->lives.end() && li->second == lv;
            kept = ours && ii != d->imgs.end() && ii->second.serial == r.serial && ii->second.writes == r.writes;
            if (kept) {
                lv->layout = ii->second.layout;
                lv->queue = ii->second.queue;
            } else if (ours) {
                DropLiveLocked(d, r.image);
            }
        }
        if (!kept)
            continue;
        found = true;
        NoteLateFound(r.w, r.h, (uint32_t)r.f, *want, (void*)r.image, s.us);
    }
    if (found)
        d->retry = true;
}

// Called with d->opLock held. The read-back buffer is kept for the next pass of the same search.
void LateFree(Dev* d)
{
    if (d->lateCmd)
        d->FreeCommandBuffers(d->device, d->latePool, 1, &d->lateCmd);
    if (d->lateFence)
        d->DestroyFence(d->device, d->lateFence, nullptr);
    d->lateCmd = VK_NULL_HANDLE;
    d->lateFence = VK_NULL_HANDLE;
    d->lateReads.clear();
    d->lateJob.reset();
}

// Called with d->opLock held. True once the read-back buffer exists; until then it is made on a worker.
bool LateBuffer(Dev* d)
{
    if (d->lateBuf.buf)
        return true;
    if (d->lateMake) {
        if (!d->lateMake->done.load(std::memory_order_acquire))
            return false;
        std::shared_ptr<LateMake> m = std::move(d->lateMake);
        if (m->why) {
            LateNote(m->why);
            d->lateQueue.clear();
            return false;
        }
        d->lateBuf = m->buf;
        d->lateMap = m->map;
        d->lateCoherent = m->coherent;
        d->lateBufBytes = m->bytes;
        return true;
    }
    std::shared_ptr<LateMake> m;
    try {
        m = std::make_shared<LateMake>();
    } catch (...) {
        LateNote("out of memory");
        d->lateQueue.clear();
        return false;
    }
    m->bytes = std::max(kLateBytesPerPass, d->lateNeedBytes);
    d->lateNeedBytes = 0;
    try {
        std::thread([d, m] {
            m->why = MakeReadback(d, m->bytes, &m->buf, &m->map, &m->coherent);
            m->done.store(true, std::memory_order_release);
        }).detach();
    } catch (...) {
        m->why = MakeReadback(d, m->bytes, &m->buf, &m->map, &m->coherent);
        m->done = true;
    }
    d->lateMake = std::move(m);
    return false;
}

// Called with d->opLock held. A buffer made after its search ended is freed here.
void LateDropMade(Dev* d)
{
    if (!d->lateMake || !d->lateMake->done.load(std::memory_order_acquire))
        return;
    if (!d->lateMake->why)
        FreeStaging(d, d->lateMake->buf);
    d->lateMake.reset();
}

// Runs inside the app's vkQueueSubmit, before its batches and before this submit's layouts are applied: the layouts the
// read starts from are those the earlier submits left.
void Late(Dev* d, VkQueue queue)
{
    std::lock_guard<std::mutex> ol(d->opLock);
    if (d->lateFence && !d->lateJob) {
        const VkResult fr = d->GetFenceStatus(d->device, d->lateFence);
        if (fr != VK_NOT_READY) {
            LateStartHash(d, fr == VK_SUCCESS);
            if (!d->lateJob)
                LateFree(d);
        }
    }
    if (d->lateJob && d->lateJob->done.load(std::memory_order_acquire)) {
        LateApply(d);
        LateFree(d);
    }
    if (!d->lateFence) {
        const uint64_t gen = g_regGen.load();
        if (d->lateGen.load() != gen) {
            d->lateGen = gen;
            LatePlan(d);
        }
        if (!d->lateQueue.empty() && LateBuffer(d))
            LateRecord(d, queue);
    }
    if (!d->lateFence && d->lateQueue.empty()) {
        if (d->lateBuf.buf)
            LateDropBuffer(d);
        LateDropMade(d);
    }
    d->lateBusy = d->lateFence != VK_NULL_HANDLE || !d->lateQueue.empty() || d->lateMake;
}

// ---------------------------------------------------------------- hooks

VKAPI_ATTR VkResult VKAPI_CALL H_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a,
                                                VkDeviceMemory* out)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->AllocateMemory(device, ai, a, out);
    if (r == VK_SUCCESS) {
        Mem m;
        m.size = ai->allocationSize;
        if (ai->memoryTypeIndex < d->memProps.memoryTypeCount)
            m.flags = d->memProps.memoryTypes[ai->memoryTypeIndex].propertyFlags;
        m.coherent = (m.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        std::lock_guard<std::mutex> lk(d->lock);
        try {
            d->mems[*out] = m;
        } catch (...) {
        }
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL H_FreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* a)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        d->mems.erase(memory);
    }
    d->FreeMemory(device, memory, a);
}

void RecordMap(Dev* d, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void* ptr)
{
    std::lock_guard<std::mutex> lk(d->lock);
    auto it = d->mems.find(memory);
    if (it == d->mems.end())
        return;
    it->second.map = static_cast<uint8_t*>(ptr);
    it->second.mapOffset = offset;
    it->second.mapSize = size == VK_WHOLE_SIZE ? (it->second.size > offset ? it->second.size - offset : 0) : size;
}

void RecordUnmap(Dev* d, VkDeviceMemory memory)
{
    std::lock_guard<std::mutex> lk(d->lock);
    auto it = d->mems.find(memory);
    if (it != d->mems.end()) {
        it->second.map = nullptr;
        it->second.mapOffset = it->second.mapSize = 0;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL H_MapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size,
                                           VkMemoryMapFlags flags, void** data)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->MapMemory(device, memory, offset, size, flags, data);
    if (r == VK_SUCCESS && data && *data)
        RecordMap(d, memory, offset, size, *data);
    return r;
}

template <bool Khr>
VKAPI_ATTR VkResult VKAPI_CALL H_MapMemory2(VkDevice device, const VkMemoryMapInfo* info, void** data)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = (Khr ? d->MapMemory2KHR : d->MapMemory2)(device, info, data);
    if (r == VK_SUCCESS && data && *data && !(info->flags & VK_MEMORY_MAP_PLACED_BIT_EXT))
        RecordMap(d, info->memory, info->offset, info->size, *data);
    return r;
}

VKAPI_ATTR void VKAPI_CALL H_UnmapMemory(VkDevice device, VkDeviceMemory memory)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    RecordUnmap(d, memory);
    d->UnmapMemory(device, memory);
}

template <bool Khr>
VKAPI_ATTR VkResult VKAPI_CALL H_UnmapMemory2(VkDevice device, const VkMemoryUnmapInfo* info)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    RecordUnmap(d, info->memory);
    return (Khr ? d->UnmapMemory2KHR : d->UnmapMemory2)(device, info);
}

// wgpu's upload staging buffers are MAP_WRITE|COPY_SRC, which is TRANSFER_SRC alone in Vulkan. With usage flags 2 in the
// chain ci->usage is ignored, so such buffers are left alone, as are sparse, protected and external-memory buffers.
bool IsStagingInfo(const VkBufferCreateInfo* ci)
{
    if (ci->usage != VK_BUFFER_USAGE_TRANSFER_SRC_BIT || ci->flags != 0)
        return false;
    for (auto* p = static_cast<const VkBaseInStructure*>(ci->pNext); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO ||
            p->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO)
            return false;
    return true;
}

// Drops the uncached host-visible types from a staging buffer's memory type bits. gpu-allocator then cannot take the
// BAR type for its CpuToGpu allocation and falls back to the first HOST_VISIBLE|HOST_COHERENT type left, a cached one.
// counted: a real buffer, not a GetDeviceBufferMemoryRequirements probe.
void SteerUpload(Dev* d, uint32_t* bits, bool counted)
{
    const uint32_t nb = *bits & d->uploadKeep;
    if (nb == *bits || !(nb & d->uploadCached) || ((*bits & d->uploadDl) && !(nb & d->uploadDl)))
        return;
    *bits = nb;
    if (counted)
        d->uploadMoved.fetch_add(1, std::memory_order_relaxed);
}

bool IsStagingBuffer(Dev* d, VkBuffer buffer)
{
    std::lock_guard<std::mutex> lk(d->lock);
    return d->bufs.count(buffer) != 0;
}

VKAPI_ATTR void VKAPI_CALL H_GetBufferMemoryRequirements(VkDevice device, VkBuffer buffer, VkMemoryRequirements* req)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    d->GetBufferMemoryRequirements(device, buffer, req);
    if (d->uploadSteer && req && IsStagingBuffer(d, buffer))
        SteerUpload(d, &req->memoryTypeBits, true);
}

template <bool Khr>
VKAPI_ATTR void VKAPI_CALL H_GetBufferMemoryRequirements2(VkDevice device, const VkBufferMemoryRequirementsInfo2* info,
                                                          VkMemoryRequirements2* req)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    (Khr ? d->GetBufferMemoryRequirements2KHR : d->GetBufferMemoryRequirements2)(device, info, req);
    if (d->uploadSteer && info && req && IsStagingBuffer(d, info->buffer))
        SteerUpload(d, &req->memoryRequirements.memoryTypeBits, true);
}

template <bool Khr>
VKAPI_ATTR void VKAPI_CALL H_GetDeviceBufferMemoryRequirements(VkDevice device, const VkDeviceBufferMemoryRequirements* info,
                                                               VkMemoryRequirements2* req)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    (Khr ? d->GetDeviceBufferMemoryRequirementsKHR : d->GetDeviceBufferMemoryRequirements)(device, info, req);
    if (d->uploadSteer && info && info->pCreateInfo && req && IsStagingInfo(info->pCreateInfo))
        SteerUpload(d, &req->memoryRequirements.memoryTypeBits, false);
}

VKAPI_ATTR VkResult VKAPI_CALL H_CreateBuffer(VkDevice device, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a,
                                              VkBuffer* out)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->CreateBuffer(device, ci, a, out);
    if (r == VK_SUCCESS && IsStagingInfo(ci)) {
        Buf b;
        b.size = ci->size;
        std::lock_guard<std::mutex> lk(d->lock);
        try {
            d->bufs[*out] = b;
        } catch (...) {
        }
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL H_DestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* a)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        d->bufs.erase(buffer);
    }
    d->DestroyBuffer(device, buffer, a);
}

void RecordBind(Dev* d, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
    std::lock_guard<std::mutex> lk(d->lock);
    auto it = d->bufs.find(buffer);
    if (it != d->bufs.end()) {
        it->second.memory = memory;
        it->second.offset = offset;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL H_BindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->BindBufferMemory(device, buffer, memory, offset);
    if (r == VK_SUCCESS)
        RecordBind(d, buffer, memory, offset);
    return r;
}

template <bool Khr>
VKAPI_ATTR VkResult VKAPI_CALL H_BindBufferMemory2(VkDevice device, uint32_t n, const VkBindBufferMemoryInfo* infos)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = (Khr ? d->BindBufferMemory2KHR : d->BindBufferMemory2)(device, n, infos);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n; ++i)
            RecordBind(d, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
    return r;
}

// Whether an image can be found by the late search: a plain sampled RGBA/BGRA texture of one mip and layer that the layer
// can read back and write on the app's queue. Only VkImageFormatListCreateInfo may be chained.
bool LateFits(Dev* d, const VkImageCreateInfo* ci)
{
    if (!g_cfg.late || !LiveWritesRun(d) || !d->CmdCopyImageToBuffer)
        return false;
    if (ci->imageType != VK_IMAGE_TYPE_2D || ci->extent.depth != 1 || ci->mipLevels != 1 || ci->arrayLayers != 1 ||
        ci->samples != VK_SAMPLE_COUNT_1_BIT || ci->tiling != VK_IMAGE_TILING_OPTIMAL || ci->sharingMode != VK_SHARING_MODE_EXCLUSIVE)
        return false;
    if (!(ci->usage & VK_IMAGE_USAGE_SAMPLED_BIT) || !(ci->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || (ci->usage & ~kPlainUsage) ||
        (ci->flags & ~kPlainFlags))
        return false;
    if (!IsRgba8(ci->format) && !IsBgra8(ci->format))
        return false;
    if (ci->extent.width == 0 || ci->extent.height == 0 || ci->extent.width > kMaxSide || ci->extent.height > kMaxSide)
        return false;
    for (auto* p = static_cast<const VkBaseInStructure*>(ci->pNext); p; p = p->pNext)
        if (p->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
            return false;
    return true;
}

VKAPI_ATTR VkResult VKAPI_CALL H_CreateImage(VkDevice device, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a,
                                             VkImage* out)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    const bool late = ci && LateFits(d, ci);
    VkImageCreateInfo lci;
    if (late && !(ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        // The client's textures are COPY_DST|TEXTURE_BINDING only; reading one back for the late search needs a copy source.
        lci = *ci;
        lci.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    VkResult r = d->CreateImage(device, late && !(ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ? &lci : ci, a, out);
    if (r == VK_SUCCESS && (ci->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        Img i;
        i.late = late;
        i.format = ci->format;
        i.type = ci->imageType;
        i.extent = ci->extent;
        i.mips = ci->mipLevels;
        i.layers = ci->arrayLayers;
        i.samples = ci->samples;
        i.usage = ci->usage;
        i.flags = ci->flags;
        i.tiling = ci->tiling;
        i.sharing = ci->sharingMode;
        std::lock_guard<std::mutex> lk(d->lock);
        i.serial = ++d->imgSerial;
        try {
            d->imgs[*out] = i;
            if (late)
                d->lateImages++;
        } catch (...) {
        }
    }
    return r;
}

bool LayerWritesPossible(Dev* d)
{
    return d->liveCount.load() || d->promoCount.load() || d->opsInFlight.load() || d->textCount.load();
}

// Frees a page no game image or view uses any more; without opLock it is left for the next PumpText.
void DropText(Dev* d, std::shared_ptr<TextPage>& p, bool haveOpLock)
{
    if (haveOpLock) {
        FreeDeadText(d, p);
        return;
    }
    std::lock_guard<std::mutex> lk(d->lock);
    BuryTextLocked(d, p);
}

VKAPI_ATTR void VKAPI_CALL H_DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* a)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    // Held through the removal so Pump cannot queue a write for the image in between.
    std::unique_lock<std::mutex> ol(d->opLock, std::defer_lock);
    if (image && LayerWritesPossible(d))
        ol.lock();
    bool settled = true;
    if (ol.owns_lock() && !d->ops.empty())
        settled = WaitOpsLocked(d, [&](const Live& lv) { return lv.game == image; });
    std::shared_ptr<Promo> done;
    std::shared_ptr<TextPage> deadText;
    bool lateRead = false;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto gi = d->imgs.find(image);
        if (gi != d->imgs.end()) {
            if (gi->second.late)
                d->lateImages--;
            lateRead = gi->second.lateReading;
            d->imgs.erase(gi);
        }
        DropLiveLocked(d, image);
        auto ti = d->textOf.find(image);
        if (ti != d->textOf.end()) {
            std::shared_ptr<TextPage> tp = ti->second;
            d->textOf.erase(ti);
            if (tp->games)
                tp->games--;
            if (!tp->games && !tp->views && !tp->dead) {
                UnlistTextLocked(d, tp);
                deadText = tp;
            }
        }
        auto pi = d->promos.find(image);
        if (pi != d->promos.end()) {
            pi->second->gameAlive = false;
            if (pi->second->views == 0)
                done = pi->second;
            d->promos.erase(pi);
            d->promoCount = (uint32_t)d->promos.size();
        }
    }
    // A late read is recorded and submitted under opLock: once it is held, the read is in lateReads or finished.
    if (lateRead) {
        if (!ol.owns_lock())
            ol.lock();
        for (const auto& r : d->lateReads)
            if (r.image == image && d->lateFence) {
                if (d->WaitForFences(d->device, 1, &d->lateFence, VK_TRUE, 2000000000ull) != VK_SUCCESS)
                    Log("texswap: a texture read back for a late swap was destroyed before the read finished");
                break;
            }
    }
    if (!settled) {
        Log("texswap: a live texture write did not finish before its image was destroyed");
        if (done)
            Stash(d, done);
    }
    d->DestroyImage(device, image, a);
    // The app destroys an image only after its last use, so the HD copy recorded with its upload has run.
    if (done) {
        FreePromo(d, *done);
        g_hdFreed++;
    }
    if (deadText)
        DropText(d, deadText, ol.owns_lock());
}

// Null when a view of a promoted image can be built on an HD image of this format and usage as is.
const char* ViewMismatch(VkFormat format, VkImageUsageFlags usage, const VkImageViewCreateInfo* ci)
{
    if (ci->flags != 0 || ci->viewType != VK_IMAGE_VIEW_TYPE_2D || ci->format != format)
        return "view type, format or flags differ";
    const VkImageSubresourceRange& r = ci->subresourceRange;
    if (r.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || r.baseMipLevel != 0 || r.baseArrayLayer != 0 ||
        (r.levelCount != 1 && r.levelCount != VK_REMAINING_MIP_LEVELS) ||
        (r.layerCount != 1 && r.layerCount != VK_REMAINING_ARRAY_LAYERS))
        return "view range is not mip 0, layer 0";
    for (auto* s = static_cast<const VkBaseInStructure*>(ci->pNext); s; s = s->pNext) {
        if (s->sType != VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO)
            return "view has an extension the layer does not know";
        if (reinterpret_cast<const VkImageViewUsageCreateInfo*>(s)->usage & ~usage)
            return "view usage is not on the HD image";
    }
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL H_CreateImageView(VkDevice device, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a,
                                                 VkImageView* out)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    std::shared_ptr<Promo> p;
    std::shared_ptr<TextPage> tp;
    if (ci && out) {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(ci->image);
        if (ii != d->imgs.end()) {
            ii->second.viewed = true;
            auto pi = d->promos.find(ci->image);
            if (pi != d->promos.end() && pi->second->active)
                p = pi->second;
            auto ti = d->textOf.find(ci->image);
            if (ti != d->textOf.end() && !ti->second->dead)
                tp = ti->second;
        }
    }
    if (tp) {
        const char* why = ViewMismatch(tp->format, tp->usage, ci);
        if (!why) {
            VkImageViewCreateInfo hci = *ci;
            hci.image = tp->hd;
            VkResult r = d->CreateImageView(device, &hci, a, out);
            if (r == VK_SUCCESS) {
                std::lock_guard<std::mutex> lk(d->lock);
                try {
                    d->textViews.emplace(*out, tp);
                    tp->views++;
                    return r;
                } catch (...) {
                }
            }
            if (r == VK_SUCCESS)
                d->DestroyImageView(device, *out, a);
            *out = VK_NULL_HANDLE;
            why = r == VK_SUCCESS ? "out of memory" : "vkCreateImageView on the HD text image failed";
        }
        TextNote(why);
        return d->CreateImageView(device, ci, a, out);
    }
    if (!p)
        return d->CreateImageView(device, ci, a, out);

    const char* why = ViewMismatch(p->format, p->usage, ci);
    if (!why) {
        VkImageViewCreateInfo hci = *ci;
        hci.image = p->hd;
        VkResult r = d->CreateImageView(device, &hci, a, out);
        if (r == VK_SUCCESS) {
            bool tracked = false, first = false;
            {
                std::lock_guard<std::mutex> lk(d->lock);
                try {
                    d->hdViews[*out] = p;
                    tracked = true;
                    first = !p->viewBuilt;
                    p->views++;
                    p->viewBuilt = true;
                } catch (...) {
                }
            }
            if (tracked) {
                if (first)
                    Log("texswap: view of image %p built on its %ux%u HD image %p ('%s')", (void*)ci->image, p->w, p->h,
                        (void*)p->hd, p->name.c_str());
                return r;
            }
            d->DestroyImageView(device, *out, a);
            *out = VK_NULL_HANDLE;
            why = "out of memory";
        } else {
            why = "vkCreateImageView on the HD image failed";
        }
    }
    bool dropped = false;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        if (!p->viewBuilt) {
            dropped = p->active;
            p->active = false;
            DropLiveLocked(d, ci->image);
        }
    }
    HdNote(dropped ? "HD promotion dropped, texture stays vanilla:" : "one view of an HD texture shows the vanilla image:", why,
           p->w / p->k, p->h / p->k);
    return d->CreateImageView(device, ci, a, out);
}

VKAPI_ATTR void VKAPI_CALL H_DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* a)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    std::unique_lock<std::mutex> ol(d->opLock, std::defer_lock);
    if (view && LayerWritesPossible(d))
        ol.lock();
    std::shared_ptr<Promo> done;
    std::shared_ptr<TextPage> deadText;
    if (view) {
        std::lock_guard<std::mutex> lk(d->lock);
        auto vi = d->hdViews.find(view);
        if (vi != d->hdViews.end()) {
            Promo& p = *vi->second;
            if (p.views)
                p.views--;
            if (!p.gameAlive && p.views == 0)
                done = vi->second;
            d->hdViews.erase(vi);
        }
        auto tv = d->textViews.find(view);
        if (tv != d->textViews.end()) {
            std::shared_ptr<TextPage> tp = tv->second;
            d->textViews.erase(tv);
            if (tp->views)
                tp->views--;
            if (!tp->games && !tp->views && !tp->dead) {
                UnlistTextLocked(d, tp);
                deadText = tp;
            }
        }
    }
    if (done && ol.owns_lock() && !d->ops.empty() &&
        !WaitOpsLocked(d, [&](const Live& lv) { return lv.promo.get() == done.get(); })) {
        Log("texswap: a live texture write did not finish before its HD image was freed");
        Stash(d, done);
    }
    d->DestroyImageView(device, view, a);
    if (done) {
        FreePromo(d, *done);
        g_hdFreed++;
    }
    if (deadText)
        DropText(d, deadText, ol.owns_lock());
}

VKAPI_ATTR VkResult VKAPI_CALL H_CreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* ci, const VkAllocationCallbacks* a,
                                                   VkCommandPool* out)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult r = d->CreateCommandPool(device, ci, a, out);
    if (r == VK_SUCCESS && ci && out && *out) {
        const uint32_t family = ci->queueFamilyIndex;
        const bool graphics =
            family < d->familyFlags.size() && (d->familyFlags[family] & VK_QUEUE_GRAPHICS_BIT) && !TestNoGraphicsPools();
        std::lock_guard<std::mutex> lk(d->lock);
        try {
            d->appPools[*out] = graphics;
        } catch (...) {
        }
    }
    return r;
}

void DropLateRecs(Dev* d, VkCommandBuffer cmd);

// Called with d->lock held. A reset or destroyed pool takes its command buffers' recordings with it.
void DropPoolRecs(Dev* d, VkCommandPool pool, bool destroyed)
{
    auto pi = d->poolCmds.find(pool);
    if (pi == d->poolCmds.end())
        return;
    if (d->lateRecCount.load(std::memory_order_relaxed) || d->recCount.load(std::memory_order_relaxed)) {
        for (VkCommandBuffer c : pi->second) {
            DropLateRecs(d, c);
            d->recs.erase(c);
        }
        d->recCount = (uint32_t)d->recs.size();
    }
    if (destroyed)
        d->poolCmds.erase(pi);
}

VKAPI_ATTR VkResult VKAPI_CALL H_ResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult r = d->ResetCommandPool(device, pool, flags);
    if (r == VK_SUCCESS && pool && g_cfg.enabled) {
        std::lock_guard<std::mutex> lk(d->lock);
        DropPoolRecs(d, pool, false);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL H_DestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* a)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    if (pool) {
        std::lock_guard<std::mutex> lk(d->lock);
        d->appPools.erase(pool);
        // The pool frees its command buffers without vkFreeCommandBuffers.
        DropPoolRecs(d, pool, true);
        if (d->noGraphicsCount.load(std::memory_order_relaxed)) {
            for (auto it = d->noGraphicsCmds.begin(); it != d->noGraphicsCmds.end();)
                it = it->second == pool ? d->noGraphicsCmds.erase(it) : std::next(it);
            d->noGraphicsCount = (uint32_t)d->noGraphicsCmds.size();
        }
    }
    d->DestroyCommandPool(device, pool, a);
}

VKAPI_ATTR VkResult VKAPI_CALL H_AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult r = d->AllocateCommandBuffers(device, ai, out);
    if (r != VK_SUCCESS || !ai || !out)
        return r;
    bool lost = false;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        if (g_cfg.enabled)
            try {
                auto& v = d->poolCmds[ai->commandPool];
                v.insert(v.end(), out, out + ai->commandBufferCount);
            } catch (...) {
                // Records of an unlisted buffer stay until it is begun again: its images wait, nothing is misread.
            }
        auto pi = d->appPools.find(ai->commandPool);
        if (pi != d->appPools.end() && pi->second)
            return r;
        // A pool the map does not hold counts as one without graphics.
        try {
            if (TestCmdMapFail())
                throw std::bad_alloc();
            for (uint32_t i = 0; i < ai->commandBufferCount; ++i)
                d->noGraphicsCmds[out[i]] = ai->commandPool;
        } catch (...) {
            // An unrecorded command buffer could be on any queue: no GPU copies from here on.
            lost = d->blitFormats.exchange(0, std::memory_order_relaxed) != 0;
        }
        d->noGraphicsCount = (uint32_t)d->noGraphicsCmds.size();
    }
    if (lost)
        NoteCopyPath("a command buffer could not be tracked");
    return r;
}


VKAPI_ATTR void VKAPI_CALL H_FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t n, const VkCommandBuffer* cmds)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    if (n && cmds && d->noGraphicsCount.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lk(d->lock);
        for (uint32_t i = 0; i < n; ++i)
            d->noGraphicsCmds.erase(cmds[i]);
        d->noGraphicsCount = (uint32_t)d->noGraphicsCmds.size();
    }
    if (n && cmds && g_cfg.enabled) {
        std::lock_guard<std::mutex> lk(d->lock);
        auto pi = d->poolCmds.find(pool);
        for (uint32_t i = 0; i < n; ++i) {
            if (pi != d->poolCmds.end()) {
                auto& v = pi->second;
                auto c = std::find(v.begin(), v.end(), cmds[i]);
                if (c != v.end()) {
                    *c = v.back();
                    v.pop_back();
                }
            }
            DropLateRecs(d, cmds[i]);
        }
    }
    d->FreeCommandBuffers(device, pool, n, cmds);
}

void NoteLateCopy(Dev* d, VkCommandBuffer cmd, VkImage image, VkImageLayout layout);

VKAPI_ATTR void VKAPI_CALL H_CmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout layout,
                                                  uint32_t n, const VkBufferImageCopy* regions)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return;
    GpuCopy gpu;
    if (n && regions)
        try {
            Inspect(d, cmd, src, dst, layout, n, regions, &gpu);
        } catch (...) {
        }
    d->CmdCopyBufferToImage(cmd, src, dst, layout, n, regions);
    if (gpu.hd)
        RecordGpuCopy(d, cmd, gpu);
    try {
        NoteLateCopy(d, cmd, dst, layout);
    } catch (...) {
    }
}

template <bool Khr>
VKAPI_ATTR void VKAPI_CALL H_CmdCopyBufferToImage2(VkCommandBuffer cmd, const VkCopyBufferToImageInfo2* info)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return;
    GpuCopy gpu;
    if (info && info->regionCount && info->pRegions && !info->pRegions[0].pNext) {
        const VkBufferImageCopy2& r2 = info->pRegions[0];
        VkBufferImageCopy r{r2.bufferOffset, r2.bufferRowLength, r2.bufferImageHeight, r2.imageSubresource, r2.imageOffset,
                            r2.imageExtent};
        try {
            Inspect(d, cmd, info->srcBuffer, info->dstImage, info->dstImageLayout, info->regionCount, &r, &gpu);
        } catch (...) {
        }
    }
    (Khr ? d->CmdCopyBufferToImage2KHR : d->CmdCopyBufferToImage2)(cmd, info);
    if (gpu.hd)
        RecordGpuCopy(d, cmd, gpu);
    if (info)
        try {
            NoteLateCopy(d, cmd, info->dstImage, info->dstImageLayout);
        } catch (...) {
        }
}

// Called with d->lock held. Remembers the layout a recorded command buffer leaves a late image in.
bool AddLateRec(Dev* d, VkCommandBuffer cmd, Img& img, VkImage image, VkImageLayout layout, bool copy)
{
    bool ok = true;
    try {
        d->lateRecs[cmd].push_back(Dev::LateRec{image, img.serial, layout, copy, false});
    } catch (...) {
        // Without the record the layout is unknown: the image is not read back until a later upload sets it again.
        img.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        ok = false;
    }
    d->lateRecCount = (uint32_t)d->lateRecs.size();
    return ok;
}

// Called with d->lock held, when a command buffer is begun again or freed. Records never submitted leave their images'
// layouts unknown and their copies no longer pending.
void DropLateRecs(Dev* d, VkCommandBuffer cmd)
{
    auto it = d->lateRecs.find(cmd);
    if (it == d->lateRecs.end())
        return;
    for (const Dev::LateRec& r : it->second) {
        if (r.applied)
            continue;
        auto ii = d->imgs.find(r.image);
        if (ii == d->imgs.end() || ii->second.serial != r.serial)
            continue;
        ii->second.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (r.copy && ii->second.pending)
            ii->second.pending--;
    }
    d->lateRecs.erase(it);
    d->lateRecCount = (uint32_t)d->lateRecs.size();
}

// Layout changes of live and late images at their game-side size, recorded per command buffer and applied at submit.
template <typename GetImage>
void TrackBarriers(Dev* d, VkCommandBuffer cmd, uint32_t n, GetImage get)
{
    const bool lives = d->trackCount.load(std::memory_order_relaxed) != 0;
    const bool late = d->lateImages.load(std::memory_order_relaxed) != 0;
    std::lock_guard<std::mutex> lk(d->lock);
    for (uint32_t i = 0; i < n; ++i) {
        VkImage image;
        VkImageLayout layout;
        get(i, &image, &layout);
        if (lives) {
            auto it = d->lives.find(image);
            if (it != d->lives.end() && it->second->tracked)
                AddRec(d, cmd, it->second, layout, kRecLayout);
        }
        if (late) {
            auto ii = d->imgs.find(image);
            if (ii != d->imgs.end() && ii->second.late)
                AddLateRec(d, cmd, ii->second, image, layout, false);
        }
    }
}

// Called with d->lock held. Applies the layouts a submitted command buffer left late images in.
void ApplyLateRecs(Dev* d, VkQueue queue, VkCommandBuffer cmd)
{
    auto it = d->lateRecs.find(cmd);
    if (it == d->lateRecs.end())
        return;
    for (Dev::LateRec& r : it->second) {
        auto ii = d->imgs.find(r.image);
        if (ii == d->imgs.end() || ii->second.serial != r.serial)
            continue;
        ii->second.layout = r.layout;
        ii->second.queue = queue;
        if (r.copy && !r.applied && ii->second.pending)
            ii->second.pending--;
        r.applied = true;
    }
}

// An upload into a late image: its layout, and a new content for the hashes read back before.
void NoteLateCopy(Dev* d, VkCommandBuffer cmd, VkImage image, VkImageLayout layout)
{
    if (!d->lateImages.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lk(d->lock);
    auto ii = d->imgs.find(image);
    if (ii == d->imgs.end() || !ii->second.late)
        return;
    ii->second.writes++;
    if (AddLateRec(d, cmd, ii->second, image, layout, true))
        ii->second.pending++;
}

// Layouts set inside secondary command buffers are not followed: the late images they touch become unknown when the
// primary is submitted.
VKAPI_ATTR void VKAPI_CALL H_CmdExecuteCommands(VkCommandBuffer cmd, uint32_t n, const VkCommandBuffer* secondaries)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return;
    d->CmdExecuteCommands(cmd, n, secondaries);
    if (!n || !secondaries || !d->lateRecCount.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lk(d->lock);
    for (uint32_t i = 0; i < n; ++i) {
        auto it = d->lateRecs.find(secondaries[i]);
        if (it == d->lateRecs.end())
            continue;
        std::vector<Dev::LateRec> touched;
        try {
            touched = it->second;
        } catch (...) {
            continue;
        }
        for (const Dev::LateRec& r : touched) {
            auto ii = d->imgs.find(r.image);
            if (ii != d->imgs.end() && ii->second.serial == r.serial)
                AddLateRec(d, cmd, ii->second, r.image, VK_IMAGE_LAYOUT_UNDEFINED, false);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL H_CmdPipelineBarrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                                                VkDependencyFlags flags, uint32_t nm, const VkMemoryBarrier* pm, uint32_t nb,
                                                const VkBufferMemoryBarrier* pb, uint32_t ni, const VkImageMemoryBarrier* pi)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return;
    d->CmdPipelineBarrier(cmd, src, dst, flags, nm, pm, nb, pb, ni, pi);
    if (ni && pi && (d->trackCount.load(std::memory_order_relaxed) || d->lateImages.load(std::memory_order_relaxed)))
        try {
            TrackBarriers(d, cmd, ni, [&](uint32_t i, VkImage* img, VkImageLayout* l) {
                *img = pi[i].image;
                *l = pi[i].newLayout;
            });
        } catch (...) {
        }
}

template <bool Khr>
VKAPI_ATTR void VKAPI_CALL H_CmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo* info)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return;
    (Khr ? d->CmdPipelineBarrier2KHR : d->CmdPipelineBarrier2)(cmd, info);
    if (info && info->imageMemoryBarrierCount && info->pImageMemoryBarriers &&
        (d->trackCount.load(std::memory_order_relaxed) || d->lateImages.load(std::memory_order_relaxed)))
        try {
            TrackBarriers(d, cmd, info->imageMemoryBarrierCount, [&](uint32_t i, VkImage* img, VkImageLayout* l) {
                *img = info->pImageMemoryBarriers[i].image;
                *l = info->pImageMemoryBarriers[i].newLayout;
            });
        } catch (...) {
        }
}

VKAPI_ATTR VkResult VKAPI_CALL H_BeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (d->recCount.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lk(d->lock);
        d->recs.erase(cmd);
        d->recCount = (uint32_t)d->recs.size();
    }
    if (d->lateRecCount.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lk(d->lock);
        DropLateRecs(d, cmd);
    }
    if (d->textGpuQueued.load(std::memory_order_relaxed)) {
        const auto cfg = TextSnapshot();
        RescueBudget budget;
        std::lock_guard<std::mutex> lk(d->lock);
        LoseSourcesLocked(d, cmd, cfg.get(), budget);
    }
    return d->BeginCommandBuffer(cmd, info);
}

// Each submit starts a new text frame budget and writes queued text pages ahead of the app's batches.
void TextSubmit(Dev* d, VkQueue queue)
{
    if (!g_textActive.load(std::memory_order_relaxed) && !d->textCount.load(std::memory_order_relaxed) &&
        !d->textDeadCount.load(std::memory_order_relaxed) && !d->textIdleWork.load(std::memory_order_relaxed))
        return;
    perf::Max(g_tc.intervalUs, (uint64_t)std::max<int64_t>(0, d->textFrameUs.exchange(0, std::memory_order_relaxed)));
    if (d->textFamily.load(std::memory_order_relaxed) == UINT32_MAX) {
        std::lock_guard<std::mutex> lk(d->lock);
        auto qi = d->queues.find(queue);
        if (qi != d->queues.end())
            d->textFamily = qi->second;
    }
    if (TextBusy(d)) {
        PumpText(d, queue);
    } else if (d->textIdleWork.load(std::memory_order_relaxed)) {
        std::unique_lock<std::mutex> ol(d->opLock, std::try_to_lock);
        if (ol.owns_lock()) {
            std::lock_guard<std::mutex> lk(d->resLock);
            TrimTextResLocked(d);
        }
    }
    TextLogTick();
}

VKAPI_ATTR VkResult VKAPI_CALL H_QueueSubmit(VkQueue queue, uint32_t n, const VkSubmitInfo* submits, VkFence fence)
{
    Dev* d = FindDev(DispatchKey(queue));
    if (!d)
        return VK_ERROR_DEVICE_LOST;
    perf::gameSubmits.fetch_add(1, std::memory_order_relaxed);
    try {
        auto lose = [&] {
            const auto cfg = TextSnapshot();
            RescueBudget budget;
            std::lock_guard<std::mutex> lk(d->lock);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferCount; ++c)
                    LoseSourcesLocked(d, submits[i].pCommandBuffers[c], cfg.get(), budget);
        };
#ifdef CG_TEST
        // CHAOSGATE_TEXSWAP_TEST_LOSEGPU: the game's copy is submitted before the layer's GPU first writes go out.
        if (g_cfg.loseGpu && d->textGpuQueued.load(std::memory_order_relaxed) && submits)
            lose();
#endif
        TextSubmit(d, queue);
        if (LiveBusy(d))
            Pump(d, queue);
        if (LateBusy(d))
            Late(d, queue);
        if (d->recCount.load(std::memory_order_relaxed) && submits) {
            std::lock_guard<std::mutex> lk(d->lock);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferCount; ++c)
                    ApplyRecs(d, queue, submits[i].pCommandBuffers[c]);
        }
        if (d->lateRecCount.load(std::memory_order_relaxed) && submits) {
            std::lock_guard<std::mutex> lk(d->lock);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferCount; ++c)
                    ApplyLateRecs(d, queue, submits[i].pCommandBuffers[c]);
        }
        if (d->textGpuQueued.load(std::memory_order_relaxed) && submits)
            lose();
    } catch (...) {
    }
    return d->QueueSubmit(queue, n, submits, fence);
}

template <bool Khr>
VKAPI_ATTR VkResult VKAPI_CALL H_QueueSubmit2(VkQueue queue, uint32_t n, const VkSubmitInfo2* submits, VkFence fence)
{
    Dev* d = FindDev(DispatchKey(queue));
    if (!d)
        return VK_ERROR_DEVICE_LOST;
    perf::gameSubmits.fetch_add(1, std::memory_order_relaxed);
    try {
        auto lose = [&] {
            const auto cfg = TextSnapshot();
            RescueBudget budget;
            std::lock_guard<std::mutex> lk(d->lock);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferInfoCount; ++c)
                    LoseSourcesLocked(d, submits[i].pCommandBufferInfos[c].commandBuffer, cfg.get(), budget);
        };
#ifdef CG_TEST
        if (g_cfg.loseGpu && d->textGpuQueued.load(std::memory_order_relaxed) && submits)
            lose();
#endif
        TextSubmit(d, queue);
        if (LiveBusy(d))
            Pump(d, queue);
        if (LateBusy(d))
            Late(d, queue);
        if (d->recCount.load(std::memory_order_relaxed) && submits) {
            std::lock_guard<std::mutex> lk(d->lock);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferInfoCount; ++c)
                    ApplyRecs(d, queue, submits[i].pCommandBufferInfos[c].commandBuffer);
        }
        if (d->lateRecCount.load(std::memory_order_relaxed) && submits) {
            std::lock_guard<std::mutex> lk(d->lock);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferInfoCount; ++c)
                    ApplyLateRecs(d, queue, submits[i].pCommandBufferInfos[c].commandBuffer);
        }
        if (d->textGpuQueued.load(std::memory_order_relaxed) && submits)
            lose();
    } catch (...) {
    }
    return (Khr ? d->QueueSubmit2KHR : d->QueueSubmit2)(queue, n, submits, fence);
}

struct HookEntry {
    const char* name;
    PFN_vkVoidFunction hook;
    bool swapOnly;
    bool uploadOnly;
};

void* NextOf(Dev* d, const char* name)
{
#define CG_TS_NEXT_OF(n) if (!strcmp(name, "vk" #n)) return (void*)d->n;
    CG_TS_NEXT(CG_TS_NEXT_OF)
#undef CG_TS_NEXT_OF
    return nullptr;
}

#define CG_TS_HOOK(n, fn) {"vk" #n, (PFN_vkVoidFunction)&fn, false, false}
#define CG_TS_SWAP_HOOK(n, fn) {"vk" #n, (PFN_vkVoidFunction)&fn, true, false}
#define CG_TS_UPLOAD_HOOK(n, fn) {"vk" #n, (PFN_vkVoidFunction)&fn, false, true}
const HookEntry kHooks[] = {
    CG_TS_HOOK(AllocateMemory, H_AllocateMemory),
    CG_TS_HOOK(FreeMemory, H_FreeMemory),
    CG_TS_HOOK(MapMemory, H_MapMemory),
    CG_TS_HOOK(MapMemory2, H_MapMemory2<false>),
    CG_TS_HOOK(MapMemory2KHR, H_MapMemory2<true>),
    CG_TS_HOOK(UnmapMemory, H_UnmapMemory),
    CG_TS_HOOK(UnmapMemory2, H_UnmapMemory2<false>),
    CG_TS_HOOK(UnmapMemory2KHR, H_UnmapMemory2<true>),
    CG_TS_HOOK(CreateBuffer, H_CreateBuffer),
    CG_TS_HOOK(DestroyBuffer, H_DestroyBuffer),
    CG_TS_HOOK(BindBufferMemory, H_BindBufferMemory),
    CG_TS_HOOK(BindBufferMemory2, H_BindBufferMemory2<false>),
    CG_TS_HOOK(BindBufferMemory2KHR, H_BindBufferMemory2<true>),
    CG_TS_HOOK(CreateImage, H_CreateImage),
    CG_TS_HOOK(DestroyImage, H_DestroyImage),
    CG_TS_HOOK(CreateCommandPool, H_CreateCommandPool),
    CG_TS_HOOK(DestroyCommandPool, H_DestroyCommandPool),
    CG_TS_HOOK(ResetCommandPool, H_ResetCommandPool),
    CG_TS_HOOK(AllocateCommandBuffers, H_AllocateCommandBuffers),
    CG_TS_HOOK(FreeCommandBuffers, H_FreeCommandBuffers),
    CG_TS_HOOK(CmdCopyBufferToImage, H_CmdCopyBufferToImage),
    CG_TS_HOOK(CmdCopyBufferToImage2, H_CmdCopyBufferToImage2<false>),
    CG_TS_HOOK(CmdCopyBufferToImage2KHR, H_CmdCopyBufferToImage2<true>),
    CG_TS_SWAP_HOOK(CreateImageView, H_CreateImageView),
    CG_TS_SWAP_HOOK(DestroyImageView, H_DestroyImageView),
    CG_TS_SWAP_HOOK(CmdPipelineBarrier, H_CmdPipelineBarrier),
    CG_TS_SWAP_HOOK(CmdExecuteCommands, H_CmdExecuteCommands),
    CG_TS_SWAP_HOOK(CmdPipelineBarrier2, H_CmdPipelineBarrier2<false>),
    CG_TS_SWAP_HOOK(CmdPipelineBarrier2KHR, H_CmdPipelineBarrier2<true>),
    CG_TS_SWAP_HOOK(BeginCommandBuffer, H_BeginCommandBuffer),
    CG_TS_SWAP_HOOK(QueueSubmit, H_QueueSubmit),
    CG_TS_SWAP_HOOK(QueueSubmit2, H_QueueSubmit2<false>),
    CG_TS_SWAP_HOOK(QueueSubmit2KHR, H_QueueSubmit2<true>),
    CG_TS_UPLOAD_HOOK(GetBufferMemoryRequirements, H_GetBufferMemoryRequirements),
    CG_TS_UPLOAD_HOOK(GetBufferMemoryRequirements2, H_GetBufferMemoryRequirements2<false>),
    CG_TS_UPLOAD_HOOK(GetBufferMemoryRequirements2KHR, H_GetBufferMemoryRequirements2<true>),
    CG_TS_UPLOAD_HOOK(GetDeviceBufferMemoryRequirements, H_GetDeviceBufferMemoryRequirements<false>),
    CG_TS_UPLOAD_HOOK(GetDeviceBufferMemoryRequirementsKHR, H_GetDeviceBufferMemoryRequirements<true>),
};
#undef CG_TS_HOOK
#undef CG_TS_SWAP_HOOK
#undef CG_TS_UPLOAD_HOOK

// gpu-allocator puts a CpuToGpu buffer in the first allowed HV|HC|DL type, else the first HV|HC type, never a
// non-coherent one. wgpu-hal drops types with flags outside DL|HV|HC|HCached|LAZY first.
void PlanUploadMemory(Dev* d, VkPhysicalDeviceType deviceType)
{
    constexpr VkMemoryPropertyFlags kDl = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, kHv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                    kHc = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, kCached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                    kWgpu = kDl | kHv | kHc | kCached | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
    const char* setting = g_cfg.uploadFromEnv ? "CHAOSGATE_UPLOAD_MEMORY" : "upload_memory";
    if (g_cfg.uploadMemory == UploadOff) {
        Log("texswap: upload memory: off (%s=off)", setting);
        return;
    }
    if (g_cfg.uploadMemory == UploadAuto && !RunningUnderWine()) {
        Log("texswap: upload memory: left as the game chose (not under Wine)");
        return;
    }
    const VkPhysicalDeviceMemoryProperties& mp = d->memProps;
    const uint32_t count = std::min<uint32_t>(mp.memoryTypeCount, 32);
    const bool discrete = deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    uint32_t slow = 0, cached = 0, dl = 0, valid = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const VkMemoryPropertyFlags fl = mp.memoryTypes[i].propertyFlags;
        const uint32_t bit = 1u << i;
        if (fl & kDl)
            dl |= bit;
        if (!(fl & ~kWgpu))
            valid |= bit;
        // On a discrete GPU host-visible device-local memory is BAR, cached flag or not.
        if ((fl & kHv) && (!(fl & kCached) || (discrete && (fl & kDl))))
            slow |= bit;
        if ((fl & (kHv | kHc | kCached)) == (kHv | kHc | kCached) && !(fl & ~(kDl | kHv | kHc | kCached)) && !(discrete && (fl & kDl)))
            cached |= bit;
    }
    if (g_cfg.noCachedMemory)
        cached = 0;
    if (!slow) {
        Log("texswap: upload memory: already cached, nothing to move");
        return;
    }
    if (!cached) {
        Log("texswap: upload memory: left as the game chose (no cached coherent memory type)");
        return;
    }
    uint32_t target = UINT32_MAX;
    for (VkMemoryPropertyFlags want : {kHv | kHc | kDl, kHv | kHc})
        for (uint32_t i = 0; i < count && target == UINT32_MAX; ++i)
            if ((valid & ~slow & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
                target = i;
    char from[160] = "";
    size_t len = 0;
    for (uint32_t i = 0; i < count && len + 4 < sizeof from; ++i)
        if (slow & (1u << i))
            len += snprintf(from + len, sizeof from - len, "%s%u", len ? "," : "", i);
    d->uploadKeep = ~slow;
    d->uploadCached = cached;
    d->uploadDl = dl;
    d->uploadSteer = true;
    char why[64];
    if (g_cfg.uploadMemory == UploadAuto)
        snprintf(why, sizeof why, "Wine");
    else
        snprintf(why, sizeof why, "forced (%s=cached)", setting);
    if (target == UINT32_MAX)
        Log("texswap: upload memory: %s, game staging moved from types %s to a cached type", why, from);
    else
        Log("texswap: upload memory: %s, game staging moved from types %s to type %u (0x%x)", why, from, target,
            (unsigned)mp.memoryTypes[target].propertyFlags);
}

} // namespace


void OnCreateDevice(void* key, VkDevice device, PFN_vkGetDeviceProcAddr gdpa, PFN_vkSetDeviceLoaderData setLoaderData,
                    const VkPhysicalDeviceProperties& props, const VkPhysicalDeviceMemoryProperties& mem,
                    const VkQueueFamilyProperties* families, uint32_t familyCount, uint32_t blitFormats)
{
    EnsureConfig();
    if (!g_cfg.enabled && !g_cfg.log)
        return;
    auto* d = new (std::nothrow) Dev();
    if (!d)
        return;
    d->device = device;
    d->atom = props.limits.nonCoherentAtomSize;
    d->maxSide = props.limits.maxImageDimension2D;
    d->memProps = mem;
    d->setLoaderData = TestNoLoaderData() ? nullptr : setLoaderData;
    d->blitFormats = blitFormats;
    try {
        for (uint32_t i = 0; i < familyCount; ++i)
            d->familyFlags.push_back(families[i].queueFlags);
    } catch (...) {
        d->blitFormats = 0;
    }
#define CG_TS_LOAD(n) d->n = (PFN_vk##n)gdpa(device, "vk" #n);
    CG_TS_NEXT(CG_TS_LOAD)
#undef CG_TS_LOAD
    {
        std::lock_guard<std::mutex> lk(g_devLock);
        g_devs[key] = d;
        RefreshOneDev();
    }
    g_state = g_cfg.enabled ? (g_cfg.log ? OnWithLog : On) : LogOnly;
    Log("texswap: upload hooks on (swap=%d log=%d dump=%u copy2=%d map2=%d promote=%zu live=%d late=%d)", g_cfg.enabled, g_cfg.log, g_cfg.dump,
        d->CmdCopyBufferToImage2 != nullptr || d->CmdCopyBufferToImage2KHR != nullptr,
        d->MapMemory2 != nullptr || d->MapMemory2KHR != nullptr, g_cfg.promote.size(),
        g_cfg.enabled && LiveWritesRun(d), g_cfg.late);
    // The app has no handle to the device yet, so the plan is fixed before any requirements query.
    PlanUploadMemory(d, props.deviceType);
#ifdef CG_TEST
    if (g_cfg.enabled)
        LoadSeed();
#endif
}

void OnGetQueue(void* key, VkQueue queue, uint32_t family)
{
    Dev* d = FindDev(key);
    if (!d || !queue)
        return;
    std::lock_guard<std::mutex> lk(d->lock);
    try {
        d->queues[queue] = family;
    } catch (...) {
    }
}

void OnDestroyDevice(void* key)
{
    Dev* d = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_devLock);
        auto it = g_devs.find(key);
        if (it == g_devs.end())
            return;
        d = it->second;
        g_devs.erase(it);
        RefreshOneDev();
    }
    // The layer waited for the device to go idle before this call.
    {
        std::lock_guard<std::mutex> ol(d->opLock);
        for (auto& op : d->ops)
            FreeOp(d, op);
        d->ops.clear();
        for (auto& f : d->fills)
            FreeStaging(d, f.own);
        d->fills.clear();
        d->fillCount = 0;
        // A hash job still reading the mapped buffer keeps it: the memory is left to the driver's device teardown.
        for (int n = 0; d->lateJob && !d->lateJob->done.load(std::memory_order_acquire) && n < 2000; ++n)
            Sleep(1);
        if (d->lateJob && !d->lateJob->done.load(std::memory_order_acquire)) {
            Log("texswap: a late swap search was still hashing at device close; its read-back buffer is not freed");
            d->lateBuf = Staging{};
        }
        d->lateCmd = VK_NULL_HANDLE;
        LateFree(d);
        LateDropBuffer(d);
        // The worker calls into this device, so it must be done before the device goes.
        while (d->lateMake && !d->lateMake->done.load(std::memory_order_acquire))
            Sleep(1);
        LateDropMade(d);
        for (auto& p : d->pools)
            d->DestroyCommandPool(d->device, p.second, nullptr);
        d->pools.clear();
    }
    std::vector<std::shared_ptr<TextPage>> textLeft;
    textLeft.swap(d->textStuck);
    {
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& kv : d->textPages)
            textLeft.push_back(kv.second);
        for (auto& p : d->textDead)
            textLeft.push_back(p);
        d->textPages.clear();
        d->textDead.clear();
        d->textReads.clear();
        d->textQueue.clear();
        d->textOf.clear();
        d->textViews.clear();
        d->textByContent.clear();
        d->textCount = 0;
    }
    for (auto& p : textLeft)
        FreeTextPage(d, *p);
    {
        std::lock_guard<std::mutex> lk(d->resLock);
        for (auto& b : d->blocks)
            d->FreeMemory(d->device, b->mem, nullptr);
        d->blocks.clear();
        d->poolBytes = 0;
        for (auto& r : d->rings)
            RingDestroy(d, r);
        RingDestroy(d, d->rb);
        RingDestroy(d, d->liveRing);
        for (auto& t : d->textSlots) {
            d->DestroyFence(d->device, t.fence, nullptr);
            d->DestroyCommandPool(d->device, t.pool, nullptr);
            for (int i = 0; i < 2; ++i)
                if (t.scratch[i]) {
                    d->DestroyImage(d->device, t.scratch[i], nullptr);
                    d->FreeMemory(d->device, t.scratchMem[i], nullptr);
                }
        }
        d->textSlots.clear();
    }
    if (g_tc.seen.load())
        Log("texswap: text pages: %llu text, %llu promoted, %llu shared, %llu left as drawn, %llu rewritten, %llu freed, %zu at device "
            "close; slowest %lld us",
            (unsigned long long)g_tc.text.load(), (unsigned long long)g_tc.promoted.load(), (unsigned long long)g_tc.shared.load(),
            (unsigned long long)g_tc.vanilla.load(), (unsigned long long)g_tc.rewrites.load(), (unsigned long long)g_tc.freed.load(),
            textLeft.size(), (long long)g_tc.slowestUs.load());
    std::vector<std::shared_ptr<Promo>> left;
    left.swap(d->stuck);
    {
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& kv : d->promos)
            left.push_back(kv.second);
        for (auto& kv : d->hdViews)
            left.push_back(kv.second);
        for (auto& kv : d->lives)
            ReleaseOrig(*kv.second);
        d->lives.clear();
        d->waitArt.clear();
        d->waitSubmit.clear();
        d->recs.clear();
        d->promos.clear();
        d->hdViews.clear();
    }
    size_t atClose = 0;
    for (auto& p : left) {
        if (p->hd)
            atClose++;
        FreePromo(d, *p);
    }
    char moved[48] = "";
    if (d->uploadSteer)
        snprintf(moved, sizeof moved, ", %llu staging buffers moved", (unsigned long long)d->uploadMoved.load());
    Log("texswap: device closed; %llu uploads inspected, %llu replaced, %llu promoted to HD, %llu HD images freed with their "
        "image, %zu at device close, %llu live writes%s",
        (unsigned long long)g_uploads.load(), (unsigned long long)g_replaced.load(), (unsigned long long)g_promoted.load(),
        (unsigned long long)g_hdFreed.load(), atClose, (unsigned long long)g_liveWrites.load(), moved);
    delete d;
}

PFN_vkVoidFunction DeviceHook(const char* name, void* key)
{
    if (g_state.load() == Off || name[0] != 'v' || name[1] != 'k')
        return nullptr;
    Dev* d = FindDev(key);
    if (!d)
        return nullptr;
    for (const HookEntry& h : kHooks) {
        if (strcmp(name, h.name) != 0)
            continue;
        if ((h.swapOnly && !g_cfg.enabled) || (h.uploadOnly && !d->uploadSteer))
            return nullptr;
        // Only where the next layer has the function too.
        return NextOf(d, name) ? h.hook : nullptr;
    }
    return nullptr;
}

} // namespace cg::texswap

namespace cg::texswap::core::vk {

void AddShown(const Entry& e, Shown* out)
{
    std::lock_guard<std::mutex> dl(g_devLock);
    for (auto& kv : g_devs) {
        Dev* d = kv.second;
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& li : d->lives) {
            const Live& lv = *li.second;
            if (!KeyMatches(e.key, lv.w, lv.h, lv.format, lv.exact, lv.mask))
                continue;
            out->loaded = 1;
            const uint32_t scale = lv.promo ? lv.promo->k : 1;
            const Entry* want = Desired(lv.w, lv.h, lv.format, lv.exact, lv.mask);
            if (lv.shown == e.id)
                out->scale = std::max(out->scale, scale);
            else if (!lv.failed && want == &e)
                out->pending = 1;
            if (!lv.promo && lv.noHd)
                out->flags |= kShownNoHd;
            if (want && want != &e)
                out->flags |= kShownOther;
        }
    }
}

void TextTotals(uint32_t* alive, uint32_t* hdKb)
{
    std::lock_guard<std::mutex> lk(g_devLock);
    for (auto& kv : g_devs) {
        *alive += kv.second->textCount.load();
        *hdKb += (uint32_t)(kv.second->hdBytes.load() >> 10);
    }
}

void Prewarm(uint32_t k)
{
    std::lock_guard<std::mutex> dl(g_devLock);
    for (auto& kv : g_devs)
        PrewarmText(kv.second, k);
}

#ifdef CG_TEST
void TextInternals(uint64_t out[12])
{
    std::lock_guard<std::mutex> lk(g_devLock);
    for (auto& kv : g_devs) {
        std::lock_guard<std::mutex> rl(kv.second->resLock);
        for (auto& r : kv.second->rings)
            out[6] += r.map ? 1 : 0;
        out[7] += kv.second->textSlots.size();
    }
}
#endif

} // namespace cg::texswap::core::vk
