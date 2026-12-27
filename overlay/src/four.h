#pragma once
#include <emmintrin.h>

#include <cstddef>
#include <cstring>

// Four points at a time. They come one after another (x, y, z or r, g, b, a) and go through the sums in columns.
namespace cg::four {

typedef float F __attribute__((ext_vector_type(4)));
typedef int I __attribute__((ext_vector_type(4)));

inline F Max(F a, F b) { return _mm_max_ps(a, b); }
inline F Min(F a, F b) { return _mm_min_ps(a, b); }
// Something that is no number comes out as low.
inline F Clamp(F v, F low, F high) { return Min(Max(v, low), high); }
inline I Whole(F v) { return (I)_mm_cvttps_epi32(v); }

inline void Columns(const float* p, F& x, F& y, F& z)
{
    const __m128 a = _mm_loadu_ps(p), b = _mm_loadu_ps(p + 4), c = _mm_loadu_ps(p + 8);
    const __m128 xy = _mm_shuffle_ps(b, c, _MM_SHUFFLE(2, 1, 3, 2)), yz = _mm_shuffle_ps(a, b, _MM_SHUFFLE(1, 0, 2, 1));
    x = _mm_shuffle_ps(a, xy, _MM_SHUFFLE(2, 0, 3, 0));
    y = _mm_shuffle_ps(yz, xy, _MM_SHUFFLE(3, 1, 2, 0));
    z = _mm_shuffle_ps(yz, c, _MM_SHUFFLE(3, 0, 3, 1));
}

inline void Columns(const float* p, F& r, F& g, F& b, F& a)
{
    __m128 v[4] = {_mm_loadu_ps(p), _mm_loadu_ps(p + 4), _mm_loadu_ps(p + 8), _mm_loadu_ps(p + 12)};
    _MM_TRANSPOSE4_PS(v[0], v[1], v[2], v[3]);
    r = v[0], g = v[1], b = v[2], a = v[3];
}

inline void Store(float* p, F r, F g, F b, F a)
{
    __m128 v[4] = {r, g, b, a};
    _MM_TRANSPOSE4_PS(v[0], v[1], v[2], v[3]);
    for (int i = 0; i < 4; i++)
        _mm_storeu_ps(p + i * 4, v[i]);
}

// Two values each from a table of pairs.
inline void Pairs(const float (*table)[2], I at, F& a, F& b)
{
    const auto load = [&](int i, int j) {
        return _mm_loadh_pi(_mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64*>(table[i])), reinterpret_cast<const __m64*>(table[j]));
    };
    const __m128 x = load(at[0], at[1]), y = load(at[2], at[3]);
    a = _mm_shuffle_ps(x, y, _MM_SHUFFLE(2, 0, 2, 0));
    b = _mm_shuffle_ps(x, y, _MM_SHUFFLE(3, 1, 3, 1));
}

inline F Values(const float* table, I at) { return _mm_setr_ps(table[at[0]], table[at[1]], table[at[2]], table[at[3]]); }

// Calls work(normals, colour) for four points at a time; the last few are filled up with zeros.
template <typename Work>
void Points(const float* normals, float* colour, size_t count, Work work)
{
    for (; count >= 4; count -= 4, normals += 12, colour += 16)
        work(normals, colour);
    if (!count)
        return;
    float n[12] = {}, c[16] = {};
    std::memcpy(n, normals, count * 12);
    std::memcpy(c, colour, count * 16);
    work(n, c);
    std::memcpy(colour, c, count * 16);
}

} // namespace cg::four
