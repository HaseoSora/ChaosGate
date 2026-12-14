#pragma once
#include <cstddef>
#include <cstdint>

namespace cg::safemem {

// Accesses to memory that may fault; each returns false instead of crashing.
// The loops live in rawmem.cpp: llvm-mingw drops a __try scope whose body has no opaque call.
bool Copy(void* dst, const void* src, size_t n);
bool CopyRows(uint8_t* dst, const uint8_t* src, uint32_t rows, size_t rowBytes, size_t dstPitch, size_t srcPitch);
bool WriteRows(uint8_t* dst, const uint8_t* rgba, uint32_t w, uint32_t h, size_t pitch, bool bgra);
// Interlocked compare-exchange on an aligned u32; *observed gets the value found there.
bool CompareExchange32(uint32_t* p, uint32_t value, uint32_t expected, uint32_t* observed);
bool CompareExchange8(uint8_t* p, uint8_t value, uint8_t expected, uint8_t* observed);
bool CompareExchange64(uint64_t* p, uint64_t value, uint64_t expected, uint64_t* observed);

} // namespace cg::safemem
