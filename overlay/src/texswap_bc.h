#pragma once
// Texture pack art formats and their decode to straight-alpha RGBA8.
#include <cstddef>
#include <cstdint>

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "../../third_party/bcdec/bcdec.h"

namespace cg::texswap::bc {

enum : uint32_t { kRgba8 = 0, kBc1 = 1, kBc3 = 2 };

inline uint32_t BlockBytes(uint32_t format) { return format == kBc1 ? 8 : format == kBc3 ? 16 : 0; }

// Bytes of w x h art in format; 0 for an unknown format or BC art not in whole 4x4 blocks.
inline uint64_t ArtBytes(uint32_t format, uint32_t w, uint32_t h)
{
    if (format == kRgba8)
        return uint64_t(w) * h * 4;
    const uint32_t block = BlockBytes(format);
    if (!block || !w || !h || w % 4 || h % 4)
        return 0;
    return uint64_t(w / 4) * (h / 4) * block;
}

// blocks holds ArtBytes(format, w, h) bytes, rgba w * h * 4. BC1 index 3 of a c0 <= c1 block is transparent black.
inline void Decode(uint32_t format, const uint8_t* blocks, uint32_t w, uint32_t h, uint8_t* rgba)
{
    const uint32_t block = BlockBytes(format);
    const int pitch = int(w * 4);
    for (uint32_t by = 0; by < h / 4; ++by) {
        uint8_t* row = rgba + size_t(by) * 4 * pitch;
        for (uint32_t bx = 0; bx < w / 4; ++bx, blocks += block) {
            if (format == kBc1)
                bcdec_bc1(blocks, row + size_t(bx) * 16, pitch);
            else
                bcdec_bc3(blocks, row + size_t(bx) * 16, pitch);
        }
    }
}

} // namespace cg::texswap::bc
