#pragma once
#include <cstdint>

namespace cg::codewrite {

// One lock for every write into the client image: code patches, root trap bytes and import slots.
// Lock order: g_render > g_imgui > g_threadMutex > trap mutex > g_codeWrite (leaf).

enum : uint8_t { kDone = 0, kMismatch = 1, kProtectFailed = 2, kRefused = 3 };

// CodeSwap (api.h). Apply (restore 0): 1-8 bytes inside one aligned qword of client code, or 1-4 bytes of its .rdata,
// outside the import, exception, debug, TLS, load config and IAT directories, not overlapping a live patch or an armed
// trap byte. Restore (restore 1) takes the exact live range back; the range is forgotten on kDone or kMismatch.
uint8_t Swap(uint64_t address, uint32_t len, const uint8_t* from, const uint8_t* to, uint8_t restore);

// One trap byte, from -> to; span is the entry's displaced length. Arming refuses when a live patch touches the span
// (kRefused). The span counts as armed after an arming kDone and stops counting after a disarming kDone or kMismatch.
uint8_t TrapByte(uint64_t at, uint8_t span, uint8_t from, uint8_t to, bool arm);

// True when a live patch covers the byte.
bool Patched(uint64_t at);

// Copies len bytes (1-8) under the write lock: kRefused when a live patch touches them, kProtectFailed when unreadable.
uint8_t ReadUnpatched(uint64_t at, uint32_t len, uint8_t* out);

// Pointer store into a read-only data slot such as an import address.
bool WritePointer(void** slot, void* value);

#ifdef CG_TEST
// Gives trap bytes their own lock, so the race test's control can see what the shared lock prevents.
void TestSplitLock(bool on);
#endif

} // namespace cg::codewrite
