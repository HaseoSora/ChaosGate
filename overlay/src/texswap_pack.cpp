#include "texswap_pack.h"
#include "texswap_core.h"

#include <algorithm>
#include <cstring>
#include <list>
#include <unordered_set>

namespace cg::texswap::core {
namespace {
constexpr uint32_t kMaxPacks = 4;
constexpr uint32_t kMaxRows = 20000;
constexpr uint64_t kMaxFileBytes = uint64_t(32) << 30;

struct Row {
    StreamTexture atlas;
    Entry entry;
};

struct Pack {
    uint32_t handle = 0;
    HANDLE file = INVALID_HANDLE_VALUE;
    std::unordered_multimap<uint64_t, Row> rows;
    std::unordered_set<uint64_t> sizes;
    ~Pack() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
};

std::vector<std::shared_ptr<Pack>> g_packs;
std::atomic<uint32_t> g_packCount{0};
uint32_t g_nextHandle = 1, g_nextRow = 1;
constexpr size_t kCacheBytes = size_t(64) << 20;
struct CachedArt {
    uint32_t id, pack;
    std::shared_ptr<const std::vector<uint8_t>> pixels;
};
std::mutex g_cacheLock;
std::list<CachedArt> g_cache; // Most recently used first.
size_t g_cachedBytes = 0;

uint64_t SizeKey(uint32_t width, uint32_t height) {
    return (uint64_t(width) << 32) | height;
}

bool ValidRow(const StreamTexture& row, uint64_t length) {
    if (!row.width || row.width > kMaxSide || !row.height || row.height > kMaxSide ||
        !row.artWidth || row.artWidth > kMaxSide || !row.artHeight || row.artHeight > kMaxSide)
        return false;
    if (uint64_t(row.width) * row.artHeight != uint64_t(row.height) * row.artWidth)
        return false;
    return row.offset <= length && uint64_t(row.artWidth) * row.artHeight * 4 <= length - row.offset;
}

struct Axis {
    uint32_t lo, hi, fraction, nearest;
};

Axis Sample(uint32_t out, uint32_t sourceSize, uint32_t destSize) {
    const uint64_t center = uint64_t(2 * out + 1) * sourceSize;
    const int fixed = std::clamp(int(center * 128 / destSize) - 128, 0, int(sourceSize - 1) * 256);
    const auto lo = uint32_t(fixed >> 8);
    return {lo, std::min(lo + 1, sourceSize - 1), uint32_t(fixed & 255),
            std::min(sourceSize - 1, uint32_t(center / (2 * destSize)))};
}

void Resize(const StreamTexture& row, const uint8_t* source, uint32_t width, uint32_t height, std::vector<uint8_t>& out) {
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
} // namespace

uint32_t OpenStreamPack(const wchar_t* path, const StreamTexture* rows, uint32_t count, uint32_t maxScale) {
    if (!path || !rows || !count || count > kMaxRows || maxScale < kMinScale || maxScale > kMaxScale)
        return 0;

    try {
        auto pack = std::make_shared<Pack>();
        pack->file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (pack->file == INVALID_HANDLE_VALUE)
            return 0;
        LARGE_INTEGER bytes{};
        if (!GetFileSizeEx(pack->file, &bytes) || bytes.QuadPart <= 0 || uint64_t(bytes.QuadPart) > kMaxFileBytes)
            return 0;

        pack->rows.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const StreamTexture& row = rows[i];
            if (!ValidRow(row, uint64_t(bytes.QuadPart)))
                return 0;
            auto range = pack->rows.equal_range(row.hash);
            if (std::any_of(range.first, range.second, [&](const auto& item) {
                return item.second.atlas.width == row.width && item.second.atlas.height == row.height;
            }))
                return 0;
            pack->rows.emplace(row.hash, Row{row});
            pack->sizes.insert(SizeKey(row.width, row.height));
        }

        std::unique_lock<std::mutex> lock(g_regLock, std::defer_lock);
        if (!LockRegistry(lock) || g_packs.size() >= kMaxPacks || !g_nextHandle || g_nextRow > kStreamIdBit - count)
            return 0;
        pack->handle = g_nextHandle++;
        for (auto& item : pack->rows) {
            const auto& row = item.second.atlas;
            auto& entry = item.second.entry;
            entry.id = kStreamIdBit | g_nextRow++;
            entry.streamPack = pack->handle;
            entry.key = {row.width, row.height, kFmtRgba8, Exact, row.hash};
            entry.scale = std::min(maxScale, kMaxSide / std::max(row.width, row.height));
            entry.artW = row.width * entry.scale;
            entry.artH = row.height * entry.scale;
            entry.name = "on-demand texture pack";
        }
        const auto handle = pack->handle;
        g_packs.push_back(std::move(pack));
        g_packCount = uint32_t(g_packs.size());
        ++g_regGen;
        return handle;
    } catch (...) {
        return 0;
    }
}

void CloseStreamPack(uint32_t handle) {
    std::unique_lock<std::mutex> lock(g_regLock, std::defer_lock);
    if (!LockRegistry(lock))
        return;
    auto it = std::find_if(g_packs.begin(), g_packs.end(), [=](const auto& pack) { return pack->handle == handle; });
    if (it == g_packs.end())
        return;
    g_packs.erase(it);
    g_packCount = uint32_t(g_packs.size());
    ++g_regGen;
    lock.unlock();
    std::lock_guard cache(g_cacheLock);
    for (auto cached = g_cache.begin(); cached != g_cache.end();) {
        if (cached->pack != handle) {
            ++cached;
            continue;
        }
        g_cachedBytes -= cached->pixels->size();
        cached = g_cache.erase(cached);
    }
}

bool HasStreamPacks() { return g_packCount.load(std::memory_order_relaxed) != 0; }

bool StreamPackWants(uint32_t width, uint32_t height, uint32_t format) {
    return format == kFmtRgba8 && std::any_of(g_packs.begin(), g_packs.end(), [&](const auto& pack) {
        return pack->sizes.contains(SizeKey(width, height));
    });
}

Entry* FindStreamArt(uint32_t width, uint32_t height, uint32_t format, uint64_t hash) {
    if (format != kFmtRgba8)
        return nullptr;
    for (auto& pack : g_packs) {
        auto range = pack->rows.equal_range(hash);
        for (auto it = range.first; it != range.second; ++it) {
            const auto& row = it->second.atlas;
            if (row.width != width || row.height != height)
                continue;
            auto& entry = it->second.entry;
            return entry.scale >= kMinScale ? &entry : nullptr;
        }
    }
    return nullptr;
}

StagedArt ReadStagedArt(const Entry& entry) {
    if (!(entry.id & kStreamIdBit))
        return {entry.rgba.data()};

    StagedArt result;
    auto owner = std::find_if(g_packs.begin(), g_packs.end(), [&](const auto& pack) {
        return pack->handle == entry.streamPack;
    });
    if (owner == g_packs.end())
        return result;
    const auto pack = *owner;
    result.pack = pack;
    const auto range = pack->rows.equal_range(entry.key.hash);
    const auto row = std::find_if(range.first, range.second, [&](const auto& item) {
        return item.second.entry.id == entry.id;
    });
    if (row == range.second)
        return result;

    const uint64_t gen = g_regGen.load();
    struct DropRegistry {
        DropRegistry() { g_regLock.unlock(); }
        ~DropRegistry() { g_regLock.lock(); }
    };
    {
        DropRegistry unlocked;
        try {
            std::lock_guard cache(g_cacheLock);
            const auto cached = std::find_if(g_cache.begin(), g_cache.end(), [&](const auto& item) {
                return item.id == entry.id;
            });
            if (cached != g_cache.end()) {
                result.buffer = cached->pixels;
                g_cache.splice(g_cache.begin(), g_cache, cached);
            } else {
                const auto& atlas = row->second.atlas;
                std::vector<uint8_t> source(size_t(atlas.artWidth) * atlas.artHeight * 4);
                LARGE_INTEGER offset{};
                offset.QuadPart = static_cast<LONGLONG>(atlas.offset);
                DWORD read = 0;
                if (SetFilePointerEx(pack->file, offset, nullptr, FILE_BEGIN) &&
                    ReadFile(pack->file, source.data(), DWORD(source.size()), &read, nullptr) && read == source.size()) {
                    auto pixels = std::make_shared<std::vector<uint8_t>>();
                    Resize(atlas, source.data(), entry.artW, entry.artH, *pixels);
                    if (g_regGen.load() == gen) {
                        while (g_cachedBytes + pixels->size() > kCacheBytes && !g_cache.empty()) {
                            g_cachedBytes -= g_cache.back().pixels->size();
                            g_cache.pop_back();
                        }
                        g_cache.push_front({entry.id, entry.streamPack, pixels});
                        g_cachedBytes += pixels->size();
                    }
                    result.buffer = std::move(pixels);
                }
            }
        } catch (...) {
            // Leave the original texture in place if the staging data cannot be read.
        }
    }
    result.registryChanged = g_regGen.load() != gen;
    if (result.buffer && !result.registryChanged)
        result.pixels = result.buffer->data();
    return result;
}

} // namespace cg::texswap::core
