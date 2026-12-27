#pragma once
#include <cstdint>

namespace cg::codewrite {

// One lock for every write into the client image: code patches, root trap bytes and import slots.
// Lock order: g_render > g_imgui > g_threadMutex > trap and hook mutex > g_codeWrite (leaf).

enum : uint8_t { kDone = 0, kMismatch = 1, kProtectFailed = 2, kRefused = 3, kNotRestored = 4 };

// CodeSwap (api.h). Apply (restore 0): 1-8 bytes inside one aligned qword of client code, or 1-4 bytes of its .rdata,
// outside the import, exception, debug, TLS, load config and IAT directories, not overlapping a live patch or an armed
// trap byte. Restore (restore 1) takes the exact live range back; the range is forgotten on kDone or kMismatch.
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

// Code caves (api.h caveAt/caveWrite): blocks of one executable arena within +-2 GB of the whole client image, so a 5-byte
// jmp from a code patch reaches them and rel32 from them reaches the image. A block is written once and never freed or
// rewritten, because a thread may still run in it after the jump to it is gone.
constexpr uint32_t kCaveArena = 0x10000;
constexpr uint32_t kCaveMax = 4096;
constexpr uint32_t kCaveKeyMax = 63;
enum : uint32_t { kCaveOk = 0, kCaveBadArgs = 1, kCaveNoMemory = 2, kCaveArenaFull = 3, kCaveLimit = 4 };
// Address of the key's block when one of this capacity exists and fresh is 0, else of the next free block. 0 when the key
// or capacity is out of range, no memory near the image could be had, the arena is full or holds the most blocks; reason
// (optional) says which.
uint64_t CaveAt(const char* key, uint32_t capacity, uint8_t fresh, uint32_t* reason = nullptr);
// Writes len bytes (the rest of the block int3) at the address CaveAt gave for key. kDone when written, or when the key's
// block at address already holds exactly these bytes; kMismatch when it holds others; kRefused when address is neither the
// key's block nor the next free one, or the sizes are out of range; kProtectFailed when the page could not be written;
// kNotRestored when it was written but stays writable, then and on every later write for that block.
uint8_t CaveWrite(const char* key, uint64_t address, uint32_t capacity, const uint8_t* bytes, uint32_t len);

// Sends every call of the function at `at` to target. Its first size bytes (5 to 8: whole instructions without a relative
// address, in one aligned qword) move to a cave; *original, set before the first call can arrive, runs the function from there.
// False when nothing was changed.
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
