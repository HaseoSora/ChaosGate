#pragma once

#include <cstdint>

namespace cg::texswap::core {

struct Entry;

// A tightly packed, straight-alpha RGBA8 slice in the pack's read-only pixel file.
struct StreamTexture {
    uint64_t hash, offset;
    uint32_t width, height, artWidth, artHeight;
};

uint32_t OpenStreamPack(const wchar_t* path, const StreamTexture* rows, uint32_t count, uint32_t maxScale);
void CloseStreamPack(uint32_t handle);
bool HasStreamPacks();

// Both are called while the shared texture registry is locked.
bool StreamPackWants(uint32_t width, uint32_t height, uint32_t format);
Entry* FindStreamArt(uint32_t width, uint32_t height, uint32_t format, uint64_t hash);

} // namespace cg::texswap::core
