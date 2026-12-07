#pragma once
#include <cstdint>

namespace cg::memory {

// Read-only memory services for plugins (api level 3). Never writes game memory;
// root capture uses hardware breakpoints (DR0..DR3).

void Shutdown();

// Runtime base of the main exe (0 when unavailable), and a preferred-base address translated to runtime.
uint64_t ImageBase();
uint64_t AbsAddress(uint64_t idaAddress);

// Cached AOB scan over the exe's header area plus non-writable sections.
// Pattern: hex bytes, "??" or "?" wildcards, any spacing. 0 on no match.
uint64_t Resolve(const char* id, const char* pattern);

// Copies up to len bytes, stopping at unreadable pages. Returns bytes copied.
uint32_t Read(uint64_t addr, void* out, uint32_t len);
// 1 when the whole range is readable right now.
uint8_t Probe(uint64_t addr, uint32_t len);

// Arms an execute breakpoint at an address inside any loaded PE image. Each hit
// records the Win-x64 integer argument registers plus RSP and counts one hit.
uint8_t Arm(int32_t slot, uint64_t address);
void Disarm(int32_t slot);
// Arms any thread created after the last call; the framework calls it ~1/s.
void Maintain();
// outArgs receives {rcx, rdx, r8, r9, rsp} of the latest hit; outHits the hit
// count. Returns 1 when the slot is armed.
uint8_t Latest(int32_t slot, uint64_t* outArgs, uint64_t* outHits);

// Runtime base and size of the client exe image; false when unavailable.
bool ClientImage(uint64_t* base, uint64_t* size);

} // namespace cg::memory
