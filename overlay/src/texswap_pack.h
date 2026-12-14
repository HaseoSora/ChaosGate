#pragma once
// File-backed texture packs: exact RGBA8 keys whose art is read from a pixel file on a worker thread, held in a
// size-limited cache and applied through the live-change path once loaded.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace cg::texswap::core {

struct Entry;

// A tightly packed straight-alpha RGBA8 slice of the pack's pixel file. Mirrored by api::TexStreamRow.
struct StreamTexture {
    uint64_t hash, offset;
    uint32_t width, height, artWidth, artHeight;
};

// Original pixels of textures shown through packs, kept to undo them; separate from kMaxLiveBytes.
constexpr size_t kMaxStreamLiveBytes = size_t(128) << 20;
// Art written into HD images per submit; one write always goes.
constexpr size_t kStreamBytesPerSubmit = size_t(8) << 20;

// path is UTF-8. 0 when refused; the reason is logged.
uint32_t OpenStreamPack(const char* path, const StreamTexture* rows, uint32_t count, uint32_t maxScale);
void CloseStreamPack(uint32_t handle);
bool HasStreamPacks();

// Called with g_regLock held. *allLearned: every row of this size has a learned prefix state.
bool StreamPackWants(uint32_t w, uint32_t h, uint32_t f, bool* allLearned);
// States are the exact hash after PrefixBytes of the upload, which is fixed per size for RGBA8.
bool StreamPrefixPossible(uint32_t w, uint32_t h, uint64_t state);
void LearnStreamPrefix(const Entry& e, uint64_t state);
Entry* FindStreamArt(uint32_t w, uint32_t h, uint32_t f, uint64_t hash);
// Called with g_regLock held. e's art scaled to w x h when cached; else null and a load is queued.
std::shared_ptr<const std::vector<uint8_t>> StreamPixels(const Entry& e, uint32_t w, uint32_t h);
// Called with g_regLock held, after a texture began to wait for e's art at w x h: brings the next live pass.
void WantStream(const Entry& e, uint32_t w, uint32_t h);
// Bumped when a load finished, failed or was dropped; live passes run again on a change.
uint64_t StreamReadyGen();

bool StreamLiveReserve(size_t bytes);
void StreamLiveRelease(size_t bytes);

#ifdef CG_TEST
// loads, cache hits, cache misses, evictions, dropped, failed, rejected (queue full), cached bytes.
void StreamStats(uint64_t out[8]);
#endif

} // namespace cg::texswap::core
