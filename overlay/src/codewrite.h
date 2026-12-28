#pragma once
#include <cstdint>

namespace cg::codewrite {

// One lock for every write into the client image: code patches, root trap bytes and import slots.
// Lock order: g_render > g_imgui > g_threadMutex > trap and hook mutex > g_codeWrite (leaf).

enum : uint8_t { kDone = 0, kMismatch = 1, kProtectFailed = 2, kRefused = 3, kNotRestored = 4 };

// CodeSwap (api.h): 1-8 bytes in one aligned qword of code, or 1-4 bytes of .rdata outside the PE directories and other live patches.
// Restore takes the exact live range; the range is forgotten on kDone or kMismatch.
uint8_t Swap(uint64_t address, uint32_t len, const uint8_t* from, const uint8_t* to, uint8_t restore);

// One trap byte, from -> to; span is the entry's displaced length. Arming refuses when a live patch touches the span
// (kRefused). The span counts as armed after an arming kDone and stops counting after a disarming kDone or kMismatch.
uint8_t TrapByte(uint64_t at, uint8_t span, uint8_t from, uint8_t to, bool arm);

// Replaces len bytes at an armed entry in one write; they lie in one aligned qword. keep false stops counting the span
// after kDone or kMismatch.
uint8_t EntryBytes(uint64_t at, uint32_t len, const uint8_t* from, const uint8_t* to, bool keep);

// Read-write memory from which rel32 reaches every byte of the image and back; null when there is none.
uint8_t* AllocNearImage(uint64_t base, uint64_t size, uint32_t bytes);

// True when a live patch covers the byte.
bool Patched(uint64_t at);

// Copies len bytes (1-8) under the write lock: kRefused when a live patch touches them, kProtectFailed when unreadable.
uint8_t ReadUnpatched(uint64_t at, uint32_t len, uint8_t* out);

// Pointer store into a read-only data slot such as an import address.
bool WritePointer(void** slot, void* value);

// Code caves (api.h): blocks of one arena within 2 GB of the whole client image, so rel32 reaches both ways.
// Never freed or rewritten: a thread may still run in a block after its jump is gone.
constexpr uint32_t kCaveArena = 0x10000;
constexpr uint32_t kCaveMax = 4096;
constexpr uint32_t kCaveKeyMax = 63;
enum : uint32_t { kCaveOk = 0, kCaveBadArgs = 1, kCaveNoMemory = 2, kCaveArenaFull = 3, kCaveLimit = 4 };
// The key's block when one of this capacity exists and fresh is 0, else the next free one.
// 0 when there is none; reason (optional) says why.
uint64_t CaveAt(const char* key, uint32_t capacity, uint8_t fresh, uint32_t* reason = nullptr);
// Fills the rest of the block with int3. kDone also when the block already holds these bytes, kMismatch when it holds others.
// kNotRestored: written, but the page stays writable, then and on every later write for that block.
uint8_t CaveWrite(const char* key, uint64_t address, uint32_t capacity, const uint8_t* bytes, uint32_t len);

// Sends every call of the function at `at` to target; *original runs the function. False when nothing was changed.
// size: 5 to 8 bytes of whole instructions without a relative address, in one aligned qword.
bool Detour(const char* key, uint64_t at, uint32_t size, uint64_t target, uint64_t* original);
#ifdef CG_TEST
// The next cave writes report their page protection as not restored.
void TestFailCaveRestore(bool on);
// Base of the arena, 0 before the first CaveAt.
uint64_t TestCaveArena();
#endif

#ifdef CG_TEST
// Gives trap bytes their own lock, so the race test's control can see what the shared lock prevents.
void TestSplitLock(bool on);
#endif

} // namespace cg::codewrite
