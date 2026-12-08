#include "texswap.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#include "log.h"
#include "safemem.h"

namespace cg::texswap {
namespace {

constexpr uint32_t kMaxSide = 2048;
constexpr size_t kMaxRegistryBytes = size_t(64) << 20;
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

constexpr uint64_t kFnvOffset = 0xCBF29CE484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001B3ull;

template <typename T> void* DispatchKey(T handle) { return *reinterpret_cast<void**>(handle); }

struct Config {
    bool enabled = false;
    bool log = false;
    uint32_t dump = 0;
    uint32_t dumpMin = 0;
    bool forceNonCoherent = false;
};

Config g_cfg;
std::once_flag g_cfgOnce;
std::atomic<int32_t> g_state{Off};

void ReadConfig()
{
    std::wstring ini = HomeDir() + L"\\overlay.ini";
    g_cfg.enabled = GetPrivateProfileIntW(L"texswap", L"enabled", 0, ini.c_str()) == 1;
    g_cfg.log = GetPrivateProfileIntW(L"texswap", L"log", 0, ini.c_str()) == 1;
    UINT dump = GetPrivateProfileIntW(L"texswap", L"dump", 0, ini.c_str());
    g_cfg.dump = g_cfg.log ? (dump > kMaxDumps ? kMaxDumps : dump) : 0;
    // Smallest side worth dumping; text pages are 128 wide and would use up the dump budget.
    g_cfg.dumpMin = GetPrivateProfileIntW(L"texswap", L"dump_min", 0, ini.c_str());
#ifdef CG_TEST
    // Runs the flush path on coherent memory.
    wchar_t v[4] = L"";
    GetEnvironmentVariableW(L"CHAOSGATE_TEXSWAP_TEST_NONCOHERENT", v, 4);
    g_cfg.forceNonCoherent = v[0] == L'1';
#endif
}

#define CG_TS_NEXT(X) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(MapMemory2) X(MapMemory2KHR) X(UnmapMemory) X(UnmapMemory2) \
    X(UnmapMemory2KHR) X(CreateBuffer) X(DestroyBuffer) X(BindBufferMemory) X(BindBufferMemory2) X(BindBufferMemory2KHR) \
    X(CreateImage) X(DestroyImage) X(CmdCopyBufferToImage) X(CmdCopyBufferToImage2) X(CmdCopyBufferToImage2KHR) \
    X(FlushMappedMemoryRanges) X(CreateImageView) X(DestroyImageView) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(GetBufferMemoryRequirements) X(CmdPipelineBarrier)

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

// A game image whose views are built on a layer-owned HD image. The HD image leaves SHADER_READ_ONLY_OPTIMAL
// only inside the layer's own barriers, so its layout needs no tracking.
struct Promo {
    struct Staging {
        VkBuffer buf;
        VkDeviceMemory mem;
    };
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
    uint32_t views = 0, reuploads = 0;
};

struct Dev {
    VkDevice device = VK_NULL_HANDLE;
    VkDeviceSize atom = 1;
    uint32_t maxSide = 4096;
    VkPhysicalDeviceMemoryProperties memProps{};
#define CG_TS_DECLARE(n) PFN_vk##n n = nullptr;
    CG_TS_NEXT(CG_TS_DECLARE)
#undef CG_TS_DECLARE
    std::mutex lock;
    std::unordered_map<VkDeviceMemory, Mem> mems;
    std::unordered_map<VkBuffer, Buf> bufs;
    std::unordered_map<VkImage, Img> imgs;
    std::unordered_map<VkImage, std::shared_ptr<Promo>> promos;
    std::unordered_map<VkImageView, std::shared_ptr<Promo>> hdViews;
    std::atomic<uint32_t> promoCount{0};
};

std::mutex g_devLock;
std::unordered_map<void*, Dev*> g_devs;

Dev* FindDev(void* key)
{
    std::lock_guard<std::mutex> lk(g_devLock);
    auto it = g_devs.find(key);
    return it == g_devs.end() ? nullptr : it->second;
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
std::atomic<bool> g_refusalLogged{false};

std::mutex g_logLock;
std::unordered_map<uint64_t, uint32_t> g_seen;
std::unordered_map<uint32_t, uint32_t> g_perWidth;
int g_logLines = 0;
std::atomic<bool> g_logFull{false};
uint32_t g_dumps = 0;
std::atomic<int> g_swapLogs{0};
std::atomic<uint64_t> g_uploads{0}, g_replaced{0};
std::atomic<uint64_t> g_promoted{0}, g_hdFreed{0};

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

void HashCopy(const uint8_t* p, size_t n, bool alphaMask, uint64_t* exact, uint64_t* mask)
{
    uint64_t e = kFnvOffset, m = kFnvOffset;
    for (size_t i = 0; i < n; ++i)
        e = (e ^ p[i]) * kFnvPrime;
    if (alphaMask)
        for (size_t i = 3; i < n; i += 4)
            m = (m ^ (p[i] ? 1u : 0u)) * kFnvPrime;
    *exact = e;
    *mask = alphaMask ? m : 0;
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

// ---------------------------------------------------------------- HD promotion

thread_local std::vector<uint8_t> t_copy;

void HdNote(const char* what, const char* why, uint32_t w, uint32_t h)
{
    uint64_t k = Fnv(kFnvOffset, what, strlen(what));
    k = Fnv(k, why, strlen(why));
    k = Fnv(k, &w, 4);
    k = Fnv(k, &h, 4);
    if (FirstSighting(k))
        Log("texswap: %s %ux%u (%s)", what, w, h, why);
}

void HdFallback(const char* why, uint32_t w, uint32_t h) { HdNote("HD art not used; texture stays vanilla:", why, w, h); }

uint32_t MemType(const Dev* d, uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < d->memProps.memoryTypeCount && i < 32; ++i)
        if ((bits & (1u << i)) && (d->memProps.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

// Caller has removed p from every map, and the GPU no longer uses it.
void FreePromo(Dev* d, Promo& p)
{
    std::vector<Promo::Staging> staging;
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
    for (auto& s : staging) {
        if (s.buf)
            d->DestroyBuffer(d->device, s.buf, nullptr);
        if (s.mem)
            d->FreeMemory(d->device, s.mem, nullptr);
    }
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

// Returns null on success, else the reason; the buffer is owned by p from then on.
const char* AddStaging(Dev* d, Promo& p, const uint8_t* px, bool swapRb, VkBuffer* out)
{
    const size_t row = size_t(p.w) * 4, bytes = row * p.h;
    Promo::Staging s{VK_NULL_HANDLE, VK_NULL_HANDLE};
    auto undo = [&](const char* why) {
        if (s.buf)
            d->DestroyBuffer(d->device, s.buf, nullptr);
        if (s.mem)
            d->FreeMemory(d->device, s.mem, nullptr);
        return why;
    };
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d->CreateBuffer(d->device, &bi, nullptr, &s.buf) != VK_SUCCESS || !s.buf) {
        s.buf = VK_NULL_HANDLE;
        return undo("HD staging buffer creation failed");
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
        return undo("no host-visible memory for the HD staging buffer");
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (d->AllocateMemory(d->device, &ai, nullptr, &s.mem) != VK_SUCCESS || !s.mem) {
        s.mem = VK_NULL_HANDLE;
        return undo("HD staging memory allocation failed");
    }
    if (d->BindBufferMemory(d->device, s.buf, s.mem, 0) != VK_SUCCESS)
        return undo("HD staging memory bind failed");
    void* map = nullptr;
    if (d->MapMemory(d->device, s.mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS || !map)
        return undo("HD staging memory map failed");
    auto* dst = static_cast<uint8_t*>(map);
    if (!swapRb) {
        memcpy(dst, px, bytes);
    } else {
        // Staging may be write-combined: build each swapped row in cached memory, then copy it.
        uint8_t tmp[4 * kMaxSide];
        if (row > sizeof(tmp))
            return undo("HD art too wide");
        for (uint32_t y = 0; y < p.h; ++y) {
            const uint8_t* s0 = px + y * row;
            for (size_t x = 0; x < row; x += 4) {
                tmp[x] = s0[x + 2];
                tmp[x + 1] = s0[x + 1];
                tmp[x + 2] = s0[x];
                tmp[x + 3] = s0[x + 3];
            }
            memcpy(dst + y * row, tmp, row);
        }
    }
    if (!coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = s.mem;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        if (d->FlushMappedMemoryRanges(d->device, 1, &range) != VK_SUCCESS) {
            d->UnmapMemory(d->device, s.mem);
            return undo("HD staging flush failed");
        }
    }
    d->UnmapMemory(d->device, s.mem);
    {
        std::lock_guard<std::mutex> lk(d->lock);
        try {
            p.staging.push_back(s);
        } catch (...) {
            return undo("out of memory");
        }
    }
    *out = s.buf;
    return nullptr;
}

void RecordHdUpload(Dev* d, VkCommandBuffer cmd, const Promo& p, VkBuffer staging, VkImageLayout oldLayout)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = oldLayout;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = p.hd;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // A refresh must wait for earlier samples of the image, from any stage.
    const VkPipelineStageFlags first =
        oldLayout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    d->CmdPipelineBarrier(cmd, first, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {p.w, p.h, 1};
    d->CmdCopyBufferToImage(cmd, staging, p.hd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // ALL_COMMANDS is valid on any queue type and covers every shader stage that samples the view.
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                          &b);
}

constexpr VkImageUsageFlags kPlainUsage =
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
constexpr VkImageCreateFlags kPlainFlags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;

// Called with g_regLock held.
void Promote(Dev* d, VkCommandBuffer cmd, VkImage gameImg, Entry& e, uint64_t exact, long long us)
{
    const uint32_t gw = e.key.width, gh = e.key.height;
    Img img;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(gameImg);
        if (ii == d->imgs.end())
            return HdFallback("image no longer tracked", gw, gh);
        img = ii->second;
        if (img.viewed)
            return HdFallback("a view of the image existed before the upload", gw, gh);
        if (d->promos.count(gameImg))
            return HdFallback("image was promoted before", gw, gh);
    }
    if (!IsRgba8(img.format) && !IsBgra8(img.format))
        return HdFallback("format is not 8-bit RGBA or BGRA", gw, gh);
    if ((img.usage & ~kPlainUsage) || !(img.usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return HdFallback("image is not a plain sampled texture", gw, gh);
    if (img.flags & ~kPlainFlags)
        return HdFallback("image has create flags the layer does not copy", gw, gh);
    if (img.tiling != VK_IMAGE_TILING_OPTIMAL || img.sharing != VK_SHARING_MODE_EXCLUSIVE)
        return HdFallback("image is not optimal-tiled and exclusive", gw, gh);
    if (e.artW > d->maxSide || e.artH > d->maxSide)
        return HdFallback("HD size is over the device's image limit", gw, gh);

    std::shared_ptr<Promo> p;
    try {
        p = std::make_shared<Promo>();
        p->name = e.name;
    } catch (...) {
        return HdFallback("out of memory", gw, gh);
    }
    p->w = e.artW;
    p->h = e.artH;
    p->k = e.scale;
    p->format = img.format;
    p->usage = img.usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    p->content = exact;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    VkBuffer staging = VK_NULL_HANDLE;
    const char* why = CreateHdImage(d, img, *p);
    if (!why)
        why = AddStaging(d, *p, e.rgba.data(), IsBgra8(img.format), &staging);
    if (why) {
        FreePromo(d, *p);
        return HdFallback(why, gw, gh);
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
        return HdFallback(why, gw, gh);
    }
    RecordHdUpload(d, cmd, *p, staging, VK_IMAGE_LAYOUT_UNDEFINED);
    g_promoted++;
    e.hits++;
    e.lastFormat = (uint32_t)img.format;
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: promoted %ux%u fmt=%d %s=%016llx to %ux%u with '%s' (id %u, hit %llu, image=%p hd=%p, hash us=%lld, hd us=%lld)",
            gw, gh, (int)img.format, e.key.match == AlphaMask ? "mask" : "exact", (unsigned long long)e.key.hash, p->w, p->h,
            e.name.c_str(), e.id, (unsigned long long)e.hits, (void*)gameImg, (void*)p->hd, us, (long long)MicrosSince(t0));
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
        } else if (!p.staleLogged) {
            p.staleLogged = stale = true;
        }
    }
    if (dropped)
        HdNote("HD promotion dropped, texture stays vanilla: unreadable re-upload", why, w, h);
    if (stale)
        Log("texswap: HD image of %p (%ux%u) keeps its art after an upload it cannot follow (%s)", (void*)gameImg, w, h, why);
}

// Other content after the view exists refreshes the HD image with matching HD art, else a nearest upscale.
void InspectPromoted(Dev* d, VkCommandBuffer cmd, VkImage gameImg, const std::shared_ptr<Promo>& p, const uint8_t* src, uint32_t w,
                     uint32_t h, VkFormat f, size_t rowBytes, size_t pitch)
{
    const size_t bytes = rowBytes * h;
    if (bytes > kMaxHashBytes)
        return PromoUnreadable(d, *p, gameImg, "too large to hash", w, h);
    try {
        if (t_copy.size() < bytes)
            t_copy.resize(bytes);
    } catch (...) {
        return PromoUnreadable(d, *p, gameImg, "out of memory", w, h);
    }
    if (!safemem::CopyRows(t_copy.data(), src, h, rowBytes, rowBytes, pitch))
        return PromoUnreadable(d, *p, gameImg, "staging memory unreadable", w, h);
    uint64_t exact = 0, mask = 0;
    HashCopy(t_copy.data(), bytes, true, &exact, &mask);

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
    const Entry* hit = nullptr;
    for (auto& e : g_entries) {
        if (e->enabled && e->key.width == w && e->key.height == h && e->artW == p->w && e->artH == p->h &&
            FormatAccepts(e->key.format, f) && e->key.hash == (e->key.match == AlphaMask ? mask : exact)) {
            hit = e.get();
            break;
        }
    }
    std::vector<uint8_t> up;
    const uint8_t* px;
    bool swapRb;
    if (hit) {
        px = hit->rgba.data();
        swapRb = IsBgra8(f);
    } else {
        // The staged bytes are already in the image's channel order.
        try {
            up.resize(size_t(p->w) * p->h * 4);
        } catch (...) {
            return PromoUnreadable(d, *p, gameImg, "out of memory", w, h);
        }
        const uint32_t k = p->k;
        auto* t = reinterpret_cast<const uint32_t*>(t_copy.data());
        auto* o = reinterpret_cast<uint32_t*>(up.data());
        for (uint32_t y = 0; y < p->h; ++y)
            for (uint32_t x = 0; x < p->w; ++x)
                o[size_t(y) * p->w + x] = t[size_t(y / k) * w + x / k];
        px = up.data();
        swapRb = false;
    }
    VkBuffer staging = VK_NULL_HANDLE;
    if (const char* why = AddStaging(d, *p, px, swapRb, &staging))
        return PromoUnreadable(d, *p, gameImg, why, w, h);
    {
        std::lock_guard<std::mutex> lk(d->lock);
        p->content = exact;
        p->reuploads++;
    }
    RecordHdUpload(d, cmd, *p, staging, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: HD image of %p refreshed after a re-upload (exact=%016llx, %s)", (void*)gameImg, (unsigned long long)exact,
            hit ? hit->name.c_str() : "upscaled game pixels");
}

// Runs while the copy is being recorded: wgpu has already filled and flushed the staging buffer,
// and the GPU reads it only at the later vkQueueSubmit.
void Inspect(Dev* d, VkCommandBuffer cmd, VkBuffer srcBuffer, VkImage dstImage, uint32_t count, const VkBufferImageCopy* r)
{
    const bool log = g_cfg.log;
    const bool swap = g_cfg.enabled && g_regCount.load(std::memory_order_relaxed) > 0;
    const bool promoted = g_cfg.enabled && d->promoCount.load(std::memory_order_relaxed) > 0;
    if (!log && !swap && !promoted)
        return;
    g_uploads++;

    Img img;
    Buf buf;
    Mem mem;
    std::shared_ptr<Promo> promo;
    bool haveBuf = false, haveMem = false;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(dstImage);
        if (ii == d->imgs.end())
            return;
        img = ii->second;
        img.uploads = ++ii->second.uploads;
        if (promoted) {
            auto pi = d->promos.find(dstImage);
            if (pi != d->promos.end() && pi->second->active)
                promo = pi->second;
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
    if (promo) {
        if (bpp != 4)
            return fail("format not hashed");
        return InspectPromoted(d, cmd, dstImage, promo, src, w, h, f, rowBytes, pitch);
    }

    bool wantExact = false, wantMask = false;
    if (swap) {
        std::lock_guard<std::mutex> lk(g_regLock);
        for (auto& e : g_entries) {
            if (!e->enabled || e->key.width != w || e->key.height != h || !FormatAccepts(e->key.format, f))
                continue;
            (e->key.match == AlphaMask ? wantMask : wantExact) = true;
        }
    }
    if ((wantExact || wantMask) && img.misses >= kMaxMisses)
        wantExact = wantMask = false;
    const bool logThis = log && img.uploads <= kStreamedAfter && !g_logFull.load(std::memory_order_relaxed) &&
                         w <= kMaxLogSide && h <= kMaxLogSide && rowBytes * h <= kMaxHashBytes && WidthOpen(w);
    if (log && img.uploads == kStreamedAfter + 1 && FirstSighting(Fnv(kFnvOffset, &dstImage, sizeof(dstImage))))
        Log("texswap: image %p (%ux%u fmt=%d) is uploaded often; no longer hashed for the log", (void*)dstImage, w, h, (int)f);
    if (!logThis && !wantExact && !wantMask)
        return;

    // Staging can sit in uncached BAR memory: copy it once with wide loads, then hash the cached copy.
    const size_t bytes = rowBytes * h;
    if (bytes > kMaxHashBytes)
        return Skip("too large to hash", w, h, f, count);
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    if (t_copy.size() < bytes)
        t_copy.resize(bytes);
    if (!safemem::CopyRows(t_copy.data(), src, h, rowBytes, rowBytes, pitch))
        return Skip("staging memory unreadable", w, h, f, count);
    uint64_t exact = 0, mask = 0;
    HashCopy(t_copy.data(), bytes, bpp == 4, &exact, &mask);
    const long long us = (long long)MicrosSince(t0);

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
    if (!wantExact && !wantMask)
        return;

    std::lock_guard<std::mutex> lk(g_regLock);
    Entry* hit = nullptr;
    for (auto& e : g_entries) {
        if (e->enabled && e->key.width == w && e->key.height == h && FormatAccepts(e->key.format, f) &&
            e->key.hash == (e->key.match == AlphaMask ? mask : exact)) {
            hit = e.get();
            break;
        }
    }
    if (!hit) {
        std::lock_guard<std::mutex> lk2(d->lock);
        auto ii = d->imgs.find(dstImage);
        if (ii != d->imgs.end() && ++ii->second.misses == kMaxMisses && log)
            Log("texswap: image %p (%ux%u) matched no key %u times; no longer checked", (void*)dstImage, w, h, kMaxMisses);
        return;
    }
    if (hit->scale > 1)
        return Promote(d, cmd, dstImage, *hit, exact, us);

    if (!mem.coherent || g_cfg.forceNonCoherent) {
        const VkDeviceSize atom = d->atom ? d->atom : 1;
        VkDeviceSize lo = start / atom * atom, hi = (start + span + atom - 1) / atom * atom;
        VkDeviceSize size = hi - lo;
        if (lo < mem.mapOffset)
            return Skip("flush range below the mapping", w, h, f, count);
        if (hi > mem.mapOffset + mem.mapSize) {
            if (mem.mapOffset + mem.mapSize != mem.size)
                return Skip("flush range past the mapping", w, h, f, count);
            size = VK_WHOLE_SIZE;
        }
        if (!safemem::WriteRows(src, hit->rgba.data(), w, h, pitch, IsBgra8(f)))
            return Skip("staging memory not writable", w, h, f, count);
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = buf.memory;
        range.offset = lo;
        range.size = size;
        const VkResult fr = d->FlushMappedMemoryRanges(d->device, 1, &range);
        if (fr != VK_SUCCESS)
            Log("texswap: vkFlushMappedMemoryRanges failed (%d) for %ux%u", fr, w, h);
    } else if (!safemem::WriteRows(src, hit->rgba.data(), w, h, pitch, IsBgra8(f))) {
        return Skip("staging memory not writable", w, h, f, count);
    }
    hit->hits++;
    hit->lastFormat = (uint32_t)f;
    g_replaced++;
    if (g_swapLogs.fetch_add(1) < kMaxSwapLogs)
        Log("texswap: replaced %ux%u fmt=%d %s=%016llx with '%s' (id %u, hit %llu, mem=0x%x, hash us=%lld)", w, h, (int)f,
            hit->key.match == AlphaMask ? "mask" : "exact", (unsigned long long)hit->key.hash, hit->name.c_str(), hit->id,
            (unsigned long long)hit->hits, (unsigned)mem.flags, us);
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

VKAPI_ATTR void VKAPI_CALL H_DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* a)
{
    Dev* d = FindDev(DispatchKey(device));
    if (!d)
        return;
    std::shared_ptr<Promo> done;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        d->imgs.erase(image);
        auto pi = d->promos.find(image);
        if (pi != d->promos.end()) {
            pi->second->gameAlive = false;
            if (pi->second->views == 0)
                done = pi->second;
            d->promos.erase(pi);
            d->promoCount = (uint32_t)d->promos.size();
        }
    }
    d->DestroyImage(device, image, a);
    // The app destroys an image only after its last use, so the HD copy recorded with its upload has run.
    if (done) {
        FreePromo(d, *done);
        g_hdFreed++;
    }
}

// Null when a view of a promoted image can be built on the HD image as is.
const char* ViewMismatch(const Promo& p, const VkImageViewCreateInfo* ci)
{
    if (ci->flags != 0 || ci->viewType != VK_IMAGE_VIEW_TYPE_2D || ci->format != p.format)
        return "view type, format or flags differ";
    const VkImageSubresourceRange& r = ci->subresourceRange;
    if (r.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || r.baseMipLevel != 0 || r.baseArrayLayer != 0 ||
        (r.levelCount != 1 && r.levelCount != VK_REMAINING_MIP_LEVELS) ||
        (r.layerCount != 1 && r.layerCount != VK_REMAINING_ARRAY_LAYERS))
        return "view range is not mip 0, layer 0";
    for (auto* s = static_cast<const VkBaseInStructure*>(ci->pNext); s; s = s->pNext) {
        if (s->sType != VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO)
            return "view has an extension the layer does not know";
        if (reinterpret_cast<const VkImageViewUsageCreateInfo*>(s)->usage & ~p.usage)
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
    if (ci && out) {
        std::lock_guard<std::mutex> lk(d->lock);
        auto ii = d->imgs.find(ci->image);
        if (ii != d->imgs.end()) {
            ii->second.viewed = true;
            auto pi = d->promos.find(ci->image);
            if (pi != d->promos.end() && pi->second->active)
                p = pi->second;
        }
    }
    if (!p)
        return d->CreateImageView(device, ci, a, out);

    const char* why = ViewMismatch(*p, ci);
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
    std::shared_ptr<Promo> done;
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
    }
    d->DestroyImageView(device, view, a);
    if (done) {
        FreePromo(d, *done);
        g_hdFreed++;
    }
}

VKAPI_ATTR void VKAPI_CALL H_CmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout layout,
                                                  uint32_t n, const VkBufferImageCopy* regions)
{
    Dev* d = FindDev(DispatchKey(cmd));
    if (!d)
        return;
    if (n && regions)
        try {
            Inspect(d, cmd, src, dst, n, regions);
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
            Inspect(d, cmd, info->srcBuffer, info->dstImage, info->regionCount, &r);
        } catch (...) {
        }
    }
    (Khr ? d->CmdCopyBufferToImage2KHR : d->CmdCopyBufferToImage2)(cmd, info);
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
};
#undef CG_TS_HOOK
#undef CG_TS_SWAP_HOOK

} // namespace

State Current() { return (State)g_state.load(); }

#ifdef CG_TEST
static void LoadSeed();
#endif

void OnCreateDevice(void* key, VkDevice device, PFN_vkGetDeviceProcAddr gdpa, const VkPhysicalDeviceProperties& props,
                    const VkPhysicalDeviceMemoryProperties& mem)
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
#define CG_TS_LOAD(n) d->n = (PFN_vk##n)gdpa(device, "vk" #n);
    CG_TS_NEXT(CG_TS_LOAD)
#undef CG_TS_LOAD
    {
        std::lock_guard<std::mutex> lk(g_devLock);
        g_devs[key] = d;
    }
    g_state = g_cfg.enabled ? (g_cfg.log ? OnWithLog : On) : LogOnly;
    Log("texswap: upload hooks on (swap=%d log=%d dump=%u copy2=%d map2=%d)", g_cfg.enabled, g_cfg.log, g_cfg.dump,
        d->CmdCopyBufferToImage2 != nullptr || d->CmdCopyBufferToImage2KHR != nullptr,
        d->MapMemory2 != nullptr || d->MapMemory2KHR != nullptr);
#ifdef CG_TEST
    if (g_cfg.enabled)
        LoadSeed();
#endif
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
    }
    // The layer waited for the device to go idle before this call.
    std::vector<std::shared_ptr<Promo>> left;
    {
        std::lock_guard<std::mutex> lk(d->lock);
        for (auto& kv : d->promos)
            left.push_back(kv.second);
        for (auto& kv : d->hdViews)
            left.push_back(kv.second);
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
        "image, %zu at device close",
        (unsigned long long)g_uploads.load(), (unsigned long long)g_replaced.load(), (unsigned long long)g_promoted.load(),
        (unsigned long long)g_hdFreed.load(), atClose);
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
        return;
    }
}

uint8_t Enable(uint32_t id, uint8_t on)
{
    std::lock_guard<std::mutex> lk(g_regLock);
    for (auto& e : g_entries)
        if (e->id == id) {
            e->enabled = on != 0;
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
