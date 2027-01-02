#pragma once
// Backend-neutral part of texture swap: config, registry, hashing, logging and the text config.
// Formats are VkFormat numbers on both renderers; the DX12 backend maps DXGI formats to them.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "texswap.h"
#include "textpage.h"

namespace cg::texswap::core {

constexpr uint32_t kMaxSide = 2048;
// Ids of texture pack rows; registry ids stay below it.
constexpr uint32_t kStreamIdBit = 0x80000000u;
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
constexpr size_t kMaxPrefixes = 4096, kMaxPrefixKeys = 16;

// Text pages: time a submit interval may spend on them. Pages past it start as an upscale made on the GPU (Vulkan) and
// are sharpened by a later sweep; rewrites wait for a later submit.
constexpr int64_t kTextFrameBudgetUs = 4000;
// Without the GPU upscale a page past the budget is read and upscaled on the CPU up to this cap, and stays as drawn past it.
constexpr int64_t kTextFrameCapUs = 32000;
// Host-cached ring the GPU copies new pages' staged pixels into, decoded a submit or two later.
constexpr uint64_t kReadbackBytes = uint64_t(8) << 20;
constexpr uint64_t kRingBytes = uint64_t(16) << 20;
// Staging rings: the first is kept, extra ones absorb bursts and are freed when idle.
constexpr uint32_t kMaxRings = 4;
constexpr ULONGLONG kIdleMs = 30000, kTrimEveryMs = 2000;
constexpr uint32_t kMaxTextSlots = 8;
constexpr uint64_t kPoolBlockTarget = uint64_t(8) << 20;
constexpr uint64_t kPoolMaxBytes = uint64_t(256) << 20;
constexpr size_t kTextLevelBytes = size_t(32) << 20;
constexpr size_t kMaxGlyphBytes = size_t(64) << 20;
constexpr uint32_t kMaxRewritesPerSubmit = 48;
constexpr uint64_t kRingAlign = 256;

constexpr uint64_t kFnvOffset = 0xCBF29CE484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001B3ull;

// VkFormat numbers used by keys and logs on both renderers.
constexpr uint32_t kFmtRgba8 = 37, kFmtRgba8Srgb = 43, kFmtBgra8 = 44, kFmtBgra8Srgb = 50;

// A key the layer prepares at its upload whether or not an entry exists: scale >= 2 promotes it to HD with the game's
// pixels upscaled, scale 1 only remembers it for live changes.
struct PromoteKey {
    Key key;
    uint32_t scale;
};

// Memory for the game's upload staging buffers. Auto moves it to cached system memory under Wine only.
enum UploadMemory : uint8_t { UploadAuto = 0, UploadCached = 1, UploadOff = 2 };

struct Config {
    bool enabled = true;
    // late=1, written by the framework while a plugin that asks for swaps is installed: the late swap search runs.
    bool late = false;
    bool log = false;
    uint32_t dump = 0;
    uint32_t dumpMin = 0;
    UploadMemory uploadMemory = UploadAuto;
    // Set when CHAOSGATE_UPLOAD_MEMORY overrode the ini.
    bool uploadFromEnv = false;
    bool forceNonCoherent = false, textHazard = false, tight = false, fault = false, noGpuFirst = false,
         keepDevice = false, loseGpu = false, noCachedMemory = false, liveFull = false, noGpuCopy = false,
         noGraphicsPools = false, cmdMapFail = false, noLoaderData = false;
    // Microseconds per 64 KB added to each CPU read of staged text pages, as on uncached BAR staging.
    uint32_t slowReadUs = 0;
    // Texture pack loads wait this long first; the pack cache holds this many bytes (0 = default).
    uint32_t streamDelayMs = 0;
    size_t streamCacheBytes = 0;
    // The first streamReadFaults pack reads fail with streamReadFaultError.
    uint32_t streamReadFaults = 0, streamReadFaultError = 0;
    // Pause of a pack's loads after a low-memory drop (0 = default).
    uint32_t lowMemoryWaitMs = 0;
    std::vector<PromoteKey> promote;
};

extern Config g_cfg;
extern std::atomic<int32_t> g_state;
void EnsureConfig();

// Set when a backend's guarded code faulted: locks it held may stay taken, so API calls stop waiting on them.
extern std::atomic<bool> g_backendFailed;
// Set before a backend runs guarded code that takes g_regLock; until then registry calls block as usual.
extern std::atomic<bool> g_backendGuarded;
// Wait step i of a try-lock loop: spins, then yields, then sleeps about 100 us.
void Backoff(uint32_t i);

#ifdef CG_TEST
inline uint64_t RingBytes() { return g_cfg.tight ? kRingBytes / 2 : kRingBytes; }
inline ULONGLONG IdleMs() { return g_cfg.tight ? 400 : kIdleMs; }
inline ULONGLONG TrimEveryMs() { return g_cfg.tight ? 50 : kTrimEveryMs; }
inline uint32_t MaxTextSlots() { return g_cfg.tight ? 1 : kMaxTextSlots; }
inline int64_t TextBudgetUs() { return g_cfg.tight ? 500 : kTextFrameBudgetUs; }
inline uint64_t ReadbackBytes() { return g_cfg.tight ? kReadbackBytes / 8 : kReadbackBytes; }
inline size_t MaxLiveBytes() { return g_cfg.liveFull ? 0 : kMaxLiveBytes; }
inline bool GpuCopyOff() { return g_cfg.noGpuCopy; }
inline bool TestNoGraphicsPools() { return g_cfg.noGraphicsPools; }
inline bool TestCmdMapFail() { return g_cfg.cmdMapFail; }
inline bool TestNoLoaderData() { return g_cfg.noLoaderData; }
// src: memory property flags of the staging read; host-cached memory is not slowed.
void SlowRead(size_t bytes, uint32_t src);
#else
constexpr uint64_t RingBytes() { return kRingBytes; }
constexpr ULONGLONG IdleMs() { return kIdleMs; }
constexpr ULONGLONG TrimEveryMs() { return kTrimEveryMs; }
constexpr uint32_t MaxTextSlots() { return kMaxTextSlots; }
constexpr int64_t TextBudgetUs() { return kTextFrameBudgetUs; }
constexpr uint64_t ReadbackBytes() { return kReadbackBytes; }
constexpr size_t MaxLiveBytes() { return kMaxLiveBytes; }
constexpr bool GpuCopyOff() { return false; }
constexpr bool TestNoGraphicsPools() { return false; }
constexpr bool TestCmdMapFail() { return false; }
constexpr bool TestNoLoaderData() { return false; }
inline void SlowRead(size_t, uint32_t) {}
#endif

struct Entry {
    uint32_t id = 0;
    Key key{};
    uint32_t artW = 0, artH = 0, scale = 1;
    // Texture pack rows: the pack's handle and the row's index in it.
    uint32_t streamPack = 0, streamRow = 0;
    // Null for texture pack rows. Shared so the pack worker can scale it after the entry is removed.
    std::shared_ptr<const std::vector<uint8_t>> rgba;
    std::string name;
    bool enabled = true;
    uint64_t hits = 0;
    uint32_t lastFormat = 0;
    // Bumped each time Update gives the entry new pixels; live images that showed older pixels are written again.
    uint32_t artGen = 0;
};

inline bool IsStream(const Entry& e) { return (e.id & kStreamIdBit) != 0; }

extern std::mutex g_regLock;
// Takes g_regLock into lk; false when a backend failed while waiting.
bool LockRegistry(std::unique_lock<std::mutex>& lk);
extern std::vector<std::unique_ptr<Entry>> g_entries;
extern std::atomic<uint32_t> g_regCount;
// Bumped on every registry change; each device brings its live images in line at its next submit.
extern std::atomic<uint64_t> g_regGen;
extern std::atomic<size_t> g_liveBytes;
// Exact key hash -> {prefix bytes, hash state after them}, learned when an upload matched the key. Under g_regLock.
// A different state proves different content, so the filter can only turn away uploads that would not match.
extern std::unordered_map<uint64_t, std::pair<size_t, uint64_t>> g_prefixes;

extern std::mutex g_logLock;
extern std::atomic<bool> g_logFull;
extern uint32_t g_dumps;
extern std::atomic<int> g_swapLogs;
extern std::atomic<uint64_t> g_uploads, g_replaced;
extern std::atomic<uint64_t> g_promoted, g_hdFreed, g_liveWrites;

// Text config, replaced as a whole under g_textLock; readers keep their snapshot.
struct TextCfg {
    uint64_t gen = 0;
    // Changes with mode, font or glyphs, not with the scale: pages composed with an older look are rewritten.
    uint64_t look = 0;
    uint32_t mode = TextOff, k = 2;
    std::shared_ptr<const textpage::Font> font;
    std::shared_ptr<const textpage::Glyphs> glyphs;
};
extern std::mutex g_textLock;
// Mode is not off and a font is set: uploads 128 wide are checked.
extern std::atomic<bool> g_textActive;
extern std::atomic<uint64_t> g_textGen, g_textLook;

// Counters for TextStats and the once-a-minute log line. Never strings: pages hold chat and login names.
struct TextCounters {
    std::atomic<uint64_t> seen{0}, text{0}, notText{0}, promoted{0}, shared{0}, vanilla{0}, glyphs{0}, unknown{0}, rewrites{0},
        freed{0}, budget{0}, blank{0}, quick{0}, gpuFirst{0}, gpuLost{0}, gpuSaved{0};
    std::atomic<uint64_t> ringBytes{0}, ringFull{0}, blockAllocs{0}, blockFrees{0}, slotWaits{0}, deferred{0};
    std::atomic<int64_t> slowestUs{0};
    // Per-minute maxima (us) of the phases of a new page, and of the GPU allocations made for pages.
    std::atomic<uint64_t> minuteSlowestUs{0}, readUs{0}, composeUs{0}, slotUs{0}, imageUs{0}, pumpUs{0}, allocUs{0}, rescueUs{0};
    std::atomic<uint64_t> ringInits{0}, slotAdds{0};
    // Session maximum of the time one submit interval spent on text pages (us).
    std::atomic<uint64_t> intervalUs{0};
};
extern TextCounters g_tc;

std::shared_ptr<const TextCfg> TextSnapshot();

uint64_t Fnv(uint64_t h, const void* data, size_t n);
// Counts sightings of a key; returns the count when this one may be logged (within maxRepeats and the line budget), else 0.
// width != 0 caps distinct contents per width: the client uploads every text string as its own 128-wide texture.
uint32_t Sighting(uint64_t key, uint32_t maxRepeats, uint32_t width = 0);
bool FirstSighting(uint64_t key);
// Whether a new content of this width could still be logged; checked before any copy or hash.
bool WidthOpen(uint32_t width);
uint64_t MaskHash(const uint8_t* p, size_t n);
// *prefixState is the exact hash's state after the first `prefix` bytes.
void HashCopy(const uint8_t* p, size_t n, size_t prefix, bool alphaMask, uint64_t* exact, uint64_t* mask, uint64_t* prefixState);
// Bytes of an upload hashed before the prefix filter decides; whole rows.
size_t PrefixBytes(size_t rowBytes, uint32_t h);
int64_t MicrosSince(const LARGE_INTEGER& t0);

uint32_t BytesPerTexel(uint32_t vkFormat);
bool IsRgba8(uint32_t f);
bool IsBgra8(uint32_t f);
bool FormatAccepts(uint32_t keyFormat, uint32_t f);
bool KeyMatches(const Key& k, uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t mask);
// Called with g_regLock held. The first enabled entry for this content, which is what the texture should show.
Entry* Desired(uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t mask);
uint32_t PromoteScale(uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t mask);
// Late search: a texture uploaded before the entry naming it was registered is found by reading it back from the GPU.
// Called with g_regLock held. Keys of enabled entries, texture pack rows left out.
void LateKeys(std::vector<Key>* out);
// Bytes of game textures one late-search pass reads back and hashes on the game's submit thread.
constexpr size_t kLateBytesPerPass = size_t(1) << 20;
// Passes a late-search image may wait for its layout or state to be known on the submitting queue.
constexpr uint32_t kMaxLateWaits = 2000;
void NoteLateFound(uint32_t w, uint32_t h, uint32_t f, const Entry& e, const void* image, long long us);
void Dump(const uint8_t* bytes, size_t n, uint32_t w, uint32_t h, uint32_t f, uint64_t exact);
void Skip(const char* why, uint32_t w, uint32_t h, uint32_t f, uint32_t regions);

// Which hashes an upload of this size and format needs, and the learned prefix states of its exact keys.
struct Wants {
    bool exact = false, mask = false;
    // Every exact key of this size has a learned prefix state of prefixBytes.
    bool prefixKnown = true;
    size_t prefixCount = 0;
    // Texture pack rows of this size all have learned states; StreamPrefixPossible checks them.
    bool streamPrefix = false;
    uint64_t prefixStates[kMaxPrefixKeys];
};
// Called with g_regLock held.
void CollectWants(uint32_t w, uint32_t h, uint32_t f, size_t prefixBytes, Wants* out);
// Called with g_regLock held, t_copy holding `bytes` of the upload. Computes the mask hash when a key needs it, learns
// prefixes of matching exact keys, and returns whether any entry or promote key matched.
struct MatchResult {
    Entry* hit = nullptr;
    uint32_t promoteScale = 0;
    bool matched = false;
};
MatchResult MatchLocked(uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t* mask, bool maskDone, size_t bytes,
                        size_t prefixBytes, uint64_t prefixState);
// Logs a hashed upload for the log mode, and dumps it within the dump budget.
void LogUpload(uint32_t w, uint32_t h, uint32_t f, uint64_t exact, uint64_t mask, size_t pitch, uint32_t memFlags, long long us,
               const void* image, uint32_t uploads, size_t bytes, uint32_t bpp);

extern thread_local std::vector<uint8_t> t_copy;
extern thread_local std::vector<uint8_t> t_base;
// Writes src (sw x sh RGBA8) into dst (dw x dh at pitch). A whole factor uses nearest when enlarging and an alpha-weighted
// box average when shrinking; other ratios an alpha-weighted area average. dst may be write-combined.
bool FillRows(uint8_t* dst, size_t pitch, uint32_t dw, uint32_t dh, const uint8_t* src, uint32_t sw, uint32_t sh, bool swapRb);
// Sizes FillRows accepts; with them its only failure is an allocation.
bool FillSizesOk(uint32_t dw, uint32_t dh, uint32_t sw, uint32_t sh);
// Same size or a whole-factor enlargement: about memcpy speed, so a game thread may run it in bands. Every other ratio
// (area averages, shrinks) costs 10-60 ms at 2048x2048 and runs on the pack worker.
bool CheapScale(uint32_t dw, uint32_t dh, uint32_t sw, uint32_t sh);
// Rows y0 to y1 (exclusive) of FillRows' output for a CheapScale ratio; dst points at row y0.
void FillBand(uint8_t* dst, size_t pitch, uint32_t dw, const uint8_t* src, uint32_t sw, bool swapRb, uint32_t y0, uint32_t y1);
// Scale of a new HD image: the promote scale while the art's scale divides it (sharper art can follow later without
// resampling), else the art's own scale; 1 when neither asks for HD.
uint32_t HdScale(uint32_t promoteScale, const Entry* art);

void HdNote(const char* what, const char* why, uint32_t w, uint32_t h);
void TextNote(const char* why);
void TextLogTick();
// Called with no lock held, after the text config changed.
void MaybePrewarm();
#ifdef CG_TEST
void LoadSeed();
#endif

// Implemented by each backend; called by the shared API.
namespace vk {
// Called with g_regLock held.
void AddShown(const Entry& e, Shown* out);
void TextTotals(uint32_t* alive, uint32_t* hdKb);
void Prewarm(uint32_t k);
#ifdef CG_TEST
void TextInternals(uint64_t out[12]);
#endif
} // namespace vk
namespace dx {
void AddShown(const Entry& e, Shown* out);
void TextTotals(uint32_t* alive, uint32_t* hdKb);
void Prewarm(uint32_t k);
#ifdef CG_TEST
void TextInternals(uint64_t out[12]);
#endif
} // namespace dx

} // namespace cg::texswap::core
