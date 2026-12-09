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
#include <unordered_map>
#include <vector>

#include "log.h"
#include "perf.h"
#include "safemem.h"
#include "textpage.h"

namespace cg::texswap {
namespace {

constexpr uint32_t kMaxSide = 2048;
constexpr size_t kMaxRegistryBytes = size_t(64) << 20;
// Pixels of remembered game uploads, kept so a live change can be undone.
constexpr size_t kMaxLiveBytes = size_t(64) << 20;
constexpr int kMaxLogLines = 512;
constexpr int kMaxSwapLogs = 64;
constexpr uint32_t kMaxDumps = 64;
constexpr uint32_t kMaxDumpSide = 512;
// Log hashing stops at UI-atlas sizes; a 2048x2048 BAR read stalls the recording thread for ~50 ms.
constexpr uint32_t kMaxLogSide = 512;
// An image uploaded more often than this is treated as streamed and no longer hashed for the log.
constexpr uint32_t kStreamedAfter = 8;
// Repeat uploads of one content are logged this many times, to show when the game re-uploads it.
constexpr uint32_t kRepeatLogs = 16;
constexpr uint32_t kDistinctPerWidth = 32;
// Swap mode stops hashing an image after this many size-matching uploads that matched no key.
constexpr uint32_t kMaxMisses = 4;
constexpr size_t kMaxHashBytes = size_t(16) << 20;
constexpr uint32_t kMinScale = 2, kMaxScale = 8;
// An HD image is refreshed after its view exists (the game re-uploads other content) at most this often.
constexpr uint32_t kMaxReuploads = 4;
constexpr size_t kMaxPromoteKeys = 16;
// Pump passes a live write may wait for its image to settle before it is given up.
constexpr uint32_t kMaxLiveWaits = 2000;
// Shown id of a live image whose recorded upload has not been submitted yet.
constexpr uint32_t kShownUnknown = UINT32_MAX;

// Text pages: time a submit interval may spend on them. New pages over it stay vanilla; rewrites wait for a later submit.
constexpr int64_t kTextFrameBudgetUs = 4000;
// Past the budget a new page is still promoted with a plain upscale and sharpened by a later sweep; past this cap it
// stays as drawn.
constexpr int64_t kTextFrameCapUs = 32000;
constexpr VkDeviceSize kRingBytes = VkDeviceSize(16) << 20;
// Staging rings: the first is kept, extra ones absorb bursts and are freed when idle.
constexpr uint32_t kMaxRings = 4;
constexpr ULONGLONG kIdleMs = 30000, kTrimEveryMs = 2000;
constexpr uint32_t kMaxTextSlots = 8;
constexpr VkDeviceSize kPoolBlockTarget = VkDeviceSize(8) << 20;
constexpr VkDeviceSize kPoolMaxBytes = VkDeviceSize(256) << 20;
constexpr size_t kTextLevelBytes = size_t(32) << 20;
constexpr size_t kMaxGlyphBytes = size_t(64) << 20;
constexpr uint32_t kMaxRewritesPerSubmit = 48;
constexpr VkDeviceSize kRingAlign = 256;

constexpr uint64_t kFnvOffset = 0xCBF29CE484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001B3ull;

template <typename T> void* DispatchKey(T handle) { return *reinterpret_cast<void**>(handle); }

// A key the layer prepares at its upload whether or not an entry exists: scale >= 2 promotes it to HD with the game's
// pixels upscaled, scale 1 only remembers it for live changes.
struct PromoteKey {
    Key key;
    uint32_t scale;
};

struct Config {
    bool enabled = true;
    bool log = false;
    uint32_t dump = 0;
    uint32_t dumpMin = 0;
    bool forceNonCoherent = false, textHazard = false, tight = false;
    std::vector<PromoteKey> promote;
};

Config g_cfg;
std::once_flag g_cfgOnce;
std::atomic<int32_t> g_state{Off};

// "WxH exact|mask hash xK", separated by ';'.
void ParsePromote(const wchar_t* text)
{
    std::wstring all(text);
    size_t pos = 0;
    while (pos <= all.size() && g_cfg.promote.size() < kMaxPromoteKeys) {
        size_t end = all.find(L';', pos);
        if (end == std::wstring::npos)
            end = all.size();
        std::wstring tok = all.substr(pos, end - pos);
        pos = end + 1;
        PromoteKey p{};
        wchar_t kind[8] = L"";
        unsigned long long hash = 0;
        if (swscanf(tok.c_str(), L" %ux%u %5[a-z] %16llx x%u", &p.key.width, &p.key.height, kind, &hash, &p.scale) != 5)
            continue;
        if (wcscmp(kind, L"exact") != 0 && wcscmp(kind, L"mask") != 0)
            continue;
        p.key.match = kind[0] == L'm' ? AlphaMask : Exact;
        p.key.hash = hash;
        if (!p.key.width || !p.key.height || p.scale < 1 || p.scale > kMaxScale || p.key.width * p.scale > kMaxSide ||
            p.key.height * p.scale > kMaxSide)
            continue;
        g_cfg.promote.push_back(p);
    }
}

void ReadConfig()
{
    std::wstring ini = HomeDir() + L"\\overlay.ini";
    // On unless enabled=0 is set by hand, so texture plugins work in the session they are installed.
    g_cfg.enabled = GetPrivateProfileIntW(L"texswap", L"enabled", 1, ini.c_str()) == 1;
    g_cfg.log = GetPrivateProfileIntW(L"texswap", L"log", 0, ini.c_str()) == 1;
    UINT dump = GetPrivateProfileIntW(L"texswap", L"dump", 0, ini.c_str());
    g_cfg.dump = g_cfg.log ? (dump > kMaxDumps ? kMaxDumps : dump) : 0;
    // Smallest side worth dumping; text pages are 128 wide and would use up the dump budget.
    g_cfg.dumpMin = GetPrivateProfileIntW(L"texswap", L"dump_min", 0, ini.c_str());
    if (g_cfg.enabled) {
        wchar_t promote[1024] = L"";
        // Missing before the framework's first write: hold its default keys (PluginManager.DefaultKeys) already.
        GetPrivateProfileStringW(L"texswap", L"promote", L"256x256 exact 07a96b822b7f00c6 x1", promote, 1024, ini.c_str());
        try {
            ParsePromote(promote);
        } catch (...) {
            g_cfg.promote.clear();
        }
    }
#ifdef CG_TEST
    // Runs the flush path on coherent memory.
    wchar_t v[4] = L"";
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_NONCOHERENT", v, 4);
    g_cfg.forceNonCoherent = v[0] == L'1';
    // Positive control for sync validation: drops the barrier between a text page's clear and its copies.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_HAZARD", v, 4);
    g_cfg.textHazard = v[0] == L'1';
    // One command slot, 8 MB rings, a 0.5 ms frame budget and a short idle time, so slot waits, ring growth, quick first
    // writes and the idle trim run offline.
    v[0] = 0;
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_TIGHT", v, 4);
    g_cfg.tight = v[0] == L'1';
#endif
}

#ifdef CG_TEST
VkDeviceSize RingBytes() { return g_cfg.tight ? kRingBytes / 2 : kRingBytes; }
ULONGLONG IdleMs() { return g_cfg.tight ? 400 : kIdleMs; }
ULONGLONG TrimEveryMs() { return g_cfg.tight ? 50 : kTrimEveryMs; }
uint32_t MaxTextSlots() { return g_cfg.tight ? 1 : kMaxTextSlots; }
int64_t TextBudgetUs() { return g_cfg.tight ? 500 : kTextFrameBudgetUs; }
#else
constexpr VkDeviceSize RingBytes() { return kRingBytes; }
constexpr ULONGLONG IdleMs() { return kIdleMs; }
constexpr ULONGLONG TrimEveryMs() { return kTrimEveryMs; }
constexpr uint32_t MaxTextSlots() { return kMaxTextSlots; }
constexpr int64_t TextBudgetUs() { return kTextFrameBudgetUs; }
#endif

#define CG_TS_NEXT(X) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(MapMemory2) X(MapMemory2KHR) X(UnmapMemory) X(UnmapMemory2) \
    X(UnmapMemory2KHR) X(CreateBuffer) X(DestroyBuffer) X(BindBufferMemory) X(BindBufferMemory2) X(BindBufferMemory2KHR) \
    X(CreateImage) X(DestroyImage) X(CmdCopyBufferToImage) X(CmdCopyBufferToImage2) X(CmdCopyBufferToImage2KHR) \
    X(FlushMappedMemoryRanges) X(CreateImageView) X(DestroyImageView) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(GetBufferMemoryRequirements) X(CmdPipelineBarrier) X(CmdPipelineBarrier2) X(CmdPipelineBarrier2KHR) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(QueueSubmit) X(QueueSubmit2) X(QueueSubmit2KHR) X(CreateCommandPool) \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(FreeCommandBuffers) X(CreateFence) X(DestroyFence) X(GetFenceStatus) \
    X(WaitForFences) X(CmdClearColorImage) X(ResetFences) X(ResetCommandPool)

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
    // The game's upload, in the image's channel order. Changed only with g_regLock and d->lock held.
    uint64_t exact = 0, mask = 0;
    std::vector<uint8_t> orig;
    std::shared_ptr<Promo> promo;
    // Fields below: d->lock.
    // Entry id shown, 0 = the game's own pixels, kShownUnknown until the upload is submitted.
    uint32_t shown = kShownUnknown;
    // Without promo: layout after the last submitted command buffer that touched the image, and its queue.
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t inflight = 0, waits = 0;
    // failed: no further live writes. tracked: counted in trackCount. noHd: a later start would not promote it either.
    bool failed = false, tracked = false, noHd = false;
};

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
};

// A composed page waiting for the layer's next command buffer. first: the image has never been written.
struct TextWrite {
    std::shared_ptr<TextPage> page;
    RingSpan span;
    uint32_t lines[textpage::kMaxLines];
    uint32_t blocks = 0;
    uint64_t look = 0;
    bool first = false;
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

// Lock order: d->opLock, g_regLock, g_textLock, g_devLock, d->resLock, d->lock, g_logLock.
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
    std::atomic<uint64_t> seenGen{0};
    std::atomic<bool> retry{false};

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
    // Under d->opLock: pages a write may still use after a wait timed out; freed at device close.
    std::vector<std::shared_ptr<TextPage>> textStuck;
    size_t textLevelBytes = 0;
    std::atomic<uint32_t> textCount{0}, textQueued{0}, textDeadCount{0};
    std::atomic<uint64_t> textSeenLook{0}, hdBytes{0};
    std::atomic<bool> textRetry{false};
    std::atomic<int64_t> textFrameUs{0};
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

struct Entry {
    uint32_t id = 0;
    Key key{};
    uint32_t artW = 0, artH = 0, scale = 1;
    std::vector<uint8_t> rgba;
    std::string name;
    bool enabled = true;
    uint64_t hits = 0;
    uint32_t lastFormat = 0;
};

std::mutex g_regLock;
std::vector<std::unique_ptr<Entry>> g_entries;
uint32_t g_nextId = 1;
size_t g_regBytes = 0;
std::atomic<uint32_t> g_regCount{0};
// Bumped on every registry change; each device brings its live images in line at its next submit.
std::atomic<uint64_t> g_regGen{0};
std::atomic<bool> g_refusalLogged{false};
std::atomic<size_t> g_liveBytes{0};
// Exact key hash -> {prefix bytes, hash state after them}, learned when an upload matched the key. Under g_regLock.
// A different state proves different content, so the filter can only turn away uploads that would not match.
std::unordered_map<uint64_t, std::pair<size_t, uint64_t>> g_prefixes;
constexpr size_t kMaxPrefixes = 4096, kMaxPrefixKeys = 16;

std::mutex g_logLock;
std::unordered_map<uint64_t, uint32_t> g_seen;
std::unordered_map<uint32_t, uint32_t> g_perWidth;
int g_logLines = 0;
std::atomic<bool> g_logFull{false};
uint32_t g_dumps = 0;
std::atomic<int> g_swapLogs{0};
std::atomic<uint64_t> g_uploads{0}, g_replaced{0};
std::atomic<uint64_t> g_promoted{0}, g_hdFreed{0}, g_liveWrites{0};

// Text config, replaced as a whole under g_textLock; readers keep their snapshot.
struct TextCfg {
    uint64_t gen = 0;
    // Changes with mode, font or glyphs, not with the scale: pages composed with an older look are rewritten.
    uint64_t look = 0;
    uint32_t mode = TextOff, k = 2;
    std::shared_ptr<const textpage::Font> font;
    std::shared_ptr<const textpage::Glyphs> glyphs;
};
std::mutex g_textLock;
std::shared_ptr<const TextCfg> g_textCfg;
// Mode is not off and a font is set: uploads 128 wide are checked.
std::atomic<bool> g_textActive{false};
std::atomic<uint64_t> g_textGen{0}, g_textLook{0};
std::atomic<bool> g_textRefusalLogged{false};

// Counters for TextStats and the once-a-minute log line. Never strings: pages hold chat and login names.
struct TextCounters {
    std::atomic<uint64_t> seen{0}, text{0}, notText{0}, promoted{0}, shared{0}, vanilla{0}, glyphs{0}, unknown{0}, rewrites{0},
        freed{0}, budget{0}, blank{0}, quick{0};
    std::atomic<uint64_t> ringBytes{0}, ringFull{0}, blockAllocs{0}, blockFrees{0}, slotWaits{0}, deferred{0};
    std::atomic<int64_t> slowestUs{0};
    // Per-minute maxima (us) of the phases of a new page, and of the Vulkan allocations made for pages.
    std::atomic<uint64_t> minuteSlowestUs{0}, readUs{0}, composeUs{0}, slotUs{0}, imageUs{0}, pumpUs{0}, allocUs{0};
    std::atomic<uint64_t> ringInits{0}, slotAdds{0};
};
TextCounters g_tc;
std::atomic<uint64_t> g_textLogNext{0};
uint64_t g_textLogged[13]{};
uint64_t g_textLoggedAllocs[3]{};

std::shared_ptr<const TextCfg> TextSnapshot()
{
    std::lock_guard<std::mutex> lk(g_textLock);
    return g_textCfg;
}

uint64_t Fnv(uint64_t h, const void* data, size_t n)
{
    auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * kFnvPrime;
    return h;
}

// Counts sightings of a key; returns the count when this one may be logged (within maxRepeats and the line budget), else 0.
// width != 0 caps distinct contents per width: the client uploads every text string as its own 128-wide texture.
uint32_t Sighting(uint64_t key, uint32_t maxRepeats, uint32_t width = 0)
{
    std::lock_guard<std::mutex> lk(g_logLock);
    if (g_logLines > kMaxLogLines)
        return 0;
    auto it = g_seen.find(key);
    if (it == g_seen.end()) {
        try {
            it = g_seen.emplace(key, 0).first;
        } catch (...) {
            return 0;
        }
    }
    uint32_t& n = it->second;
    if (n == 0 && width) {
        auto wi = g_perWidth.find(width);
        if (wi == g_perWidth.end()) {
            try {
                wi = g_perWidth.emplace(width, 0).first;
            } catch (...) {
                return 0;
            }
        }
        uint32_t& distinct = wi->second;
        if (distinct == kDistinctPerWidth && g_logLines < kMaxLogLines) {
            g_logLines++;
            Log("texswap: more than %u distinct uploads %u texels wide; the rest of that width is not logged",
                kDistinctPerWidth, width);
        }
        if (distinct++ >= kDistinctPerWidth) {
            n = UINT32_MAX / 2;
            return 0;
        }
    }
    if (++n > maxRepeats)
        return 0;
    if (g_logLines++ < kMaxLogLines)
        return n;
    g_logFull = true;
    Log("texswap: log limit (%d lines) reached; later uploads are not logged", kMaxLogLines);
    return 0;
}

bool FirstSighting(uint64_t key) { return Sighting(key, 1) != 0; }

// Whether a new content of this width could still be logged; checked before any copy or hash.
bool WidthOpen(uint32_t width)
{
    std::lock_guard<std::mutex> lk(g_logLock);
    if (g_logLines >= kMaxLogLines)
        return false;
    auto it = g_perWidth.find(width);
    return it == g_perWidth.end() || it->second < kDistinctPerWidth;
}

uint64_t MaskHash(const uint8_t* p, size_t n)
{
    uint64_t m = kFnvOffset;
    for (size_t i = 3; i < n; i += 4)
        m = (m ^ (p[i] ? 1u : 0u)) * kFnvPrime;
    return m;
}

// *prefixState is the exact hash's state after the first `prefix` bytes.
void HashCopy(const uint8_t* p, size_t n, size_t prefix, bool alphaMask, uint64_t* exact, uint64_t* mask, uint64_t* prefixState)
{
    prefix = std::min(prefix, n);
    *prefixState = Fnv(kFnvOffset, p, prefix);
    *exact = Fnv(*prefixState, p + prefix, n - prefix);
    *mask = alphaMask ? MaskHash(p, n) : 0;
}

// Bytes of an upload hashed before the prefix filter decides; whole rows.
size_t PrefixBytes(size_t rowBytes, uint32_t h)
{
    const size_t rows = std::min<size_t>(h, std::max<size_t>(1, (4096 + rowBytes - 1) / rowBytes));
    return rows * rowBytes;
}

int64_t MicrosSince(const LARGE_INTEGER& t0)
{
    LARGE_INTEGER t1, f;
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    return (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart;
}

uint32_t BytesPerTexel(VkFormat f)
{
    if (f >= VK_FORMAT_R8_UNORM && f <= VK_FORMAT_R8_SRGB) return 1;
    if (f >= VK_FORMAT_R8G8_UNORM && f <= VK_FORMAT_R8G8_SRGB) return 2;
    if (f >= VK_FORMAT_R8G8B8A8_UNORM && f <= VK_FORMAT_A8B8G8R8_SRGB_PACK32) return 4;
    if (f >= VK_FORMAT_R16_UNORM && f <= VK_FORMAT_R16_SFLOAT) return 2;
    if (f >= VK_FORMAT_R16G16B16A16_UNORM && f <= VK_FORMAT_R16G16B16A16_SFLOAT) return 8;
    if (f >= VK_FORMAT_R32_UINT && f <= VK_FORMAT_R32_SFLOAT) return 4;
    if (f >= VK_FORMAT_R32G32B32A32_UINT && f <= VK_FORMAT_R32G32B32A32_SFLOAT) return 16;
    return 0;
}

bool IsRgba8(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB; }
bool IsBgra8(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; }

bool FormatAccepts(uint32_t keyFormat, VkFormat f)
{
    return keyFormat == 0 ? (IsRgba8(f) || IsBgra8(f)) : keyFormat == (uint32_t)f;
}

bool KeyMatches(const Key& k, uint32_t w, uint32_t h, VkFormat f, uint64_t exact, uint64_t mask)
{
    return k.width == w && k.height == h && FormatAccepts(k.format, f) && k.hash == (k.match == AlphaMask ? mask : exact);
}

// Called with g_regLock held. The first enabled entry for this content, which is what the texture should show.
Entry* Desired(uint32_t w, uint32_t h, VkFormat f, uint64_t exact, uint64_t mask)
{
    for (auto& e : g_entries)
        if (e->enabled && KeyMatches(e->key, w, h, f, exact, mask))
            return e.get();
    return nullptr;
}

uint32_t PromoteScale(uint32_t w, uint32_t h, VkFormat f, uint64_t exact, uint64_t mask)
{
    for (const PromoteKey& p : g_cfg.promote)
        if (KeyMatches(p.key, w, h, f, exact, mask))
            return p.scale;
    return 0;
}

// Log mode only, at most kMaxDumps files of at most 1 MB, written on the recording thread.
void Dump(const uint8_t* bytes, size_t n, uint32_t w, uint32_t h, VkFormat f, uint64_t exact)
{
    try {
        wchar_t name[96];
        swprintf(name, 96, L"\\%ux%u-fmt%d-%016llx.rgba", w, h, (int)f, (unsigned long long)exact);
        std::wstring dir = HomeDir() + L"\\texswap-dump";
        CreateDirectoryW(dir.c_str(), nullptr);
        if (FILE* fp = _wfopen((dir + name).c_str(), L"wb")) {
            fwrite(bytes, 1, n, fp);
            fclose(fp);
        }
    } catch (...) {
    }
}

void Skip(const char* why, uint32_t w, uint32_t h, VkFormat f, uint32_t regions)
{
    if (!g_cfg.log)
        return;
    uint64_t k = Fnv(kFnvOffset, why, strlen(why));
    k = Fnv(k, &w, 4);
    k = Fnv(k, &h, 4);
    k = Fnv(k, &f, 4);
    if (FirstSighting(k))
        Log("texswap: upload %ux%u fmt=%d regions=%u not inspected (%s)", w, h, (int)f, regions, why);
}

// ---------------------------------------------------------------- pixels

thread_local std::vector<uint8_t> t_copy;
thread_local std::vector<uint8_t> t_base;
thread_local std::vector<uint32_t> t_sum;

// Writes src (sw x sh RGBA8) into dst (dw x dh at pitch), scaled by a whole factor either way: nearest when enlarging,
// an alpha-weighted box average when shrinking. Rows are built in cached memory first; dst may be write-combined.
bool FillRows(uint8_t* dst, size_t pitch, uint32_t dw, uint32_t dh, const uint8_t* src, uint32_t sw, uint32_t sh, bool swapRb)
{
    if (!dw || !dh || !sw || !sh || dw > kMaxSide || sw > kMaxSide)
        return false;
    uint8_t row[4 * kMaxSide];
    const size_t rowBytes = size_t(dw) * 4;
    auto emit = [&](uint32_t y) {
        if (swapRb)
            for (size_t x = 0; x < rowBytes; x += 4)
                std::swap(row[x], row[x + 2]);
        memcpy(dst + y * pitch, row, rowBytes);
    };
    if (dw >= sw) {
        if (dw % sw || dh % sh || dw / sw != dh / sh)
            return false;
        const uint32_t m = dw / sw;
        for (uint32_t y = 0; y < dh; ++y) {
            const uint8_t* s = src + size_t(y / m) * sw * 4;
            if (m == 1) {
                memcpy(row, s, rowBytes);
            } else {
                for (uint32_t x = 0; x < dw; ++x)
                    memcpy(row + size_t(x) * 4, s + size_t(x / m) * 4, 4);
            }
            emit(y);
        }
        return true;
    }
    if (sw % dw || sh % dh || sw / dw != sh / dh)
        return false;
    const uint32_t m = sw / dw, n = m * m;
    try {
        t_sum.resize(size_t(dw) * 4);
    } catch (...) {
        return false;
    }
    for (uint32_t y = 0; y < dh; ++y) {
        std::fill(t_sum.begin(), t_sum.end(), 0u);
        for (uint32_t by = 0; by < m; ++by) {
            const uint8_t* s = src + size_t(y * m + by) * sw * 4;
            for (uint32_t x = 0; x < dw; ++x) {
                uint32_t* acc = &t_sum[size_t(x) * 4];
                for (uint32_t bx = 0; bx < m; ++bx, s += 4) {
                    const uint32_t a = s[3];
                    acc[0] += s[0] * a;
                    acc[1] += s[1] * a;
                    acc[2] += s[2] * a;
                    acc[3] += a;
                }
            }
        }
        // Fully transparent blocks keep the plain colour average, so later filtering sees no black fringe.
        for (uint32_t x = 0; x < dw; ++x) {
            uint32_t* acc = &t_sum[size_t(x) * 4];
            uint8_t* o = row + size_t(x) * 4;
            const uint32_t a = acc[3];
            if (a) {
                o[0] = (uint8_t)((acc[0] + a / 2) / a);
                o[1] = (uint8_t)((acc[1] + a / 2) / a);
                o[2] = (uint8_t)((acc[2] + a / 2) / a);
            } else {
                uint32_t c[3] = {0, 0, 0};
                for (uint32_t by = 0; by < m; ++by) {
                    const uint8_t* s = src + (size_t(y * m + by) * sw + size_t(x) * m) * 4;
                    for (uint32_t bx = 0; bx < m; ++bx, s += 4) {
                        c[0] += s[0];
                        c[1] += s[1];
                        c[2] += s[2];
                    }
                }
                o[0] = (uint8_t)((c[0] + n / 2) / n);
                o[1] = (uint8_t)((c[1] + n / 2) / n);
                o[2] = (uint8_t)((c[2] + n / 2) / n);
            }
            o[3] = (uint8_t)((a + n / 2) / n);
        }
        emit(y);
    }
    return true;
}

// ---------------------------------------------------------------- HD promotion

void HdNote(const char* what, const char* why, uint32_t w, uint32_t h)
{
    uint64_t k = Fnv(kFnvOffset, what, strlen(what));
    k = Fnv(k, why, strlen(why));
    k = Fnv(k, &w, 4);
    k = Fnv(k, &h, 4);
    if (FirstSighting(k))
        Log("texswap: %s %ux%u (%s)", what, w, h, why);
}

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
        return undo("art is not a whole multiple of the texture size");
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
                 VkImageLayout finalLayout, VkPipelineStageFlags firstStage, VkAccessFlags firstAccess)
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

// Called with g_regLock held. Remembers t_copy as the image's game pixels.
std::shared_ptr<Live> MakeLive(Dev* d, VkImage image, uint32_t w, uint32_t h, VkFormat f, uint64_t exact, uint64_t mask,
                               const std::shared_ptr<Promo>& promo, bool failed = false, bool noHd = false)
{
    const size_t bytes = size_t(w) * h * 4;
    if (g_liveBytes.load() + bytes > kMaxLiveBytes) {
        HdNote("texture cannot change while the game runs:", "memory limit for remembered textures", w, h);
        return nullptr;
    }
    std::shared_ptr<Live> lv;
    try {
        lv = std::make_shared<Live>();
        lv->orig.assign(t_copy.begin(), t_copy.begin() + bytes);
    } catch (...) {
        return nullptr;
    }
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
    try {
        auto& slot = d->lives[image];
        if (slot) {
            g_liveBytes -= slot->orig.size();
            if (slot->tracked)
                d->trackCount--;
        }
        slot = lv;
    } catch (...) {
        return nullptr;
    }
    g_liveBytes += bytes;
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
    g_liveBytes -= it->second->orig.size();
    if (it->second->tracked)
        d->trackCount--;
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

void DropLive(Dev* d, VkImage image)
{
    std::lock_guard<std::mutex> lk(d->lock);
    DropLiveLocked(d, image);
}

void LiveNote(const char* why, uint32_t w, uint32_t h) { HdNote("live change not applied; texture keeps its current look:", why, w, h); }

// Called with g_regLock held. Promotes the image to a k-times HD image holding art (scaled), or the game's pixels
// upscaled when art is null. False after a fallback, which is logged.
bool Promote(Dev* d, VkCommandBuffer cmd, VkImage gameImg, uint32_t k, Entry* art, uint64_t exact, uint64_t mask, long long us,
             bool* forGood)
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

    std::shared_ptr<Promo> p;
    try {
        p = std::make_shared<Promo>();
        p->name = art ? art->name : "game pixels";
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
    why = CreateHdImage(d, img, *p);
    if (!why)
        why = art ? AddStaging(d, *p, art->rgba.data(), art->artW, art->artH, IsBgra8(img.format), &staging)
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
    RecordHdUpload(d, cmd, *p, staging, VK_IMAGE_LAYOUT_UNDEFINED);
    if (auto lv = MakeLive(d, gameImg, gw, gh, img.format, exact, mask, p)) {
        std::lock_guard<std::mutex> lk(d->lock);
        AddRec(d, cmd, lv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kRecHdUpload | kRecShown, art ? art->id : 0);
    }
    g_promoted++;
    if (art) {
        art->hits++;
        art->lastFormat = (uint32_t)img.format;
    }
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: promoted %ux%u fmt=%d %s=%016llx to %ux%u with '%s' (id %u, image=%p hd=%p, hash us=%lld, hd us=%lld)", gw, gh,
            (int)img.format, art && art->key.match == AlphaMask ? "mask" : "exact",
            (unsigned long long)(art ? art->key.hash : exact), p->w, p->h, p->name.c_str(), art ? art->id : 0, (void*)gameImg,
            (void*)p->hd, us, (long long)MicrosSince(t0));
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
                    uint32_t w, uint32_t h, VkFormat f)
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
    VkBuffer staging = VK_NULL_HANDLE;
    const char* why = hit ? AddStaging(d, *p, hit->rgba.data(), hit->artW, hit->artH, IsBgra8(f), &staging)
                          : AddStaging(d, *p, t_copy.data(), w, h, false, &staging);
    if (why)
        return PromoUnreadable(d, *p, gameImg, why, w, h);
    {
        std::lock_guard<std::mutex> lk(d->lock);
        p->content = exact;
        p->reuploads++;
        auto li = d->lives.find(gameImg);
        if (li != d->lives.end() && li->second->orig.size() == size_t(w) * h * 4) {
            Live& lv = *li->second;
            lv.exact = exact;
            lv.mask = mask;
            memcpy(lv.orig.data(), t_copy.data(), lv.orig.size());
            AddRec(d, cmd, li->second, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kRecHdUpload | kRecShown, hit ? hit->id : 0);
        }
    }
    RecordHdUpload(d, cmd, *p, staging, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: HD image of %p refreshed after a re-upload (exact=%016llx, %s)", (void*)gameImg, (unsigned long long)exact,
            hit ? hit->name.c_str() : "upscaled game pixels");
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

// Called with g_regLock held. Writes the entry's art at the texture's size into the staged upload.
bool WriteHit1x(Dev* d, Entry& e, const Staged& s, long long us)
{
    const uint8_t* px = e.rgba.data();
    if (e.scale != 1) {
        try {
            t_base.resize(size_t(s.w) * s.h * 4);
        } catch (...) {
            return false;
        }
        if (!FillRows(t_base.data(), size_t(s.w) * 4, s.w, s.h, e.rgba.data(), e.artW, e.artH, false))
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

void TextNote(const char* why)
{
    uint64_t k = Fnv(kFnvOffset, "text", 4);
    k = Fnv(k, why, strlen(why));
    if (FirstSighting(k))
        Log("texswap: HD text not used; page stays as the game drew it (%s)", why);
}

// Called with d->resLock held.
const char* RingInit(Dev* d, uint32_t idx)
{
    Ring& r = d->rings[idx];
    if (r.map)
        return nullptr;
    if (r.failed)
        return "staging ring unavailable";
    r.failed = true;
    const int64_t t0 = perf::Now();
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = RingBytes();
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
    r.size = RingBytes();
    r.failed = false;
    r.emptySince = GetTickCount64();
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
    g_tc.ringBytes += len;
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
            return nullptr;
        }
    }
    return "staging ring full";
}

// Called with d->resLock held.
void RingRelease(Dev* d, const RingSpan& s)
{
    if (!s.len || s.ring >= kMaxRings)
        return;
    Ring& r = d->rings[s.ring];
    for (auto& e : r.live)
        if (e.first.id == s.id) {
            e.second = true;
            break;
        }
    while (!r.live.empty() && r.live.front().second)
        r.live.pop_front();
    if (r.live.empty()) {
        r.head = 0;
        r.emptySince = GetTickCount64();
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
    const Ring& r = d->rings[s.ring];
    if (r.coherent || !s.len)
        return;
    const VkDeviceSize atom = d->atom ? d->atom : 1;
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = r.mem;
    range.offset = s.off / atom * atom;
    const VkDeviceSize hi = AlignUp(s.off + s.len, atom);
    range.size = hi >= r.size ? VK_WHOLE_SIZE : hi - range.offset;
    if (d->FlushMappedMemoryRanges(d->device, 1, &range) != VK_SUCCESS)
        TextNote("staging ring flush failed");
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

std::atomic<uint32_t> g_prewarmedK{0};

// Called with no lock held, after the text config changed.
void MaybePrewarm()
{
    const auto cfg = TextSnapshot();
    if (!cfg || !cfg->font || cfg->mode < TextUpscale) {
        g_prewarmedK = 0;
        return;
    }
    if (g_prewarmedK.exchange(cfg->k) == cfg->k)
        return;
    std::lock_guard<std::mutex> dl(g_devLock);
    for (auto& kv : g_devs)
        PrewarmText(kv.second, cfg->k);
}

// No GPU work may still use p.
void FreeTextPage(Dev* d, TextPage& p)
{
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

// A 128-wide upload while text pages are on, or a re-upload of a page shown in HD. Called with no lock held; t_copy is
// free to use. Pages are read rows-first: a texture that is not text costs about 4 KB of reads.
TextResult InspectText(Dev* d, VkImage dstImage, const Img& img, const Staged& s, const std::shared_ptr<TextPage>& existing)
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
        bool same = existing->h == s.h && safemem::CopyRows(t_copy.data(), s.src, s.h, rowBytes, rowBytes, s.pitch);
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
    if (spent >= kTextFrameCapUs) {
        g_tc.budget++;
        g_tc.vanilla++;
        return TextResult::NotText;
    }
    const bool quick = spent >= TextBudgetUs() && cfg->mode == TextGlyphs;
    const uint32_t probe = std::min<uint32_t>(8, s.h);
    uint8_t* levels = t_levels.data();
    if (!safemem::CopyRows(t_copy.data(), s.src, probe, rowBytes, rowBytes, s.pitch) ||
        !ToLevels(font, t_copy.data(), probe, bgra, levels) ||
        (s.h > probe && (!safemem::CopyRows(t_copy.data() + probe * rowBytes, s.src + probe * s.pitch, s.h - probe, rowBytes, rowBytes,
                                            s.pitch) ||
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

    const uint32_t k = cfg->k;
    auto vanilla = [&](const char* why) {
        TextNote(why);
        g_tc.vanilla++;
        TextSpent(d, t0);
        return TextResult::Done;
    };
    if (!d->setLoaderData || !d->CmdClearColorImage)
        return vanilla("no layer command buffers on this device");
    if (img.viewed)
        return vanilla("a view of the image existed before the upload");
    if (s.f != VK_FORMAT_R8G8B8A8_UNORM && s.f != VK_FORMAT_B8G8R8A8_UNORM)
        return vanilla("format is not 8-bit UNORM RGBA or BGRA");
    if ((img.usage & ~kPlainUsage) || !(img.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || (img.flags & ~kPlainFlags))
        return vanilla("image is not a plain sampled texture");
    if (img.tiling != VK_IMAGE_TILING_OPTIMAL || img.sharing != VK_SHARING_MODE_EXCLUSIVE)
        return vanilla("image is not optimal-tiled and exclusive");
    if (kPageW * k > d->maxSide || s.h * k > d->maxSide)
        return vanilla("HD size is over the device's image limit");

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
void Inspect(Dev* d, VkCommandBuffer cmd, VkBuffer srcBuffer, VkImage dstImage, VkImageLayout layout, uint32_t count,
             const VkBufferImageCopy* r)
{
    const bool log = g_cfg.log;
    const bool swap = g_cfg.enabled && (g_regCount.load(std::memory_order_relaxed) > 0 || !g_cfg.promote.empty());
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
        if (InspectText(d, dstImage, img, staged, textPage) == TextResult::Done)
            return;

    bool wantExact = false, wantMask = false;
    // Learned prefix states of every exact key of this size, when all of them are known.
    const size_t prefixBytes = PrefixBytes(rowBytes, h);
    uint64_t prefixStates[kMaxPrefixKeys];
    size_t prefixCount = 0;
    bool prefixKnown = true;
    auto notePrefix = [&](const Key& k) {
        if (k.match == AlphaMask || !prefixKnown)
            return;
        auto it = g_prefixes.find(k.hash);
        if (it == g_prefixes.end() || it->second.first != prefixBytes || prefixCount == kMaxPrefixKeys)
            prefixKnown = false;
        else
            prefixStates[prefixCount++] = it->second.second;
    };
    if (swap && !promo && !live) {
        std::lock_guard<std::mutex> lk(g_regLock);
        for (auto& e : g_entries) {
            if (e->key.width != w || e->key.height != h || !FormatAccepts(e->key.format, f))
                continue;
            (e->key.match == AlphaMask ? wantMask : wantExact) = true;
            notePrefix(e->key);
        }
        for (const PromoteKey& p : g_cfg.promote)
            if (p.key.width == w && p.key.height == h && FormatAccepts(p.key.format, f)) {
                (p.key.match == AlphaMask ? wantMask : wantExact) = true;
                notePrefix(p.key);
            }
    }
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
    if (exactOnly && prefixKnown && prefixCount) {
        const uint32_t rows = (uint32_t)(prefixBytes / rowBytes);
        if (safemem::CopyRows(t_copy.data(), src, rows, rowBytes, rowBytes, pitch)) {
            const uint64_t state = Fnv(kFnvOffset, t_copy.data(), prefixBytes);
            bool possible = false;
            for (size_t i = 0; i < prefixCount && !possible; ++i)
                possible = prefixStates[i] == state;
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
        return PromotedUpload(d, cmd, dstImage, promo, exact, mask, w, h, f);

    if (logThis) {
        uint64_t k = Fnv(kFnvOffset, &w, 4);
        k = Fnv(k, &h, 4);
        k = Fnv(k, &f, 4);
        k = Fnv(k, &exact, 8);
        const uint32_t seen = Sighting(k, kRepeatLogs, w);
        if (seen > 1)
            Log("texswap: upload again %ux%u fmt=%d exact=%016llx image=%p (sighting %u)", w, h, (int)f,
                (unsigned long long)exact, (void*)dstImage, seen);
        if (seen == 1) {
            Log("texswap: upload %ux%u fmt=%d exact=%016llx mask=%016llx pitch=%zu mem=0x%x us=%lld image=%p uploads=%u", w,
                h, (int)f, (unsigned long long)exact, (unsigned long long)mask, pitch, (unsigned)mem.flags, us,
                (void*)dstImage, img.uploads);
            bool dump = false;
            {
                std::lock_guard<std::mutex> lk(g_logLock);
                if (g_dumps < g_cfg.dump && bpp == 4 && w <= kMaxDumpSide && h <= kMaxDumpSide && w >= g_cfg.dumpMin && h >= g_cfg.dumpMin) {
                    g_dumps++;
                    dump = true;
                }
            }
            if (dump)
                Dump(t_copy.data(), bytes, w, h, f, exact);
        }
    }

    if (live) {
        if (exact == live->exact) {
            // The game uploads the remembered pixels again: keep what the registry asks for.
            std::lock_guard<std::mutex> rl(g_regLock);
            Entry* want = Desired(w, h, f, exact, mask);
            const uint32_t shown = want && WriteHit1x(d, *want, staged, us) ? want->id : 0;
            std::lock_guard<std::mutex> lk(d->lock);
            AddRec(d, cmd, live, layout, kRecLayout | kRecShown, shown);
            return;
        }
        DropLive(d, dstImage);
        live.reset();
        if (!swap)
            return;
        std::lock_guard<std::mutex> lk(g_regLock);
        for (auto& e : g_entries)
            if (e->key.width == w && e->key.height == h && FormatAccepts(e->key.format, f))
                (e->key.match == AlphaMask ? wantMask : wantExact) = true;
        for (const PromoteKey& p : g_cfg.promote)
            if (p.key.width == w && p.key.height == h && FormatAccepts(p.key.format, f))
                (p.key.match == AlphaMask ? wantMask : wantExact) = true;
    }
    if (!wantExact && !wantMask)
        return;

    std::lock_guard<std::mutex> lk(g_regLock);
    if (!maskDone) {
        // Same lock as the match, so a mask key added meanwhile is seen; a match keeps the mask hash for later registry changes.
        bool need = false;
        auto check = [&](const Key& k) {
            if (k.width == w && k.height == h && FormatAccepts(k.format, f))
                need = need || k.match == AlphaMask || k.hash == exact;
        };
        for (auto& e : g_entries)
            check(e->key);
        for (const PromoteKey& p : g_cfg.promote)
            check(p.key);
        if (need)
            mask = MaskHash(t_copy.data(), bytes);
    }
    Entry* hit = Desired(w, h, f, exact, mask);
    bool matched = hit != nullptr;
    for (auto& e : g_entries)
        matched = matched || KeyMatches(e->key, w, h, f, exact, mask);
    const uint32_t pk = PromoteScale(w, h, f, exact, mask);
    if (!matched && !pk) {
        countMiss();
        return;
    }
    if (g_prefixes.size() < kMaxPrefixes) {
        auto learn = [&](const Key& k) {
            if (k.match != AlphaMask && KeyMatches(k, w, h, f, exact, mask))
                g_prefixes[k.hash] = {prefixBytes, prefixState};
        };
        for (auto& e : g_entries)
            learn(e->key);
        for (const PromoteKey& p : g_cfg.promote)
            learn(p.key);
    }
    if (bpp != 4)
        return;
    const uint32_t k = pk >= kMinScale ? pk : (hit && hit->scale > 1 ? hit->scale : 1);
    bool noHd = false;
    if (k >= kMinScale && Promote(d, cmd, dstImage, k, hit, exact, mask, us, &noHd))
        return;
    const uint32_t shown = hit && WriteHit1x(d, *hit, staged, us) ? hit->id : 0;
    // Live writes into the game's image use its tracked layout, which only plain sampled textures keep simple.
    const bool plain = !(img.usage & ~kPlainUsage) && img.sharing == VK_SHARING_MODE_EXCLUSIVE && img.tiling == VK_IMAGE_TILING_OPTIMAL;
    if (!plain)
        HdNote("texture cannot change while the game runs:", "image is not a plain optimal-tiled exclusive texture", w, h);
    if (g_cfg.enabled)
        if (auto lv = MakeLive(d, dstImage, w, h, f, exact, mask, nullptr, !plain, noHd)) {
            std::lock_guard<std::mutex> lk2(d->lock);
            AddRec(d, cmd, lv, layout, kRecLayout | kRecShown, shown);
        }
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
        for (auto& p : op.pages)
            if (p->inflight)
                p->inflight--;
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

struct Work {
    std::shared_ptr<Live> live;
    uint32_t id;
    Staging st;
    VkImage target;
    uint32_t tw, th;
    VkImageLayout layout;
    bool hd;
};

// Runs inside the app's vkQueueSubmit, before its batches: the queue is externally synchronised by the app here, and
// every command buffer submitted earlier is ordered before the layer's write.
void Pump(Dev* d, VkQueue queue)
{
    std::lock_guard<std::mutex> ol(d->opLock);
    if (!d->ops.empty())
        PollOps(d);
    const uint64_t gen = g_regGen.load();
    if (d->seenGen.load() == gen && !d->retry.load())
        return;
    d->seenGen = gen;
    d->retry = false;
    if (!d->setLoaderData) {
        if (d->liveCount.load())
            LiveNote("no loader callback for layer command buffers", 0, 0);
        return;
    }
    uint32_t family = UINT32_MAX;
    std::vector<std::shared_ptr<Live>>& lives = d->pumpLives;
    lives.clear();
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto qi = d->queues.find(queue);
        if (qi != d->queues.end())
            family = qi->second;
        try {
            lives.reserve(d->lives.size());
            for (auto& kv : d->lives)
                lives.push_back(kv.second);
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
    if (lives.empty())
        return;
    if (family == UINT32_MAX) {
        d->retry = true;
        return;
    }

    std::vector<Work> work;
    {
        std::lock_guard<std::mutex> rl(g_regLock);
        for (auto& lv : lives) {
            Entry* want = Desired(lv->w, lv->h, lv->format, lv->exact, lv->mask);
            const uint32_t id = want ? want->id : 0;
            Work wk{lv, id, {}, VK_NULL_HANDLE, lv->w, lv->h, VK_IMAGE_LAYOUT_UNDEFINED, false};
            bool gaveUp = false, wait = false;
            {
                std::lock_guard<std::mutex> lk(d->lock);
                if (lv->failed || lv->shown == id)
                    continue;
                if (lv->promo) {
                    const Promo& p = *lv->promo;
                    if (!p.active || !p.hd) {
                        lv->failed = true;
                        continue;
                    }
                    wait = !p.uploadSubmitted || p.uploadQueue != queue;
                    wk.hd = true;
                    wk.target = p.hd;
                    wk.tw = p.w;
                    wk.th = p.h;
                } else {
                    wait = lv->layout == VK_IMAGE_LAYOUT_UNDEFINED || lv->layout == VK_IMAGE_LAYOUT_PREINITIALIZED || lv->queue != queue;
                    wk.target = lv->game;
                    wk.layout = lv->layout;
                }
                if (wait) {
                    gaveUp = ++lv->waits >= kMaxLiveWaits;
                    lv->failed = gaveUp;
                    d->retry = d->retry || !gaveUp;
                }
            }
            if (gaveUp)
                LiveNote(wk.hd ? "the game did not use the HD image's queue" : "the texture's layout stayed unknown on this queue",
                         lv->w, lv->h);
            if (wait)
                continue;
            const char* why = want ? MakeStaging(d, wk.tw, wk.th, want->rgba.data(), want->artW, want->artH, IsBgra8(lv->format), &wk.st)
                                   : MakeStaging(d, wk.tw, wk.th, lv->orig.data(), lv->w, lv->h, false, &wk.st);
            if (why) {
                LiveNote(why, lv->w, lv->h);
                std::lock_guard<std::mutex> lk(d->lock);
                lv->failed = true;
                continue;
            }
            try {
                work.push_back(wk);
            } catch (...) {
                FreeStaging(d, wk.st);
                d->retry = true;
            }
        }
    }
    if (work.empty())
        return;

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
        op.lives.reserve(work.size());
    } catch (...) {
        why = why ? why : "out of memory";
    }
    if (!why) {
        for (auto& wk : work) {
            if (wk.hd)
                RecordWrite(d, op.cmd, wk.target, wk.tw, wk.th, wk.st.buf, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
            else
                RecordWrite(d, op.cmd, wk.target, wk.tw, wk.th, wk.st.buf, wk.layout, wk.layout, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            VK_ACCESS_MEMORY_WRITE_BIT);
            op.staging.push_back(wk.st);
            op.lives.push_back(wk.live);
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
        op.staging.clear();
        op.lives.clear();
        for (auto& wk : work)
            FreeStaging(d, wk.st);
        if (op.cmd)
            d->FreeCommandBuffers(d->device, op.pool, 1, &op.cmd);
        if (op.fence)
            d->DestroyFence(d->device, op.fence, nullptr);
        {
            std::lock_guard<std::mutex> lk(d->lock);
            for (auto& wk : work)
                wk.live->failed = true;
        }
        LiveNote(why, work[0].live->w, work[0].live->h);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& wk : work) {
            wk.live->shown = wk.id;
            wk.live->inflight++;
            wk.live->waits = 0;
        }
    }
    try {
        d->ops.push_back(std::move(op));
    } catch (...) {
        // Cannot track the fence: wait here once rather than free objects the GPU may still use.
        d->WaitForFences(d->device, 1, &op.fence, VK_TRUE, 2000000000ull);
        FreeOp(d, op);
    }
    d->opsInFlight = (uint32_t)d->ops.size();
    for (auto& wk : work) {
        g_liveWrites++;
        if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
            Log("texswap: live change of %p (%ux%u): shows %s%s at %s", (void*)wk.live->game, wk.live->w, wk.live->h,
                wk.id ? "id " : "the game's pixels", wk.id ? std::to_string(wk.id).c_str() : "", wk.hd ? "HD" : "the texture's size");
    }
}

// Clear, copy of the composed lines, and the move to SHADER_READ_ONLY for each write, batched per step. The previous
// contents are discarded; ALL_COMMANDS as first scope orders the write after earlier samples of a rewritten page.
void RecordTextWrites(Dev* d, VkCommandBuffer cmd, const std::vector<TextWrite>& work, std::vector<VkImageMemoryBarrier>& bars,
                      std::vector<VkBufferImageCopy>& regions)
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
    for (const TextWrite& w : work) {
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

// Runs inside the app's vkQueueSubmit, before its batches, like Pump. First uploads of new pages all go out here, since
// the app's batches may sample them; rewrites after a look change share the frame budget and wait when it is spent.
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
    std::vector<std::shared_ptr<TextPage>> dead, stale;
    uint32_t family = UINT32_MAX;
    bool retry = false;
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
            const bool sweep = d->textSeenLook.load() != look || d->textRetry.load();
            d->textRetry = false;
            if (sweep) {
                try {
                    stale.reserve(d->textPages.size());
                    for (auto& kv : d->textPages)
                        if (kv.second->uploaded && !kv.second->queued && kv.second->look != look)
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
        d->textRetry = true;
        return;
    }
    for (auto& w : queued) {
        if (w.page->dead.load()) {
            ReleaseSpan(d, w.span);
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
    if (!why && d->BeginCommandBuffer(op.cmd, &bi) != VK_SUCCESS)
        why = "command buffer begin failed";
    if (!why) {
        RecordTextWrites(d, op.cmd, work, bars, regions);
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

void TextLogTick()
{
    const uint64_t now = GetTickCount64();
    uint64_t next = g_textLogNext.load(std::memory_order_relaxed);
    if (now < next || !g_textLogNext.compare_exchange_strong(next, now + perf::IntervalMs()))
        return;
    if (next == 0)
        return;
    const uint64_t cur[13] = {g_tc.seen,     g_tc.text,     g_tc.notText,  g_tc.blank,  g_tc.promoted, g_tc.shared,
                              g_tc.vanilla,  g_tc.budget,   g_tc.glyphs,   g_tc.unknown, g_tc.rewrites, g_tc.freed,
                              g_tc.quick};
    uint64_t dl[13];
    bool any = false;
    for (int i = 0; i < 13; ++i) {
        dl[i] = cur[i] - g_textLogged[i];
        any = any || dl[i];
        g_textLogged[i] = cur[i];
    }
    const unsigned long long slowest = perf::Take(g_tc.minuteSlowestUs), readUs = perf::Take(g_tc.readUs),
                             composeUs = perf::Take(g_tc.composeUs), slotUs = perf::Take(g_tc.slotUs),
                             imageUs = perf::Take(g_tc.imageUs), pumpUs = perf::Take(g_tc.pumpUs),
                             allocUs = perf::Take(g_tc.allocUs);
    const uint64_t blocks = g_tc.blockAllocs.load(), rings = g_tc.ringInits.load(), slots = g_tc.slotAdds.load();
    const unsigned long long dBlocks = blocks - g_textLoggedAllocs[0], dRings = rings - g_textLoggedAllocs[1],
                             dSlots = slots - g_textLoggedAllocs[2];
    g_textLoggedAllocs[0] = blocks;
    g_textLoggedAllocs[1] = rings;
    g_textLoggedAllocs[2] = slots;
    if (any)
        Log("texswap: text pages in the last minute: %llu seen, %llu text, %llu not text, %llu blank, %llu promoted, %llu shared, "
            "%llu left as drawn (%llu over the frame cap), %llu upscaled first, %llu glyphs, %llu unknown cells, %llu rewritten, %llu freed; slowest "
            "%llu us (session %lld us)",
            (unsigned long long)dl[0], (unsigned long long)dl[1], (unsigned long long)dl[2], (unsigned long long)dl[3],
            (unsigned long long)dl[4], (unsigned long long)dl[5], (unsigned long long)dl[6], (unsigned long long)dl[7],
            (unsigned long long)dl[12], (unsigned long long)dl[8], (unsigned long long)dl[9], (unsigned long long)dl[10],
            (unsigned long long)dl[11], slowest, (long long)g_tc.slowestUs.load());
    if (any || pumpUs || dBlocks || dRings || dSlots)
        Log("texswap: text page phases in the last minute, max us: read and levels %llu, slot %llu, compose %llu, image %llu, "
            "submit pass %llu; allocations: %llu rings, %llu pool blocks, %llu slots, max %llu us",
            readUs, slotUs, composeUs, imageUs, pumpUs, dRings, dBlocks, dSlots, allocUs);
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
            d->retry = true;
        }
    }
}

bool LiveBusy(Dev* d)
{
    return d->opsInFlight.load(std::memory_order_relaxed) ||
           (d->liveCount.load(std::memory_order_relaxed) &&
            (d->seenGen.load(std::memory_order_relaxed) != g_regGen.load(std::memory_order_relaxed) ||
             d->retry.load(std::memory_order_relaxed)));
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

VKAPI_ATTR VkResult VKAPI_CALL H_CreateBuffer(VkDevice device, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a,
                                              VkBuffer* out)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->CreateBuffer(device, ci, a, out);
    // wgpu's upload staging buffers are MAP_WRITE|COPY_SRC, which is TRANSFER_SRC alone in Vulkan.
    if (r == VK_SUCCESS && ci->usage == VK_BUFFER_USAGE_TRANSFER_SRC_BIT) {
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

VKAPI_ATTR VkResult VKAPI_CALL H_CreateImage(VkDevice device, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a,
                                             VkImage* out)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->CreateImage(device, ci, a, out);
    if (r == VK_SUCCESS && (ci->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        Img i;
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
        try {
            d->imgs[*out] = i;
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
    {
        std::lock_guard<std::mutex> lk(d->lock);
        d->imgs.erase(image);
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

VKAPI_ATTR void VKAPI_CALL H_CmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout layout,
                                                  uint32_t n, const VkBufferImageCopy* regions)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return;
    if (n && regions)
        try {
            Inspect(d, cmd, src, dst, layout, n, regions);
        } catch (...) {
        }
    d->CmdCopyBufferToImage(cmd, src, dst, layout, n, regions);
}

template <bool Khr>
VKAPI_ATTR void VKAPI_CALL H_CmdCopyBufferToImage2(VkCommandBuffer cmd, const VkCopyBufferToImageInfo2* info)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return;
    if (info && info->regionCount && info->pRegions && !info->pRegions[0].pNext) {
        const VkBufferImageCopy2& r2 = info->pRegions[0];
        VkBufferImageCopy r{r2.bufferOffset, r2.bufferRowLength, r2.bufferImageHeight, r2.imageSubresource, r2.imageOffset,
                            r2.imageExtent};
        try {
            Inspect(d, cmd, info->srcBuffer, info->dstImage, info->dstImageLayout, info->regionCount, &r);
        } catch (...) {
        }
    }
    (Khr ? d->CmdCopyBufferToImage2KHR : d->CmdCopyBufferToImage2)(cmd, info);
}

// Layout changes of live images at their game-side size, recorded per command buffer and applied at submit.
template <typename GetImage>
void TrackBarriers(Dev* d, VkCommandBuffer cmd, uint32_t n, GetImage get)
{
    std::lock_guard<std::mutex> lk(d->lock);
    for (uint32_t i = 0; i < n; ++i) {
        VkImage image;
        VkImageLayout layout;
        get(i, &image, &layout);
        auto it = d->lives.find(image);
        if (it != d->lives.end() && it->second->tracked)
            AddRec(d, cmd, it->second, layout, kRecLayout);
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
    if (ni && pi && d->trackCount.load(std::memory_order_relaxed))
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
    if (info && info->imageMemoryBarrierCount && info->pImageMemoryBarriers && d->trackCount.load(std::memory_order_relaxed))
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
    return d->BeginCommandBuffer(cmd, info);
}

// Each submit starts a new text frame budget and writes queued text pages ahead of the app's batches.
void TextSubmit(Dev* d, VkQueue queue)
{
    if (!g_textActive.load(std::memory_order_relaxed) && !d->textCount.load(std::memory_order_relaxed) &&
        !d->textDeadCount.load(std::memory_order_relaxed) && !d->textIdleWork.load(std::memory_order_relaxed))
        return;
    d->textFrameUs.store(0, std::memory_order_relaxed);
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
        TextSubmit(d, queue);
        if (LiveBusy(d))
            Pump(d, queue);
        if (d->recCount.load(std::memory_order_relaxed) && submits) {
            std::lock_guard<std::mutex> lk(d->lock);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferCount; ++c)
                    ApplyRecs(d, queue, submits[i].pCommandBuffers[c]);
        }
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
        TextSubmit(d, queue);
        if (LiveBusy(d))
            Pump(d, queue);
        if (d->recCount.load(std::memory_order_relaxed) && submits) {
            std::lock_guard<std::mutex> lk(d->lock);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferInfoCount; ++c)
                    ApplyRecs(d, queue, submits[i].pCommandBufferInfos[c].commandBuffer);
        }
    } catch (...) {
    }
    return (Khr ? d->QueueSubmit2KHR : d->QueueSubmit2)(queue, n, submits, fence);
}

struct HookEntry {
    const char* name;
    PFN_vkVoidFunction hook;
    bool swapOnly;
};

void* NextOf(Dev* d, const char* name)
{
#define CG_TS_NEXT_OF(n) if (!strcmp(name, "vk" #n)) return (void*)d->n;
    CG_TS_NEXT(CG_TS_NEXT_OF)
#undef CG_TS_NEXT_OF
    return nullptr;
}

#define CG_TS_HOOK(n, fn) {"vk" #n, (PFN_vkVoidFunction)&fn, false}
#define CG_TS_SWAP_HOOK(n, fn) {"vk" #n, (PFN_vkVoidFunction)&fn, true}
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
    CG_TS_HOOK(CmdCopyBufferToImage, H_CmdCopyBufferToImage),
    CG_TS_HOOK(CmdCopyBufferToImage2, H_CmdCopyBufferToImage2<false>),
    CG_TS_HOOK(CmdCopyBufferToImage2KHR, H_CmdCopyBufferToImage2<true>),
    CG_TS_SWAP_HOOK(CreateImageView, H_CreateImageView),
    CG_TS_SWAP_HOOK(DestroyImageView, H_DestroyImageView),
    CG_TS_SWAP_HOOK(CmdPipelineBarrier, H_CmdPipelineBarrier),
    CG_TS_SWAP_HOOK(CmdPipelineBarrier2, H_CmdPipelineBarrier2<false>),
    CG_TS_SWAP_HOOK(CmdPipelineBarrier2KHR, H_CmdPipelineBarrier2<true>),
    CG_TS_SWAP_HOOK(BeginCommandBuffer, H_BeginCommandBuffer),
    CG_TS_SWAP_HOOK(QueueSubmit, H_QueueSubmit),
    CG_TS_SWAP_HOOK(QueueSubmit2, H_QueueSubmit2<false>),
    CG_TS_SWAP_HOOK(QueueSubmit2KHR, H_QueueSubmit2<true>),
};
#undef CG_TS_HOOK
#undef CG_TS_SWAP_HOOK

} // namespace

State Current() { return (State)g_state.load(); }

#ifdef CG_TEST
static void LoadSeed();
#endif

void OnCreateDevice(void* key, VkDevice device, PFN_vkGetDeviceProcAddr gdpa, PFN_vkSetDeviceLoaderData setLoaderData,
                    const VkPhysicalDeviceProperties& props, const VkPhysicalDeviceMemoryProperties& mem)
{
    std::call_once(g_cfgOnce, ReadConfig);
    if (!g_cfg.enabled && !g_cfg.log)
        return;
    auto* d = new (std::nothrow) Dev();
    if (!d)
        return;
    d->device = device;
    d->atom = props.limits.nonCoherentAtomSize;
    d->maxSide = props.limits.maxImageDimension2D;
    d->memProps = mem;
    d->setLoaderData = setLoaderData;
#define CG_TS_LOAD(n) d->n = (PFN_vk##n)gdpa(device, "vk" #n);
    CG_TS_NEXT(CG_TS_LOAD)
#undef CG_TS_LOAD
    {
        std::lock_guard<std::mutex> lk(g_devLock);
        g_devs[key] = d;
        RefreshOneDev();
    }
    g_state = g_cfg.enabled ? (g_cfg.log ? OnWithLog : On) : LogOnly;
    Log("texswap: upload hooks on (swap=%d log=%d dump=%u copy2=%d map2=%d promote=%zu live=%d)", g_cfg.enabled, g_cfg.log, g_cfg.dump,
        d->CmdCopyBufferToImage2 != nullptr || d->CmdCopyBufferToImage2KHR != nullptr,
        d->MapMemory2 != nullptr || d->MapMemory2KHR != nullptr, g_cfg.promote.size(),
        g_cfg.enabled && setLoaderData != nullptr && d->QueueSubmit != nullptr);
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
        for (auto& t : d->textSlots) {
            d->DestroyFence(d->device, t.fence, nullptr);
            d->DestroyCommandPool(d->device, t.pool, nullptr);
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
            g_liveBytes -= kv.second->orig.size();
        d->lives.clear();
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
    Log("texswap: device closed; %llu uploads inspected, %llu replaced, %llu promoted to HD, %llu HD images freed with their "
        "image, %zu at device close, %llu live writes",
        (unsigned long long)g_uploads.load(), (unsigned long long)g_replaced.load(), (unsigned long long)g_promoted.load(),
        (unsigned long long)g_hdFreed.load(), atClose, (unsigned long long)g_liveWrites.load());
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
        if (h.swapOnly && !g_cfg.enabled)
            return nullptr;
        // Only where the next layer has the function too.
        return NextOf(d, name) ? h.hook : nullptr;
    }
    return nullptr;
}

uint32_t Add(const Key* key, const void* rgba, uint32_t width, uint32_t height, uint32_t stride, const char* name)
{
    const char* label = name && *name ? name : "unnamed";
    if (Current() < On) {
        if (!g_refusalLogged.exchange(true))
            Log("texswap: refused '%s': texture swap is off (overlay.ini [texswap] enabled=1, then restart the game)", label);
        return 0;
    }
    if (!key || !rgba || key->width == 0 || key->height == 0 || key->width > kMaxSide || key->height > kMaxSide ||
        key->match > AlphaMask)
        return 0;
    const VkFormat f = (VkFormat)key->format;
    if (key->format != 0 && !IsRgba8(f) && !IsBgra8(f))
        return 0;
    uint32_t scale = 1;
    if (width != key->width || height != key->height) {
        scale = width / key->width;
        if (width % key->width || height % key->height || height / key->height != scale || scale < kMinScale ||
            scale > kMaxScale || width > kMaxSide || height > kMaxSide) {
            Log("texswap: refused '%s': art %ux%u is not %u to %u times %ux%u on both sides, within %u", label, width, height,
                kMinScale, kMaxScale, key->width, key->height, kMaxSide);
            return 0;
        }
    }
    const size_t row = size_t(width) * 4;
    if (stride != 0 && stride < row)
        return 0;
    const size_t pitch = stride ? stride : row, bytes = row * height;
    std::unique_ptr<Entry> e;
    try {
        e = std::make_unique<Entry>();
        e->name = label;
        e->rgba.resize(bytes);
    } catch (...) {
        return 0;
    }
    e->key = *key;
    e->artW = width;
    e->artH = height;
    e->scale = scale;
    for (uint32_t y = 0; y < height; ++y)
        memcpy(e->rgba.data() + y * row, static_cast<const uint8_t*>(rgba) + y * pitch, row);
    std::lock_guard<std::mutex> lk(g_regLock);
    if (g_regBytes + bytes > kMaxRegistryBytes) {
        Log("texswap: refused '%s': replacement memory limit reached", label);
        return 0;
    }
    e->id = g_nextId++;
    g_regBytes += bytes;
    Log("texswap: registered '%s' for %ux%u fmt=%u %s=%016llx art %ux%u (id %u)", label, key->width, key->height, key->format,
        key->match == AlphaMask ? "mask" : "exact", (unsigned long long)key->hash, width, height, e->id);
    const uint32_t id = e->id;
    try {
        g_entries.push_back(std::move(e));
    } catch (...) {
        g_regBytes -= bytes;
        return 0;
    }
    g_regCount = (uint32_t)g_entries.size();
    g_regGen++;
    return id;
}

void Remove(uint32_t id)
{
    std::lock_guard<std::mutex> lk(g_regLock);
    for (auto it = g_entries.begin(); it != g_entries.end(); ++it) {
        if ((*it)->id != id)
            continue;
        Log("texswap: removed '%s' (id %u) after %llu replacements", (*it)->name.c_str(), id, (unsigned long long)(*it)->hits);
        g_regBytes -= (*it)->rgba.size();
        g_entries.erase(it);
        g_regCount = (uint32_t)g_entries.size();
        g_regGen++;
        return;
    }
}

uint8_t Enable(uint32_t id, uint8_t on)
{
    std::lock_guard<std::mutex> lk(g_regLock);
    for (auto& e : g_entries)
        if (e->id == id) {
            if (e->enabled != (on != 0)) {
                e->enabled = on != 0;
                g_regGen++;
            }
            return 1;
        }
    return 0;
}

uint8_t GetInfo(uint32_t id, Info* out)
{
    if (!out)
        return 0;
    std::lock_guard<std::mutex> lk(g_regLock);
    for (auto& e : g_entries)
        if (e->id == id) {
            out->hits = e->hits;
            out->enabled = e->enabled ? 1 : 0;
            out->lastFormat = e->lastFormat;
            return 1;
        }
    return 0;
}

uint8_t GetShown(uint32_t id, Shown* out)
{
    if (!out)
        return 0;
    *out = Shown{};
    std::lock_guard<std::mutex> rl(g_regLock);
    const Entry* e = nullptr;
    for (auto& x : g_entries)
        if (x->id == id)
            e = x.get();
    if (!e)
        return 0;
    std::lock_guard<std::mutex> dl(g_devLock);
    for (auto& kv : g_devs) {
        Dev* d = kv.second;
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& li : d->lives) {
            const Live& lv = *li.second;
            if (!KeyMatches(e->key, lv.w, lv.h, lv.format, lv.exact, lv.mask))
                continue;
            out->loaded = 1;
            const uint32_t scale = lv.promo ? lv.promo->k : 1;
            const Entry* want = Desired(lv.w, lv.h, lv.format, lv.exact, lv.mask);
            if (lv.shown == id)
                out->scale = std::max(out->scale, scale);
            else if (!lv.failed && want == e)
                out->pending = 1;
            if (!lv.promo && lv.noHd)
                out->flags |= kShownNoHd;
            if (want && want != e)
                out->flags |= kShownOther;
        }
    }
    return 1;
}

namespace {

bool TextAllowed(const char* what)
{
    if (Current() >= On)
        return true;
    if (!g_textRefusalLogged.exchange(true))
        Log("texswap: refused %s: texture swap is off (overlay.ini [texswap] enabled=1, then restart the game)", what);
    return false;
}

bool GlyphsFit(const textpage::Glyphs& g, const textpage::Font& f)
{
    const size_t kk = size_t(g.k) * g.k;
    return g.half.size() == size_t(f.halfCount) * textpage::kHalfW * textpage::kCellH * kk &&
           g.full.size() == size_t(f.fullCount) * textpage::kFullW * textpage::kCellH * kk;
}

// Called with g_textLock held. A new look rewrites pages already shown; a scale change alone does not.
void PublishText(std::shared_ptr<TextCfg> next, bool newLook)
{
    next->gen = ++g_textGen;
    if (newLook)
        next->look = next->gen;
    g_textLook = next->look;
    g_textActive = next->mode != TextOff && next->font != nullptr;
    g_textCfg = std::move(next);
}

std::shared_ptr<TextCfg> CopyCfgLocked()
{
    return std::make_shared<TextCfg>(g_textCfg ? *g_textCfg : TextCfg{});
}

const char* ModeName(uint32_t mode)
{
    switch (mode) {
    case TextCount: return "counted only";
    case TextUpscale: return "upscaled";
    case TextGlyphs: return "drawn with HD glyphs";
    default: return "off";
    }
}

} // namespace

uint8_t SetTextFont(const TextFont* f)
{
    if (f && !TextAllowed("the text font"))
        return 0;
    std::shared_ptr<textpage::Font> font;
    if (f) {
        if (f->size != sizeof(TextFont) && f->size != offsetof(TextFont, halfLen))
            return 0;
        if (f->size == sizeof(TextFont) &&
            (f->halfLen < uint64_t(f->halfCount) * textpage::kHalfW * textpage::kCellH ||
             f->fullLen < uint64_t(f->fullCount) * textpage::kFullW * textpage::kCellH)) {
            Log("texswap: text font refused (glyph tables shorter than their counts)");
            return 0;
        }
        const char* why = nullptr;
        try {
            font = std::make_shared<textpage::Font>();
            why = textpage::BuildFont(*font, f->palette, f->half, f->halfCount, f->full, f->fullCount);
        } catch (...) {
            why = "out of memory";
        }
        if (why) {
            Log("texswap: text font refused (%s)", why);
            return 0;
        }
    }
    try {
        std::lock_guard<std::mutex> lk(g_textLock);
        auto next = CopyCfgLocked();
        next->font = font;
        if (!font || (next->glyphs && !GlyphsFit(*next->glyphs, *font)))
            next->glyphs.reset();
        PublishText(std::move(next), true);
    } catch (...) {
        return 0;
    }
    if (f)
        Log("texswap: text font set (%u half-width, %u full-width glyphs)", f->halfCount, f->fullCount);
    else
        Log("texswap: text font cleared");
    MaybePrewarm();
    return 1;
}

uint8_t SetTextGlyphs(const TextGlyphSet* g)
{
    if (g && !TextAllowed("text glyphs"))
        return 0;
    const auto cur = TextSnapshot();
    const std::shared_ptr<const textpage::Font> font = cur ? cur->font : nullptr;
    std::shared_ptr<textpage::Glyphs> gl;
    if (g) {
        if ((g->size != sizeof(TextGlyphSet) && g->size != offsetof(TextGlyphSet, halfLen)) || !font ||
            g->scale < textpage::kMinScale || g->scale > textpage::kMaxScale)
            return 0;
        const size_t kk = size_t(g->scale) * g->scale;
        if (g->size == sizeof(TextGlyphSet) &&
            (g->halfLen < uint64_t(font->halfCount) * textpage::kHalfW * textpage::kCellH * kk ||
             g->fullLen < uint64_t(font->fullCount) * textpage::kFullW * textpage::kCellH * kk)) {
            Log("texswap: text glyphs refused (tables shorter than the font's glyphs at %ux)", g->scale);
            return 0;
        }
        if ((size_t(font->halfCount) * textpage::kHalfW + size_t(font->fullCount) * textpage::kFullW) * textpage::kCellH * kk >
            kMaxGlyphBytes) {
            Log("texswap: text glyphs refused (over %zu MB at %ux)", kMaxGlyphBytes >> 20, g->scale);
            return 0;
        }
        const char* why = nullptr;
        try {
            gl = std::make_shared<textpage::Glyphs>();
            why = textpage::BuildGlyphs(*gl, *font, g->scale, g->ramp, g->half, g->full);
        } catch (...) {
            why = "out of memory";
        }
        if (why) {
            Log("texswap: text glyphs refused (%s)", why);
            return 0;
        }
    }
    try {
        std::lock_guard<std::mutex> lk(g_textLock);
        if (g && (!g_textCfg || g_textCfg->font != font))
            return 0;
        auto next = CopyCfgLocked();
        next->glyphs = gl;
        PublishText(std::move(next), true);
    } catch (...) {
        return 0;
    }
    if (g)
        Log("texswap: text glyphs set at %ux", g->scale);
    else
        Log("texswap: text glyphs cleared");
    return 1;
}

uint8_t SetTextMode(uint32_t mode, uint32_t scale)
{
    if (mode > TextGlyphs || (mode >= TextUpscale && (scale < textpage::kMinScale || scale > textpage::kMaxScale)))
        return 0;
    if (mode != TextOff && !TextAllowed("text pages"))
        return 0;
    try {
        std::lock_guard<std::mutex> lk(g_textLock);
        const uint32_t oldMode = g_textCfg ? g_textCfg->mode : TextOff, oldK = g_textCfg ? g_textCfg->k : 0;
        if (oldMode == mode && (mode < TextUpscale || oldK == scale))
            return 1;
        auto next = CopyCfgLocked();
        next->mode = mode;
        if (mode >= TextUpscale)
            next->k = scale;
        PublishText(std::move(next), mode != oldMode);
    } catch (...) {
        return 0;
    }
    if (mode >= TextUpscale)
        Log("texswap: text pages %s at %ux", ModeName(mode), scale);
    else
        Log("texswap: text pages %s", ModeName(mode));
    MaybePrewarm();
    return 1;
}

uint8_t GetTextStats(TextStats* out)
{
    if (!out)
        return 0;
    TextStats s{};
    s.size = sizeof(TextStats);
    if (const auto cfg = TextSnapshot()) {
        s.mode = cfg->mode;
        s.scale = cfg->k;
        s.glyphScale = cfg->glyphs ? cfg->glyphs->k : 0;
        s.fontLoaded = cfg->font ? 1 : 0;
    }
    s.seen = g_tc.seen;
    s.text = g_tc.text;
    s.notText = g_tc.notText;
    s.promoted = g_tc.promoted;
    s.shared = g_tc.shared;
    s.vanilla = g_tc.vanilla;
    s.glyphs = g_tc.glyphs;
    s.unknown = g_tc.unknown;
    s.rewrites = g_tc.rewrites;
    s.freed = g_tc.freed;
    s.slowestUs = (uint64_t)std::max<int64_t>(0, g_tc.slowestUs.load());
    {
        std::lock_guard<std::mutex> lk(g_devLock);
        for (auto& kv : g_devs) {
            s.alive += kv.second->textCount.load();
            s.hdKb += (uint32_t)(kv.second->hdBytes.load() >> 10);
        }
    }
    *out = s;
    return 1;
}

#ifdef CG_TEST
void TextInternals(uint64_t out[8])
{
    out[0] = g_tc.ringBytes;
    out[1] = g_tc.ringFull;
    out[2] = g_tc.blockAllocs;
    out[3] = g_tc.blockFrees;
    out[4] = g_tc.slotWaits;
    out[5] = g_tc.deferred;
    out[6] = out[7] = 0;
    std::lock_guard<std::mutex> lk(g_devLock);
    for (auto& kv : g_devs) {
        std::lock_guard<std::mutex> rl(kv.second->resLock);
        for (auto& r : kv.second->rings)
            out[6] += r.map ? 1 : 0;
        out[7] += kv.second->textSlots.size();
    }
}
#endif

#ifdef CG_TEST
// CHAOSGATE_TEXSWAP_SEED names a folder of WxH-exact|mask-hash[-fmtN][-hdK].rgba files; -hdK files hold K-times art.
static void LoadSeed()
{
    wchar_t dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_SEED", dir, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((std::wstring(dir) + L"\\*.rgba").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE)
        return;
    do {
        Key k{};
        wchar_t kind[8] = L"";
        unsigned long long hash = 0;
        unsigned fmt = 0;
        int got = swscanf(fd.cFileName, L"%ux%u-%5[a-z]-%16llx-fmt%u", &k.width, &k.height, kind, &hash, &fmt);
        if (got < 4 || (wcscmp(kind, L"exact") != 0 && wcscmp(kind, L"mask") != 0))
            continue;
        k.match = kind[0] == L'm' ? AlphaMask : Exact;
        k.hash = hash;
        k.format = got == 5 ? fmt : 0;
        uint32_t scale = 1;
        if (const wchar_t* hd = wcsstr(fd.cFileName, L"-hd"))
            scale = wcstoul(hd + 3, nullptr, 10);
        std::wstring path = std::wstring(dir) + L"\\" + fd.cFileName;
        FILE* fp = _wfopen(path.c_str(), L"rb");
        if (!fp)
            continue;
        if (!k.width || !k.height || scale < 1 || scale > kMaxScale || k.width * scale > kMaxSide || k.height * scale > kMaxSide) {
            fclose(fp);
            continue;
        }
        std::vector<uint8_t> px(size_t(k.width) * scale * k.height * scale * 4);
        size_t read = fread(px.data(), 1, px.size(), fp);
        fclose(fp);
        if (read == px.size() && read)
            Add(&k, px.data(), k.width * scale, k.height * scale, 0, ToUtf8(fd.cFileName).c_str());
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}
#endif

} // namespace cg::texswap
