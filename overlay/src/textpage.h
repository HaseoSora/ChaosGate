#pragma once
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

// Text pages: 128 x H RGBA8 uploads of one string in 7x16 (half-width) and 14x16 (full-width) cells, 18 half-width units a line.
// Page rows are stored bottom-up, and every texel is one of 16 palette colours (a 4bpp level).
namespace cg::textpage {

constexpr uint32_t kPageW = 128;
constexpr uint32_t kUnits = 18;
constexpr uint32_t kCellH = 16;
constexpr uint32_t kHalfW = 7, kFullW = 14;
constexpr uint32_t kMaxPageH = 512;
constexpr uint32_t kMaxLines = kMaxPageH / kCellH;
constexpr uint32_t kMinScale = 2, kMaxScale = 8;

// Decode tables built from glyph bitmaps of 4bpp levels, one byte per pixel, top row first.
struct Font {
    uint32_t pal[16]{};     // texel value of each level, RGBA byte order
    uint32_t palBgra[16]{}; // the same for BGRA images
    uint8_t byAlpha[256]{}; // first level with that alpha, 0xFF none
    uint8_t next[16]{};     // next level with the same alpha, 0xFF none
    uint32_t halfCount = 0, fullCount = 0;
    std::vector<uint8_t> half, full;
    std::unordered_map<uint64_t, uint32_t> halfMap, fullMap;
};

// HD glyph cells at scale k, one value byte per pixel (7k x 16k or 14k x 16k, top row first), shown through ramp.
struct Glyphs {
    uint32_t k = 0;
    uint32_t ramp[256]{};
    uint32_t rampBgra[256]{};
    std::vector<uint8_t> half, full;
};

// Null on success, else the reason.
const char* BuildFont(Font& out, const uint32_t palette[16], const uint8_t* half, uint32_t halfCount, const uint8_t* full,
                      uint32_t fullCount);
// Value 0 always shows as palette level 0, so empty texels stay as the game uploads them.
const char* BuildGlyphs(Glyphs& out, const Font& font, uint32_t k, const uint32_t ramp[256], const uint8_t* half,
                        const uint8_t* full);

// Maps rows [0, rows) of a page (staged order, tightly packed 128 x rows) to levels. False when a texel is not a palette
// colour or the two columns past the 18 units are not level 0.
bool ToLevels(const Font& f, const uint8_t* rgba, uint32_t rows, bool bgra, uint8_t* levels);

enum Kind : uint8_t { kBlank = 0, kHalf = 1, kFull = 2, kFullRight = 3, kUnknown = 4 };
struct Unit {
    uint8_t kind;
    uint32_t id;
};

struct Counts {
    uint32_t lines = 0;   // lines holding anything
    uint32_t glyphs = 0;  // decoded glyphs
    uint32_t unknown = 0; // 7-px cells that matched no glyph
};

bool LineBlank(const uint8_t* levels, uint32_t h, uint32_t line);
// Decodes one page line into 18 units; returns the unknown cell count.
uint32_t DecodeLine(const Font& f, const uint8_t* levels, uint32_t h, uint32_t line, Unit out[kUnits]);
Counts Decode(const Font& f, const uint8_t* levels, uint32_t h);

// Bytes of one composed line block: 16k rows of 128k RGBA texels.
inline size_t LineBytes(uint32_t k) { return size_t(kPageW) * k * 4 * kCellH * k; }

// Composes every non-blank line at scale k into dst, lowest glyph row first, and returns the number of blocks.
// Without a glyph set of that scale: a nearest upscale. dst may be write-combined, so rows are built in cached memory.
uint32_t Compose(const uint32_t pal[16], const Font* font, const Glyphs* glyphs, const uint8_t* levels, uint32_t h, uint32_t k,
                 bool bgra, uint8_t* dst, uint32_t lines[kMaxLines], Counts* counts);

inline uint32_t SwapRb(uint32_t v) { return (v & 0xFF00FF00u) | ((v & 0xFFu) << 16) | ((v >> 16) & 0xFFu); }

uint32_t UsedLines(const uint8_t* levels, uint32_t h);

} // namespace cg::textpage
