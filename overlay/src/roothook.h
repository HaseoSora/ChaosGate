#pragma once
#include <windows.h>

#include <cstdint>

namespace cg::roothook {

// Recording entry hooks: a 5-byte jmp at the entry leads to a stub that stores the arguments and changes no register.
// Stubs are never freed or rewritten, so a thread that took the jmp before a disarm still resolves.

constexpr uint32_t kMaxSites = 512;

// True when no other thread stands in [from, to).
using ClearFn = bool (*)(uint64_t from, uint64_t to);

// Hooks address and returns its site, or -1 with *reason (roottrap::Reason). Watches of one address share a site.
// The caller has the exception handler registered: an int3 holds the entry while the threads are checked.
int Arm(uint64_t address, ClearFn clear, uint32_t* reason);
void Disarm(int site);

uint64_t Hits(int site);
void Args(int site, uint64_t out[5]);

// Handler branch for EXCEPTION_BREAKPOINT at an entry that was held by an int3.
bool Handle(CONTEXT& c, uint64_t exceptionAddress);

// Original bytes behind a hooked entry.
bool AnyPublished();
uint8_t Original(uint64_t address, uint8_t current);
void Substitute(uint64_t address, uint8_t* buf, uint32_t len);
// Addresses whose byte differs from an original equal to key; returns the count.
uint32_t Hidden(uint8_t key, uint64_t* out, uint32_t max);

// Total length of the whole instructions covering the first 5 bytes, 0 when one of them cannot be moved.
uint32_t MovableLength(const uint8_t* code, uint32_t len);

// Hooks a probe function of this DLL, calls it, and takes the hook off again.
bool SelfTest(ClearFn clear, double* usPerHit, const char** failure);

} // namespace cg::roothook
