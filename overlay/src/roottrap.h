#pragma once
#include <windows.h>

#include <cstdint>

namespace cg::roottrap {

// One-byte int3 entry traps. A site is published once per address with an immutable trampoline (the displaced push,
// then an absolute jump back) and is never freed or reused, so a thread that fetched the int3 before a disarm still
// resolves. All exits leave game code and registers untouched apart from the redirect.

constexpr uint32_t kClientSites = 8;
constexpr int kSelfTestSite = (int)kClientSites;

enum Reason : uint32_t { kOk = 0, kNotPatchable = 3, kCodePatched = 7 };

// 1 when a .pdata entry of the module at moduleBase begins exactly at address.
bool FunctionStart(uint64_t moduleBase, uint64_t address);

// Arms the trap at address and returns its site, or -1 with *reason. Entry must be push r64 (50-57 or 41 50-57).
// selfTest uses the reserved site instead of a client one.
int Arm(uint64_t address, bool selfTest, uint32_t* reason);
void Disarm(int site);

// Site record: hits (acquire), then the registers of the latest hit.
uint64_t Hits(int site);
void Args(int site, uint64_t out[5]);
uint64_t Address(int site);

// VEH branch for EXCEPTION_BREAKPOINT: true when the hit is at a published site and the context now resumes in the trampoline.
// Lock-free, allocation-free, no logging; bounded scan of the published sites.
bool Handle(CONTEXT& c, uint64_t exceptionAddress);

// Original byte for a published site whose current byte is int3; current otherwise.
bool AnyPublished();
uint8_t Original(uint64_t address, uint8_t current);
// Puts the original byte back into a copy of [address, address+len) wherever it holds a published site's int3.
void Substitute(uint64_t address, uint8_t* buf, uint32_t len);
// Published site addresses with an int3 in place; returns the count.
uint32_t TrappedSites(uint64_t* out, uint32_t max);

// Self-test of the whole path on this host. Returns true when every trapped call was captured and resumed;
// *usPerHit and *usUntrapped get the means.
bool SelfTest(double* usPerHit, double* usUntrapped, const char** failure);

} // namespace cg::roottrap
