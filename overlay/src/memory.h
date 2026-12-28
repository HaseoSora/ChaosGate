#pragma once
#include <cstdint>

namespace cg::memory {

// Memory services for plugins (api level 3): guarded reads, signature scans and root capture.
// Roots use entry hooks, breakpoints where no hook fits, and int3 traps where the host delivers no breakpoints.

// Runtime base of the main exe (0 when unavailable), and a preferred-base address translated to runtime.
uint64_t ImageBase();
uint64_t AbsAddress(uint64_t idaAddress);

// AOB scan over the exe's header area and non-writable sections; "??" or "?" is a wildcard. 0 on no match.
// Unique hits are kept in sigcache.txt per exe build and checked before use.
uint64_t Resolve(const char* id, const char* pattern);
// Same, but looks at rva first: the scan runs only when the pattern is not there, and never without an id.
uint64_t ResolveNear(const char* id, const char* pattern, uint32_t rva);

// Copies up to len bytes, stopping at unreadable pages. Returns bytes copied.
uint32_t Read(uint64_t addr, void* out, uint32_t len);
// 1 when the whole range is readable right now.
uint8_t Probe(uint64_t addr, uint32_t len);

// Compare-exchange of the aligned u32 at addr, only in private PAGE_READWRITE memory outside every loaded image.
// 0 when refused or faulted, else 1 with *observed = the value found there.
uint8_t CompareExchange(uint64_t addr, uint32_t value, uint32_t expected, uint32_t* observed);

// Root capture mode, decided once per process on its own thread.
constexpr uint8_t kModeBreakpoints = 0, kModeTrap = 1, kModeUnavailable = 2, kModePending = 3;
// Starts the decision; host start calls it, and so does the first RootMode or Arm.
void StartRootMode();
uint8_t RootMode();

// Arm reasons. 2, 3, 5 and 6 are permanent for that address in this session; the rest are temporary.
constexpr uint32_t kArmed = 0, kSlotBusy = 1, kOutsideImage = 2, kNotPatchable = 3, kArmPending = 4, kArmUnavailable = 5,
                   kNoThreadArmed = 6, kCodePatched = 7;

// Arms a root: a breakpoint in any loaded image, or in trap mode an entry trap on a function start in the client exe.
// Records the integer argument registers and the entry RSP. Never blocks on the mode decision.
uint8_t ArmEx(int32_t slot, uint64_t address, uint32_t* reason);
uint8_t Arm(int32_t slot, uint64_t address);
// Arms by entry hook on any free slot from 4 up; when the address cannot be hooked, on a breakpoint slot, preferred first.
// In trap mode every slot is an entry trap. *slot is the one to pass to Latest and Disarm.
uint8_t ArmAny(int32_t preferred, uint64_t address, int32_t* slot, uint32_t* reason);
void Disarm(int32_t slot);
// Arms any thread created after the last call. After the first Arm a worker arms threads queued by OnThreadAttach,
// plus a full pass every 45 s; the framework's ~1/s call only runs it when the worker could not start.
void Maintain();
// DLL_THREAD_ATTACH, on the new thread under the loader lock: atomics and SetEvent only.
void OnThreadAttach();
#ifdef CG_TEST
// Caps the attach queue; 0 sends every new thread to the full pass.
void TestAttachSlots(uint32_t n);
// Arms with a given kind regardless of the mode.
uint8_t TestArmAs(int32_t slot, uint64_t address, bool trap, uint32_t* reason);
// The vectored handler, for fabricated exception records.
long TestHandler(void* exceptionPointers);
// The next n module snapshots fail with ERROR_BAD_LENGTH.
void TestFailModuleSnapshots(uint32_t n);
// Module snapshots taken so far.
uint32_t TestModuleSnapshots();
// Whether the handler takes Dr6-clear single steps (Wine, or CHAOSGATE_TEST_WINE=1).
bool TestWineHost();
void TestForceWine(bool on);
// The handler's current vectored registration.
void* TestVehHandle();
// Scans anchor on the first fixed byte instead of the rarest.
void TestAnchorFirst(bool on);
// SetThreadContext calls made for roots so far.
uint64_t TestSetContexts();
// Waits until the mode is decided; false on timeout.
bool TestWaitMode(uint32_t ms);
#endif
// Called once per present: read-region answers are reused within one present only.
void NewFrame();
// outArgs receives {rcx, rdx, r8, r9, rsp} of the latest hit; outHits the hit
// count. Returns 1 when the slot is armed.
uint8_t Latest(int32_t slot, uint64_t* outArgs, uint64_t* outHits);

// Runtime base and size of the client exe image; false when unavailable.
bool ClientImage(uint64_t* base, uint64_t* size);

} // namespace cg::memory
