#include "texswap_pack.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <list>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "log.h"
#include "texswap_bc.h"
#include "texswap_core.h"

namespace cg::texswap::core {
namespace {

constexpr uint32_t kMaxPacks = 4;
constexpr uint32_t kMaxRows = 20000;
constexpr uint64_t kMaxFileBytes = uint64_t(32) << 30;
constexpr size_t kCacheBytes = size_t(64) << 20;
constexpr size_t kMaxQueued = 64;
constexpr int kReadTries = 3;
// After a low-memory drop the pack's loads wait this long; a row dropped this many times in a row fails.
constexpr ULONGLONG kLowMemoryWaitMs = 1500;
constexpr uint8_t kMaxLowMemoryDrops = 5;

const char* Plural(uint64_t n) { return n == 1 ? "" : "s"; }

struct Row {
    StreamTexture atlas{};
    Entry entry;
    // Under g_regLock.
    bool learned = false, failed = false;
};

struct SizeInfo {
    uint32_t rows = 0, learned = 0;
    std::unordered_set<uint64_t> states;
};

struct Pack {
    uint32_t handle = 0;
    // Leaf lock. Held for every read, so closing never frees a handle a read still uses.
    std::mutex fileLock;
    HANDLE file = INVALID_HANDLE_VALUE;
    // Fixed after open, except Row::learned/failed and SizeInfo, which change under g_regLock.
    std::vector<Row> rows;
    std::unordered_multimap<uint64_t, uint32_t> byHash;
    std::unordered_map<uint64_t, SizeInfo> sizes;
    std::atomic<bool> closed{false}, readErrorLogged{false}, lowMemoryLogged{false};
    std::atomic<uint64_t> loads{0}, decodes{0}, decodeNs{0};
    // GetTickCount64 time before which no load of this pack is queued.
    std::atomic<ULONGLONG> retryAt{0};
    // Consecutive low-memory drops per row.
    std::unique_ptr<std::atomic<uint8_t>[]> lowDrops;
    ~Pack() { CloseFile(true); }
    // Without wait, a read in progress keeps the handle and closes it when it ends (closed is set first).
    void CloseFile(bool wait)
    {
        std::unique_lock<std::mutex> lk(fileLock, std::defer_lock);
        if (wait)
            lk.lock();
        else if (!lk.try_lock())
            return;
        if (file != INVALID_HANDLE_VALUE)
            CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
    }
};

// Under g_regLock. Never destroyed: uploads can still be inspected during static destruction.
auto& g_packs = *new std::vector<std::shared_ptr<Pack>>;
// Open packs by handle, so a close still releases the file when g_regLock cannot be taken after a fault. Leaf lock.
struct OpenPacks {
    std::mutex lock;
    std::vector<std::shared_ptr<Pack>> packs;
};
OpenPacks& g_open = *new OpenPacks;
uint32_t g_nextHandle = 1, g_nextRow = 1;
std::atomic<uint32_t> g_packCount{0};
std::atomic<uint64_t> g_ready{0};
// Latest low-memory wait end of any pack; the worker bumps g_ready once it passes, so waiting textures ask again.
std::atomic<ULONGLONG> g_retryAt{0};
std::atomic<size_t> g_streamLive{0};
std::atomic<uint64_t> g_loads{0}, g_hits{0}, g_misses{0}, g_evictions{0}, g_dropped{0}, g_failedLoads{0}, g_rejected{0};
std::atomic<uint64_t> g_decodes{0}, g_decodeNs{0}, g_decodeMaxNs{0};
#ifdef CG_TEST
std::atomic<uint32_t> g_readFaults{0};
#endif

// Lock order: g_regLock, then one of g_cache.lock, g_queue.lock and g_open.lock. Pack::fileLock is held alone.
// All outlive static destruction, as the worker may still run then.
uint64_t ArtKey(uint32_t id, uint32_t w, uint32_t h) { return (uint64_t(id) << 32) | (uint64_t(w) << 16) | h; }
// With the entry's pixel generation folded in, so art scaled before an Update is never shown after it.
uint64_t ArtKey(const Entry& e, uint32_t w, uint32_t h) { return ArtKey(e.id, w, h) ^ (uint64_t(e.artGen) * 0x9E3779B97F4A7C15ull); }

using Pixels = std::shared_ptr<const std::vector<uint8_t>>;

struct Cached {
    uint64_t key;
    // 0 for registry art scaled by the worker.
    uint32_t pack;
    Pixels px;
};
struct Cache {
    std::mutex lock;
    // Most recently used first.
    std::list<Cached> lru;
    std::unordered_map<uint64_t, std::list<Cached>::iterator> byKey;
    size_t bytes = 0;
    // Registry art the worker could not scale, by ArtKey.
    std::unordered_set<uint64_t> scaleFailed;
};
Cache& g_cache = *new Cache;

enum class Kind : uint8_t { Load, Scale, Drop };

struct Request {
    Kind kind = Kind::Load;
    std::shared_ptr<Pack> pack;
    uint64_t key = 0;
    // artW x artH: the row's art size; outW x outH: the size it is written at.
    uint32_t row = 0, artW = 0, artH = 0, outW = 0, outH = 0;
    StreamTexture atlas{};
    // Scale: the registry entry's art. Drop: pixels freed here, off the game's threads.
    Pixels art;
    std::vector<Pixels> drop;
};
struct Queue {
    std::mutex lock;
    std::condition_variable cv;
    std::deque<Request> items;
    // Keys queued or loading.
    std::unordered_set<uint64_t> pending;
    bool running = false;
};
Queue& g_queue = *new Queue;

uint64_t SizeKey(uint32_t w, uint32_t h) { return (uint64_t(w) << 32) | h; }

size_t CacheLimit() { return g_cfg.streamCacheBytes ? g_cfg.streamCacheBytes : kCacheBytes; }

// Null when the row fits a file of length bytes.
const char* RowProblem(const StreamTexture& row, uint64_t length)
{
    if (row.format != bc::kRgba8 && row.format != bc::kBc1 && row.format != bc::kBc3)
        return "unknown art format";
    if (row.reserved)
        return "reserved field is not 0";
    const char* fit = "size, art size or art offset do not fit the file";
    if (!row.width || row.width > kMaxSide || !row.height || row.height > kMaxSide || !row.artWidth || row.artWidth > kMaxSide ||
        !row.artHeight || row.artHeight > kMaxSide)
        return fit;
    if (uint64_t(row.width) * row.artHeight != uint64_t(row.height) * row.artWidth)
        return fit;
    const uint64_t bytes = bc::ArtBytes(row.format, row.artWidth, row.artHeight);
    const uint32_t block = bc::BlockBytes(row.format);
    if (!bytes || (block && row.offset % block))
        return "BC art is not in whole 4x4 blocks at a block-aligned offset";
    return row.offset <= length && bytes <= length - row.offset ? nullptr : fit;
}

std::wstring FromUtf8(const char* s)
{
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n <= 1)
        return {};
    std::wstring w(size_t(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w.data(), n) != n)
        return {};
    w.resize(size_t(n) - 1);
    return w;
}

uint32_t Refuse(const char* why)
{
    Log("texswap: texture pack refused (%s)", why);
    return 0;
}

struct Axis {
    uint32_t lo, hi, fraction, nearest;
};

Axis Sample(uint32_t out, uint32_t sourceSize, uint32_t destSize)
{
    const uint64_t center = uint64_t(2 * out + 1) * sourceSize;
    const int fixed = std::clamp(int(center * 128 / destSize) - 128, 0, int(sourceSize - 1) * 256);
    const auto lo = uint32_t(fixed >> 8);
    return {lo, std::min(lo + 1, sourceSize - 1), uint32_t(fixed & 255), std::min(sourceSize - 1, uint32_t(center / (2 * destSize)))};
}

// Colour bilinear, alpha nearest.
void Resize(const StreamTexture& row, const uint8_t* source, uint32_t width, uint32_t height, std::vector<uint8_t>& out)
{
    out.resize(size_t(width) * height * 4);
    if (width == row.artWidth && height == row.artHeight) {
        memcpy(out.data(), source, out.size());
        return;
    }
    std::vector<Axis> columns(width);
    for (uint32_t x = 0; x < width; ++x)
        columns[x] = Sample(x, row.artWidth, width);
    for (uint32_t y = 0; y < height; ++y) {
        const Axis sy = Sample(y, row.artHeight, height);
        const auto* top = source + size_t(sy.lo) * row.artWidth * 4;
        const auto* bottom = source + size_t(sy.hi) * row.artWidth * 4;
        const auto* nearest = source + size_t(sy.nearest) * row.artWidth * 4;
        for (uint32_t x = 0; x < width; ++x) {
            const Axis sx = columns[x];
            auto* dst = out.data() + (size_t(y) * width + x) * 4;
            for (int ch = 0; ch < 3; ++ch) {
                const uint32_t a = top[4 * sx.lo + ch] * (256 - sx.fraction) + top[4 * sx.hi + ch] * sx.fraction;
                const uint32_t b = bottom[4 * sx.lo + ch] * (256 - sx.fraction) + bottom[4 * sx.hi + ch] * sx.fraction;
                dst[ch] = uint8_t((a * (256 - sy.fraction) + b * sy.fraction + 32768) >> 16);
            }
            dst[3] = nearest[4 * sx.nearest + 3];
        }
    }
}

// Positional reads: the handle has no file pointer state shared with anyone else.
bool ReadAt(HANDLE file, uint64_t offset, uint8_t* out, size_t bytes, DWORD* error)
{
    while (bytes) {
        const DWORD chunk = DWORD(std::min<size_t>(bytes, size_t(1) << 30));
        OVERLAPPED ov{};
        ov.Offset = DWORD(offset);
        ov.OffsetHigh = DWORD(offset >> 32);
        DWORD read = 0;
        if (!ReadFile(file, out, chunk, &read, &ov)) {
            *error = GetLastError();
            return false;
        }
        if (!read) {
            *error = ERROR_HANDLE_EOF;
            return false;
        }
        offset += read;
        out += read;
        bytes -= read;
    }
    return true;
}

// Called with g_cache.lock held. The evicted pixels go to `freed`, released once the lock is let go: a render thread
// may be waiting for it.
void EvictLocked(size_t need, std::vector<Pixels>& freed)
{
    const size_t limit = CacheLimit();
    while (!g_cache.lru.empty() && g_cache.bytes + need > limit) {
        g_cache.bytes -= g_cache.lru.back().px->size();
        g_cache.byKey.erase(g_cache.lru.back().key);
        try {
            freed.push_back(std::move(g_cache.lru.back().px));
        } catch (...) {
        }
        g_cache.lru.pop_back();
        g_evictions++;
    }
}

// Called with g_cache.lock held. False when it could not be listed.
bool InsertLocked(uint64_t key, uint32_t pack, const Pixels& px, std::vector<Pixels>& freed)
{
    EvictLocked(px->size(), freed);
    g_cache.lru.push_front(Cached{key, pack, px});
    try {
        g_cache.byKey[key] = g_cache.lru.begin();
    } catch (...) {
        g_cache.lru.pop_front();
        return false;
    }
    g_cache.bytes += px->size();
    return true;
}

void LoadFailed(const Request& r, DWORD error)
{
    g_failedLoads++;
    {
        std::unique_lock<std::mutex> rl(g_regLock, std::defer_lock);
        if (LockRegistry(rl))
            r.pack->rows[r.row].failed = true;
    }
    if (!r.pack->readErrorLogged.exchange(true))
        Log("texswap: texture pack %u: art at offset %llu could not be read (error %lu); such textures stay as the game drew them",
            r.pack->handle, (unsigned long long)r.atlas.offset, (unsigned long)error);
}

bool LowMemory(DWORD error)
{
    return error == ERROR_OUTOFMEMORY || error == ERROR_NOT_ENOUGH_MEMORY || error == ERROR_NO_SYSTEM_RESOURCES ||
           error == ERROR_NONPAGED_SYSTEM_RESOURCES || error == ERROR_PAGED_SYSTEM_RESOURCES || error == ERROR_WORKING_SET_QUOTA ||
           error == ERROR_COMMITMENT_LIMIT;
}

enum class ReadResult { Done, Closed, Failed };

// Transient errors get kReadTries tries; end of file does not.
ReadResult ReadArt(Pack& pack, uint64_t offset, std::vector<uint8_t>& out, DWORD* error)
{
    for (int attempt = 0;; ++attempt) {
        if (attempt)
            Sleep(DWORD(20 * attempt));
        bool done = false;
        {
            std::lock_guard<std::mutex> lk(pack.fileLock);
            // A close that lost the lock to this thread left the handle open.
            if (pack.closed.load() && pack.file != INVALID_HANDLE_VALUE) {
                CloseHandle(pack.file);
                pack.file = INVALID_HANDLE_VALUE;
            }
            if (pack.file == INVALID_HANDLE_VALUE)
                return ReadResult::Closed;
            bool fault = false;
#ifdef CG_TEST
            fault = g_cfg.streamReadFaults && g_readFaults.fetch_add(1) < g_cfg.streamReadFaults;
            if (fault)
                *error = g_cfg.streamReadFaultError;
#endif
            done = !fault && ReadAt(pack.file, offset, out.data(), out.size(), error);
        }
        // A close during the read left the handle to this thread.
        if (pack.closed.load()) {
            pack.CloseFile(true);
            return ReadResult::Closed;
        }
        if (done)
            return ReadResult::Done;
        if (*error == ERROR_HANDLE_EOF || LowMemory(*error) || attempt + 1 >= kReadTries)
            return ReadResult::Failed;
    }
}

ULONGLONG LowMemoryWaitMs()
{
#ifdef CG_TEST
    if (g_cfg.lowMemoryWaitMs)
        return g_cfg.lowMemoryWaitMs;
#endif
    return kLowMemoryWaitMs;
}

// Low memory is not the row's fault: the pack's loads pause, and waiting textures ask again after the pause. A row
// dropped kMaxLowMemoryDrops times in a row fails. True when live passes must look again now.
bool LowMemoryDrop(const Request& r, DWORD error)
{
    g_dropped++;
    if (!r.pack->lowMemoryLogged.exchange(true))
        Log("texswap: texture pack %u: art skipped for now, low on memory (error %lu)", r.pack->handle, (unsigned long)error);
    if (r.pack->lowDrops[r.row].fetch_add(1) + 1 >= kMaxLowMemoryDrops) {
        r.pack->lowDrops[r.row] = 0;
        LoadFailed(r, error);
        return true;
    }
    const ULONGLONG at = GetTickCount64() + LowMemoryWaitMs();
    r.pack->retryAt = at;
    ULONGLONG cur = g_retryAt.load();
    while (cur < at && !g_retryAt.compare_exchange_weak(cur, at)) {
    }
    return false;
}

uint64_t NowNs()
{
    static const int64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart ? f.QuadPart : 1;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return uint64_t(t.QuadPart / freq) * 1000000000ull + uint64_t(t.QuadPart % freq) * 1000000000ull / uint64_t(freq);
}

void DecodeArt(Request& r, const std::vector<uint8_t>& packed, std::vector<uint8_t>& src)
{
    src.resize(size_t(r.atlas.artWidth) * r.atlas.artHeight * 4);
    const uint64_t t0 = NowNs();
    bc::Decode(r.atlas.format, packed.data(), r.atlas.artWidth, r.atlas.artHeight, src.data());
    const uint64_t ns = NowNs() - t0;
    r.pack->decodes++;
    r.pack->decodeNs += ns;
    g_decodes++;
    g_decodeNs += ns;
    uint64_t cur = g_decodeMaxNs.load();
    while (cur < ns && !g_decodeMaxNs.compare_exchange_weak(cur, ns)) {
    }
}

// True when live passes must look again.
bool Load(Request& r, std::vector<uint8_t>& src, std::vector<uint8_t>& packed, std::vector<uint8_t>& mid)
{
    if (r.pack->closed.load()) {
        g_dropped++;
        return true;
    }
#ifdef CG_TEST
    if (g_cfg.streamDelayMs)
        Sleep(g_cfg.streamDelayMs);
#endif
    std::shared_ptr<std::vector<uint8_t>> px;
    DWORD error = 0;
    try {
        const bool blocks = r.atlas.format != bc::kRgba8;
        std::vector<uint8_t>& raw = blocks ? packed : src;
        raw.resize(size_t(bc::ArtBytes(r.atlas.format, r.atlas.artWidth, r.atlas.artHeight)));
        switch (ReadArt(*r.pack, r.atlas.offset, raw, &error)) {
        case ReadResult::Closed:
            g_dropped++;
            return true;
        case ReadResult::Failed:
            break;
        case ReadResult::Done:
            // Decoded and scaled here, off the game's threads, to the size the live write uses.
            if (blocks)
                DecodeArt(r, packed, src);
            px = std::make_shared<std::vector<uint8_t>>();
            if (r.outW == r.artW && r.outH == r.artH) {
                Resize(r.atlas, src.data(), r.artW, r.artH, *px);
            } else {
                Resize(r.atlas, src.data(), r.artW, r.artH, mid);
                px->resize(size_t(r.outW) * r.outH * 4);
                if (!FillRows(px->data(), size_t(r.outW) * 4, r.outW, r.outH, mid.data(), r.artW, r.artH, false)) {
                    error = FillSizesOk(r.outW, r.outH, r.artW, r.artH) ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_DATA;
                    px.reset();
                }
            }
            break;
        }
    } catch (...) {
        px.reset();
        error = ERROR_OUTOFMEMORY;
    }
    if (!px && LowMemory(error)) {
        std::vector<uint8_t>().swap(src);
        std::vector<uint8_t>().swap(packed);
        std::vector<uint8_t>().swap(mid);
        return LowMemoryDrop(r, error);
    }
    if (!px) {
        LoadFailed(r, error);
        return true;
    }
    r.pack->lowDrops[r.row] = 0;
    r.pack->loads++;
    g_loads++;
    std::vector<Pixels> freed;
    std::lock_guard<std::mutex> lk(g_cache.lock);
    // Checked under the cache lock: CloseStreamPack sets closed before it purges.
    if (!r.pack->closed.load() && !g_cache.byKey.count(r.key))
        InsertLocked(r.key, r.pack->handle, px, freed);
    return true;
}

// Registry art at a ratio the game's threads must not resample. Always ends with live passes looking again.
void Scale(Request& r)
{
    std::shared_ptr<std::vector<uint8_t>> px;
    try {
        px = std::make_shared<std::vector<uint8_t>>(size_t(r.outW) * r.outH * 4);
        if (!FillRows(px->data(), size_t(r.outW) * 4, r.outW, r.outH, r.art->data(), r.artW, r.artH, false))
            px.reset();
    } catch (...) {
        px.reset();
    }
    r.art.reset();
    std::vector<Pixels> freed;
    std::lock_guard<std::mutex> lk(g_cache.lock);
    if (!px) {
        try {
            g_cache.scaleFailed.insert(r.key);
        } catch (...) {
        }
        return;
    }
    if (!g_cache.byKey.count(r.key) && !InsertLocked(r.key, 0, px, freed))
        try {
            g_cache.scaleFailed.insert(r.key);
        } catch (...) {
        }
}

void Worker()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::vector<uint8_t> src, packed, mid;
    for (;;) {
        bool ready = true;
        try {
            Request r;
            {
                std::unique_lock<std::mutex> lk(g_queue.lock);
                while (g_queue.items.empty()) {
                    const ULONGLONG at = g_retryAt.load(), now = GetTickCount64();
                    if (!at) {
                        g_queue.cv.wait(lk);
                    } else if (now >= at) {
                        ULONGLONG expected = at;
                        if (g_retryAt.compare_exchange_strong(expected, 0))
                            g_ready++;
                    } else {
                        g_queue.cv.wait_for(lk, std::chrono::milliseconds(at - now));
                    }
                }
                r = std::move(g_queue.items.front());
                g_queue.items.pop_front();
            }
            try {
                if (r.kind == Kind::Load)
                    ready = Load(r, src, packed, mid);
                else if (r.kind == Kind::Scale)
                    Scale(r);
                else
                    ready = false;
            } catch (...) {
            }
            r.drop.clear();
            r.art.reset();
            r.pack.reset();
            if (r.kind != Kind::Drop) {
                std::lock_guard<std::mutex> lk(g_queue.lock);
                g_queue.pending.erase(r.key);
            }
        } catch (...) {
        }
        if (ready)
            g_ready++;
    }
}

// Called with g_regLock held.
const Row* RowOf(const Entry& e, std::shared_ptr<Pack>* pack)
{
    for (auto& p : g_packs)
        if (p->handle == e.streamPack && e.streamRow < p->rows.size()) {
            *pack = p;
            return &p->rows[e.streamRow];
        }
    return nullptr;
}

// Called with g_queue.lock held. False when the worker cannot be started.
bool StartWorkerLocked()
{
    if (g_queue.running)
        return true;
    try {
        std::thread(Worker).detach();
    } catch (...) {
        return false;
    }
    g_queue.running = true;
    return true;
}

// A full queue turns the request away; the worker's next finished request moves the ready count, so the texture asks again.
void Post(Request&& r)
{
    std::lock_guard<std::mutex> lk(g_queue.lock);
    if (g_queue.pending.count(r.key))
        return;
    if (g_queue.items.size() >= kMaxQueued) {
        g_rejected++;
        return;
    }
    if (!StartWorkerLocked())
        return;
    const uint64_t key = r.key;
    try {
        g_queue.pending.insert(key);
        try {
            g_queue.items.push_back(std::move(r));
        } catch (...) {
            g_queue.pending.erase(key);
            throw;
        }
    } catch (...) {
        return;
    }
    g_queue.cv.notify_one();
}

// Called with g_regLock held.
void Enqueue(const Entry& e, uint32_t w, uint32_t h)
{
    std::shared_ptr<Pack> pack;
    const Row* row = RowOf(e, &pack);
    if (!row || row->failed || GetTickCount64() < pack->retryAt.load())
        return;
    Request r;
    r.pack = pack;
    r.key = ArtKey(e, w, h);
    r.row = e.streamRow;
    r.artW = e.artW;
    r.artH = e.artH;
    r.outW = w;
    r.outH = h;
    r.atlas = row->atlas;
    Post(std::move(r));
}

// Called with g_regLock held. The request holds the art, so removing the entry meanwhile frees nothing under the worker.
void EnqueueScale(const Entry& e, uint32_t w, uint32_t h)
{
    Request r;
    r.kind = Kind::Scale;
    r.key = ArtKey(e, w, h);
    r.art = e.rgba;
    r.artW = e.artW;
    r.artH = e.artH;
    r.outW = w;
    r.outH = h;
    Post(std::move(r));
}

// Frees px, and pack once nothing else holds it, on the worker; inline only when the worker cannot take them.
void DropOnWorker(std::vector<Pixels>& px, std::shared_ptr<Pack>& pack)
{
    Request r;
    r.kind = Kind::Drop;
    {
        std::lock_guard<std::mutex> lk(g_queue.lock);
        if (!StartWorkerLocked())
            return;
        r.drop.swap(px);
        r.pack.swap(pack);
        // Ahead of loads and scales, which can take tens of milliseconds each.
        try {
            g_queue.items.push_front(std::move(r));
        } catch (...) {
            r.drop.swap(px);
            r.pack.swap(pack);
            return;
        }
    }
    g_queue.cv.notify_one();
}

// Called with g_regLock held. Cached art of e at w x h, or null and a request is queued.
Pixels StreamPixels(const Entry& e, uint32_t w, uint32_t h)
{
    if (!IsStream(e) || !w || !h || w > kMaxSide || h > kMaxSide)
        return nullptr;
    {
        std::lock_guard<std::mutex> lk(g_cache.lock);
        auto it = g_cache.byKey.find(ArtKey(e, w, h));
        if (it != g_cache.byKey.end()) {
            g_cache.lru.splice(g_cache.lru.begin(), g_cache.lru, it->second);
            g_hits++;
            return it->second->px;
        }
    }
    g_misses++;
    Enqueue(e, w, h);
    return nullptr;
}

} // namespace

uint32_t OpenStreamPack(const char* path, const StreamTexture* rows, uint32_t count, uint32_t maxScale)
{
    EnsureConfig();
    if (g_backendFailed.load())
        return Refuse("texture swap is off after a fault");
    if (Current() < On)
        return Refuse("texture swap is off; overlay.ini [texswap] enabled=1, then restart the game");
    if (!path || !*path)
        return Refuse("no file name");
    if (!rows || !count)
        return Refuse("no textures");
    if (count > kMaxRows)
        return Refuse("more than 20000 textures");
    if (maxScale < kMinScale || maxScale > kMaxScale)
        return Refuse("scale is not 2 to 8");
    try {
        const std::wstring wide = FromUtf8(path);
        if (wide.empty())
            return Refuse("file name is not UTF-8");
        auto pack = std::make_shared<Pack>();
        pack->file = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (pack->file == INVALID_HANDLE_VALUE) {
            char why[64];
            snprintf(why, sizeof why, "file cannot be opened, error %lu", (unsigned long)GetLastError());
            return Refuse(why);
        }
        LARGE_INTEGER bytes{};
        if (!GetFileSizeEx(pack->file, &bytes) || bytes.QuadPart <= 0)
            return Refuse("file is empty");
        if (uint64_t(bytes.QuadPart) > kMaxFileBytes)
            return Refuse("file is over 32 GiB");
        pack->rows.reserve(count);
        pack->byHash.reserve(count);
        uint32_t skipped = 0, overScale = 0, blockRows = 0, topScale = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const StreamTexture& row = rows[i];
            char why[112];
            if (const char* problem = RowProblem(row, uint64_t(bytes.QuadPart))) {
                snprintf(why, sizeof why, "texture %u: %s", i, problem);
                return Refuse(why);
            }
            if (row.artWidth > uint64_t(row.width) * kMaxScale || row.artHeight > uint64_t(row.height) * kMaxScale) {
                overScale++;
                continue;
            }
            const auto range = pack->byHash.equal_range(row.hash);
            if (std::any_of(range.first, range.second, [&](const auto& kv) {
                    const StreamTexture& o = pack->rows[kv.second].atlas;
                    return o.width == row.width && o.height == row.height;
                })) {
                snprintf(why, sizeof why, "texture %u: listed twice", i);
                return Refuse(why);
            }
            const uint32_t cap = std::min(maxScale, kMaxSide / std::max(row.width, row.height));
            if (cap < kMinScale) {
                skipped++;
                continue;
            }
            // Each row at its own art's scale: the pack's top scale for all would cost up to 7x the memory for no detail.
            const uint32_t art = uint32_t(std::max((uint64_t(row.artWidth) + row.width - 1) / row.width,
                                                   (uint64_t(row.artHeight) + row.height - 1) / row.height));
            const uint32_t scale = std::clamp(art, kMinScale, cap);
            topScale = std::max(topScale, scale);
            blockRows += row.format != bc::kRgba8;
            Row r;
            r.atlas = row;
            r.entry.key = {row.width, row.height, kFmtRgba8, Exact, row.hash};
            r.entry.scale = scale;
            r.entry.artW = row.width * scale;
            r.entry.artH = row.height * scale;
            r.entry.name = "texture pack";
            r.entry.streamRow = uint32_t(pack->rows.size());
            pack->byHash.emplace(row.hash, r.entry.streamRow);
            pack->sizes[SizeKey(row.width, row.height)].rows++;
            pack->rows.push_back(std::move(r));
        }
        if (pack->rows.empty())
            return Refuse("no texture is 1024 or smaller with art up to 8x");
        pack->lowDrops.reset(new std::atomic<uint8_t>[pack->rows.size()]());
        std::unique_lock<std::mutex> lk(g_regLock, std::defer_lock);
        if (!LockRegistry(lk))
            return Refuse("texture swap is off after a fault");
        if (g_packs.size() >= kMaxPacks)
            return Refuse("four packs are open");
        if (!g_nextHandle || g_nextRow > kStreamIdBit - uint32_t(pack->rows.size()))
            return Refuse("too many textures registered this session");
        pack->handle = g_nextHandle++;
        for (Row& r : pack->rows) {
            r.entry.id = kStreamIdBit | g_nextRow++;
            r.entry.streamPack = pack->handle;
        }
        const uint32_t handle = pack->handle;
        const size_t usable = pack->rows.size(), sizes = pack->sizes.size();
        g_packs.push_back(pack);
        try {
            std::lock_guard<std::mutex> ol(g_open.lock);
            g_open.packs.push_back(pack);
        } catch (...) {
            g_packs.pop_back();
            return Refuse("out of memory");
        }
        g_packCount = uint32_t(g_packs.size());
        g_regGen++;
        lk.unlock();
        char blockNote[48] = "", overNote[48] = "";
        if (blockRows)
            snprintf(blockNote, sizeof blockNote, ", %u as BC blocks", blockRows);
        if (overScale)
            snprintf(overNote, sizeof overNote, "; %u texture%s with art over 8x skipped", overScale, Plural(overScale));
        Log("texswap: texture pack %u opened: %zu texture%s in %zu size%s, up to %ux, %llu MB of art%s%s%s", handle, usable, Plural(usable),
            sizes, Plural(sizes), topScale, (unsigned long long)(uint64_t(bytes.QuadPart) >> 20), blockNote, skipped ? "; textures over 1024 skipped" : "", overNote);
        return handle;
    } catch (...) {
        return Refuse("out of memory");
    }
}

void CloseStreamPack(uint32_t handle)
{
    std::shared_ptr<Pack> pack;
    {
        std::lock_guard<std::mutex> ol(g_open.lock);
        auto it = std::find_if(g_open.packs.begin(), g_open.packs.end(), [=](const auto& p) { return p->handle == handle; });
        if (it == g_open.packs.end())
            return;
        pack = *it;
        g_open.packs.erase(it);
    }
    bool listed = false;
    if (!g_backendFailed.load()) {
        std::unique_lock<std::mutex> lk(g_regLock, std::defer_lock);
        if (LockRegistry(lk)) {
            auto it = std::find(g_packs.begin(), g_packs.end(), pack);
            if (it != g_packs.end())
                g_packs.erase(it);
            g_packCount = uint32_t(g_packs.size());
            g_regGen++;
            listed = true;
        }
    }
    pack->closed = true;
    // Never waits for a read: this runs on the game's present thread at plugin unload.
    pack->CloseFile(false);
    if (!listed) {
        // The registry may be held by the faulted thread; the worker drops the pack's requests on its own.
        Log("texswap: texture pack %u file closed; texture swap is off after a fault", handle);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_queue.lock);
        for (auto it = g_queue.items.begin(); it != g_queue.items.end();) {
            if (it->pack != pack) {
                ++it;
                continue;
            }
            g_queue.pending.erase(it->key);
            it = g_queue.items.erase(it);
            g_dropped++;
        }
    }
    // Up to the whole cache (64 MB): freed on the worker, not on the present thread this runs on.
    std::vector<Pixels> freed;
    {
        std::lock_guard<std::mutex> lk(g_cache.lock);
        for (auto it = g_cache.lru.begin(); it != g_cache.lru.end();) {
            if (it->pack != handle) {
                ++it;
                continue;
            }
            g_cache.bytes -= it->px->size();
            g_cache.byKey.erase(it->key);
            try {
                freed.push_back(std::move(it->px));
            } catch (...) {
            }
            it = g_cache.lru.erase(it);
        }
    }
    const uint64_t decodes = pack->decodes.load();
    if (decodes)
        Log("texswap: texture pack %u closed after %llu load%s, %llu decoded at %.2f ms each", handle,
            (unsigned long long)pack->loads.load(), Plural(pack->loads.load()), (unsigned long long)decodes, double(pack->decodeNs.load()) / double(decodes) / 1e6);
    else
        Log("texswap: texture pack %u closed after %llu load%s", handle, (unsigned long long)pack->loads.load(), Plural(pack->loads.load()));
    DropOnWorker(freed, pack);
}

bool HasStreamPacks() { return g_packCount.load(std::memory_order_relaxed) != 0; }

bool StreamPackWants(uint32_t w, uint32_t h, uint32_t f, bool* allLearned)
{
    *allLearned = true;
    if (f != kFmtRgba8 || g_packs.empty())
        return false;
    bool any = false;
    for (auto& p : g_packs) {
        auto it = p->sizes.find(SizeKey(w, h));
        if (it == p->sizes.end())
            continue;
        any = true;
        *allLearned = *allLearned && it->second.learned == it->second.rows;
    }
    return any;
}

bool StreamPrefixPossible(uint32_t w, uint32_t h, uint64_t state)
{
    for (auto& p : g_packs) {
        auto it = p->sizes.find(SizeKey(w, h));
        if (it != p->sizes.end() && it->second.states.count(state))
            return true;
    }
    return false;
}

void LearnStreamPrefix(const Entry& e, uint64_t state)
{
    std::shared_ptr<Pack> pack;
    const Row* row = RowOf(e, &pack);
    if (!row || row->learned)
        return;
    try {
        SizeInfo& s = pack->sizes[SizeKey(e.key.width, e.key.height)];
        s.states.insert(state);
        s.learned++;
        pack->rows[e.streamRow].learned = true;
    } catch (...) {
    }
}

Entry* FindStreamArt(uint32_t w, uint32_t h, uint32_t f, uint64_t hash)
{
    if (f != kFmtRgba8)
        return nullptr;
    for (auto& p : g_packs) {
        const auto range = p->byHash.equal_range(hash);
        for (auto it = range.first; it != range.second; ++it) {
            Row& row = p->rows[it->second];
            if (row.atlas.width == w && row.atlas.height == h)
                return row.failed ? nullptr : &row.entry;
        }
    }
    return nullptr;
}

ArtState LiveArt(const Entry& e, uint32_t w, uint32_t h, ArtSrc* src)
{
    if (IsStream(e)) {
        if (!(src->px = StreamPixels(e, w, h)))
            return ArtState::Waiting;
        src->w = w;
        src->h = h;
        return ArtState::Ready;
    }
    if (!e.rgba || !FillSizesOk(w, h, e.artW, e.artH))
        return ArtState::Failed;
    if (CheapScale(w, h, e.artW, e.artH)) {
        src->px = e.rgba;
        src->w = e.artW;
        src->h = e.artH;
        return ArtState::Ready;
    }
    const uint64_t key = ArtKey(e, w, h);
    {
        std::lock_guard<std::mutex> lk(g_cache.lock);
        if (g_cache.scaleFailed.count(key))
            return ArtState::Failed;
        auto it = g_cache.byKey.find(key);
        if (it != g_cache.byKey.end()) {
            g_cache.lru.splice(g_cache.lru.begin(), g_cache.lru, it->second);
            src->px = it->second->px;
            src->w = w;
            src->h = h;
            return ArtState::Ready;
        }
    }
    EnqueueScale(e, w, h);
    return ArtState::Waiting;
}

void WantArt(const Entry& e, uint32_t w, uint32_t h)
{
    ArtSrc src;
    if (LiveArt(e, w, h, &src) != ArtState::Waiting)
        g_ready++;
}

uint64_t StreamReadyGen() { return g_ready.load(std::memory_order_relaxed); }

bool StreamLiveReserve(size_t bytes)
{
    size_t cur = g_streamLive.load();
    do {
        if (cur + bytes > kMaxStreamLiveBytes)
            return false;
    } while (!g_streamLive.compare_exchange_weak(cur, cur + bytes));
    return true;
}

void StreamLiveRelease(size_t bytes) { g_streamLive -= bytes; }

#ifdef CG_TEST
void StreamStats(uint64_t out[8])
{
    out[0] = g_loads;
    out[1] = g_hits;
    out[2] = g_misses;
    out[3] = g_evictions;
    out[4] = g_dropped;
    out[5] = g_failedLoads;
    out[6] = g_rejected;
    std::lock_guard<std::mutex> lk(g_cache.lock);
    out[7] = g_cache.bytes;
}

void StreamDecodeStats(uint64_t out[3])
{
    out[0] = g_decodes;
    out[1] = g_decodeNs;
    out[2] = g_decodeMaxNs;
}
#endif

} // namespace cg::texswap::core
