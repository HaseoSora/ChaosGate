#pragma once
#include <cstdint>

namespace cg::memory {

// Memory services for plugins (api level 3): guarded reads and signature scans;
// root capture uses hardware breakpoints (DR0..DR3).

// Runtime base of the main exe (0 when unavailable), and a preferred-base address translated to runtime.
uint64_t ImageBase();
uint64_t AbsAddress(uint64_t idaAddress);

// Cached AOB scan over the exe's header area plus non-writable sections; unique hits are also kept in sigcache.txt
// per exe build and checked against the pattern before use. Pattern: hex bytes, "??" or "?" wildcards, any spacing.
// 0 on no match.
uint64_t Resolve(const char* id, const char* pattern);

// Copies up to len bytes, stopping at unreadable pages. Returns bytes copied.
uint32_t Read(uint64_t addr, void* out, uint32_t len);
// 1 when the whole range is readable right now.
uint8_t Probe(uint64_t addr, uint32_t len);

// Interlocked compare-exchange of the aligned u32 at addr: value is stored when it holds expected. Only committed private
// PAGE_READWRITE memory outside every loaded image is accepted. Returns 1 with *observed = the value found there (the
// exchange happened when it equals expected), 0 when refused or the access faulted.
uint8_t CompareExchange(uint64_t addr, uint32_t value, uint32_t expected, uint32_t* observed);

// Arms an execute breakpoint at an address inside any loaded PE image. Each hit
// records the Win-x64 integer argument registers plus RSP and counts one hit.
uint8_t Arm(int32_t slot, uint64_t address);
void Disarm(int32_t slot);
// Arms any thread created after the last call. After the first Arm a worker arms threads queued by OnThreadAttach,
// plus a full pass every 45 s; the framework's ~1/s call only runs it when the worker could not start.
void Maintain();
// DLL_THREAD_ATTACH, on the new thread under the loader lock: atomics and SetEvent only.
void OnThreadAttach();
#ifdef CG_TEST
// Caps the attach queue; 0 sends every new thread to the full pass.
void TestAttachSlots(uint32_t n);
// Overrides the Wine check the root handler made at install.
void TestForceWine(bool on);
long TestRootHandler(void* exceptionPointers);
#endif
// Called once per present: read-region answers are reused within one present only.
void NewFrame();
// outArgs receives {rcx, rdx, r8, r9, rsp} of the latest hit; outHits the hit
// count. Returns 1 when the slot is armed.
uint8_t Latest(int32_t slot, uint64_t* outArgs, uint64_t* outHits);

// Runtime base and size of the client exe image; false when unavailable.
bool ClientImage(uint64_t* base, uint64_t* size);

} // namespace cg::memory
