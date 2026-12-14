#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cpuid.h>
#include <immintrin.h>

// Plain loops, compiled apart from safemem.cpp so its calls stay opaque and inside the SEH scope. No noexcept.
namespace cg::raw {

void Copy(void* dst, const void* src, size_t n) { memcpy(dst, src, n); }

static bool HasSse41()
{
    unsigned a, b, c, d;
    return __get_cpuid(1, &a, &b, &c, &d) && (c & bit_SSE4_1);
}

// MOVNTDQA keeps several line fills in flight on write-combined (BAR) memory; plain loads fetch one at a time.
__attribute__((target("sse4.1"))) static void StreamCopy(uint8_t* dst, const uint8_t* src, size_t n)
{
    size_t head = (16 - (reinterpret_cast<uintptr_t>(src) & 15)) & 15;
    if (head > n)
        head = n;
    memcpy(dst, src, head);
    dst += head;
    src += head;
    n -= head;
    for (; n >= 64; n -= 64, src += 64, dst += 64) {
        __m128i* s = reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src));
        const __m128i v0 = _mm_stream_load_si128(s);
        const __m128i v1 = _mm_stream_load_si128(s + 1);
        const __m128i v2 = _mm_stream_load_si128(s + 2);
        const __m128i v3 = _mm_stream_load_si128(s + 3);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst) + 1, v1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst) + 2, v2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst) + 3, v3);
    }
    for (; n >= 16; n -= 16, src += 16, dst += 16)
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst),
                         _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src))));
    memcpy(dst, src, n);
}

void CopyRows(uint8_t* dst, const uint8_t* src, uint32_t rows, size_t rowBytes, size_t dstPitch, size_t srcPitch)
{
    static const bool sse41 = HasSse41();
    auto copy = sse41 ? StreamCopy : [](uint8_t* d, const uint8_t* s, size_t n) { memcpy(d, s, n); };
    if (dstPitch == rowBytes && srcPitch == rowBytes) {
        copy(dst, src, rowBytes * rows);
        return;
    }
    for (uint32_t y = 0; y < rows; ++y)
        copy(dst + y * dstPitch, src + y * srcPitch, rowBytes);
}

void WriteRows(uint8_t* dst, const uint8_t* rgba, uint32_t w, uint32_t h, size_t pitch, bool bgra)
{
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* d = dst + y * pitch;
        const uint8_t* s = rgba + size_t(y) * w * 4;
        if (!bgra) {
            memcpy(d, s, size_t(w) * 4);
            continue;
        }
        for (uint32_t x = 0; x < w; ++x, d += 4, s += 4) {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            d[3] = s[3];
        }
    }
}

uint32_t CompareExchange32(uint32_t* p, uint32_t value, uint32_t expected)
{
    __atomic_compare_exchange_n(p, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

uint8_t CompareExchange8(uint8_t* p, uint8_t value, uint8_t expected)
{
    __atomic_compare_exchange_n(p, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

uint64_t CompareExchange64(uint64_t* p, uint64_t value, uint64_t expected)
{
    __atomic_compare_exchange_n(p, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

} // namespace cg::raw
