#pragma once
// File-backed texture packs: exact RGBA8 keys whose art is read from a pixel file on a worker thread, held in a
// size-limited cache and applied through the live-change path once loaded.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace cg::texswap::core {

struct Entry;

// A slice of the pack's pixel file: tightly packed straight-alpha RGBA8, or BC1/BC3 blocks (bc::kRgba8, kBc1, kBc3) that
// the worker decodes. reserved is 0. Mirrored by api::TexStreamRow2.
struct StreamTexture {
    uint64_t hash, offset;
    uint32_t width, height, artWidth, artHeight;
    uint32_t format, reserved;
};

// Original pixels of textures shown through packs, kept to undo them; separate from kMaxLiveBytes.
constexpr size_t kMaxStreamLiveBytes = size_t(128) << 20;
// Art bytes the submit thread copies into staging per submit; a bigger write is staged over several submits and goes
// out whole once complete.
constexpr size_t kStreamBytesPerSubmit = size_t(4) << 20;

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

enum class ArtState : uint8_t { Ready, Waiting, Failed };
struct ArtSrc {
    std::shared_ptr<const std::vector<uint8_t>> px;
    uint32_t w = 0, h = 0;
};
// Called with g_regLock held. Ready: *src holds e's art at a size CheapScale turns into w x h. Pack rows and every other
// ratio are made on the pack worker; until then Waiting, and the ready count moves once it is done. Failed: e's art
// cannot be had at w x h.
ArtState LiveArt(const Entry& e, uint32_t w, uint32_t h, ArtSrc* src);
// Called with g_regLock held, after a texture began to wait for e's art at w x h: brings the next live pass.
void WantArt(const Entry& e, uint32_t w, uint32_t h);
// Bumped when a load or scale finished, failed or was dropped; live passes run again on a change.
uint64_t StreamReadyGen();

bool StreamLiveReserve(size_t bytes);
void StreamLiveRelease(size_t bytes);

#ifdef CG_TEST
// loads, cache hits, cache misses, evictions, dropped, failed, rejected (queue full), cached bytes.
void StreamStats(uint64_t out[8]);
// BC rows decoded, total and longest decode time in nanoseconds.
void StreamDecodeStats(uint64_t out[3]);
#endif

} // namespace cg::texswap::core
