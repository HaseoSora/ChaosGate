#include "textpage.h"

#include <cstring>

namespace cg::textpage {
namespace {

constexpr uint64_t kFnvOffset = 0xCBF29CE484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001B3ull;
constexpr size_t kHalfCell = kHalfW * kCellH, kFullCell = kFullW * kCellH;

uint64_t Combine(uint64_t l, uint64_t r) { return l ^ (r + 0x9E3779B97F4A7C15ull + (l << 6) + (l >> 2)); }

// FNV-1a over a 7x16 block, glyph rows top-down; src(y) points at the block's first texel in glyph row y.
template <typename Row>
uint64_t BlockHash(Row src, bool* blank)
{
    uint64_t h = kFnvOffset;
    uint8_t any = 0;
    for (uint32_t y = 0; y < kCellH; ++y) {
        const uint8_t* p = src(y);
        for (uint32_t x = 0; x < kHalfW; ++x) {
            h = (h ^ p[x]) * kFnvPrime;
            any |= p[x];
        }
    }
    if (blank)
        *blank = any == 0;
    return h;
}

uint64_t CellHash(const uint8_t* cell, uint32_t stride)
{
    return BlockHash([&](uint32_t y) { return cell + y * stride; }, nullptr);
}

inline const uint8_t* PageRow(const uint8_t* levels, uint32_t h, uint32_t line, uint32_t y)
{
    return levels + size_t(h - 1 - (line * kCellH + y)) * kPageW;
}

bool SameHalf(const Font& f, uint32_t id, const uint8_t* levels, uint32_t h, uint32_t line, uint32_t x0)
{
    const uint8_t* g = f.half.data() + size_t(id) * kHalfCell;
    for (uint32_t y = 0; y < kCellH; ++y)
        if (memcmp(g + y * kHalfW, PageRow(levels, h, line, y) + x0, kHalfW) != 0)
            return false;
    return true;
}

bool SameFull(const Font& f, uint32_t id, const uint8_t* levels, uint32_t h, uint32_t line, uint32_t x0)
{
    const uint8_t* g = f.full.data() + size_t(id) * kFullCell;
    for (uint32_t y = 0; y < kCellH; ++y)
        if (memcmp(g + y * kFullW, PageRow(levels, h, line, y) + x0, kFullW) != 0)
            return false;
    return true;
}

thread_local uint32_t t_row[kPageW * kMaxScale];

} // namespace

const char* BuildFont(Font& out, const uint32_t palette[16], const uint8_t* half, uint32_t halfCount, const uint8_t* full,
                      uint32_t fullCount)
{
    if (!palette || !half || !full || !halfCount || !fullCount || halfCount > 4096 || fullCount > 65536)
        return "glyph table size out of range";
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < i; ++j)
            if (palette[i] == palette[j])
                return "palette colours are not distinct";
    out = Font{};
    memset(out.byAlpha, 0xFF, sizeof out.byAlpha);
    memset(out.next, 0xFF, sizeof out.next);
    for (int i = 15; i >= 0; --i) {
        out.pal[i] = palette[i];
        out.palBgra[i] = SwapRb(palette[i]);
        const uint8_t a = uint8_t(palette[i] >> 24);
        out.next[i] = out.byAlpha[a];
        out.byAlpha[a] = uint8_t(i);
    }
    out.halfCount = halfCount;
    out.fullCount = fullCount;
    out.half.assign(half, half + size_t(halfCount) * kHalfCell);
    out.full.assign(full, full + size_t(fullCount) * kFullCell);
    for (uint8_t v : out.half)
        if (v > 15)
            return "glyph level above 15";
    for (uint8_t v : out.full)
        if (v > 15)
            return "glyph level above 15";
    out.halfMap.reserve(halfCount * 2);
    out.fullMap.reserve(size_t(fullCount) * 2);
    // Duplicate bitmaps keep their first id: the game draws them the same.
    for (uint32_t g = 0; g < halfCount; ++g)
        out.halfMap.emplace(CellHash(out.half.data() + size_t(g) * kHalfCell, kHalfW), g);
    for (uint32_t g = 0; g < fullCount; ++g) {
        const uint8_t* c = out.full.data() + size_t(g) * kFullCell;
        out.fullMap.emplace(Combine(CellHash(c, kFullW), CellHash(c + kHalfW, kFullW)), g);
    }
    return nullptr;
}

const char* BuildGlyphs(Glyphs& out, const Font& font, uint32_t k, const uint32_t ramp[256], const uint8_t* half, const uint8_t* full)
{
    if (k < kMinScale || k > kMaxScale)
        return "scale out of range";
    if (!ramp || !half || !full || !font.halfCount)
        return "glyph data missing";
    out = Glyphs{};
    out.k = k;
    for (int i = 0; i < 256; ++i)
        out.ramp[i] = ramp[i];
    out.ramp[0] = font.pal[0];
    for (int i = 0; i < 256; ++i)
        out.rampBgra[i] = SwapRb(out.ramp[i]);
    out.half.assign(half, half + size_t(font.halfCount) * kHalfCell * k * k);
    out.full.assign(full, full + size_t(font.fullCount) * kFullCell * k * k);
    return nullptr;
}

bool ToLevels(const Font& f, const uint8_t* rgba, uint32_t rows, bool bgra, uint8_t* levels)
{
    const uint32_t* pal = bgra ? f.palBgra : f.pal;
    const uint32_t* px = reinterpret_cast<const uint32_t*>(rgba);
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t x = 0; x < kPageW; ++x) {
            uint32_t v;
            memcpy(&v, px + size_t(r) * kPageW + x, 4);
            uint8_t i = f.byAlpha[v >> 24];
            while (i != 0xFF && pal[i] != v)
                i = f.next[i];
            if (i == 0xFF)
                return false;
            levels[size_t(r) * kPageW + x] = i;
        }
        if (levels[size_t(r) * kPageW + kUnits * kHalfW] || levels[size_t(r) * kPageW + kUnits * kHalfW + 1])
            return false;
    }
    return true;
}

bool LineBlank(const uint8_t* levels, uint32_t h, uint32_t line)
{
    for (uint32_t y = 0; y < kCellH; ++y) {
        const uint8_t* p = PageRow(levels, h, line, y);
        for (uint32_t x = 0; x < kPageW; ++x)
            if (p[x])
                return false;
    }
    return true;
}

uint32_t UsedLines(const uint8_t* levels, uint32_t h)
{
    uint32_t n = 0;
    for (uint32_t l = 0; l < h / kCellH; ++l)
        n += LineBlank(levels, h, l) ? 0 : 1;
    return n;
}

uint32_t DecodeLine(const Font& f, const uint8_t* levels, uint32_t h, uint32_t line, Unit out[kUnits])
{
    uint64_t hs[kUnits];
    bool blank[kUnits];
    for (uint32_t u = 0; u < kUnits; ++u)
        hs[u] = BlockHash([&](uint32_t y) { return PageRow(levels, h, line, y) + u * kHalfW; }, &blank[u]);
    int64_t half[kUnits], full[kUnits];
    for (uint32_t u = 0; u < kUnits; ++u) {
        half[u] = full[u] = -1;
        if (!blank[u]) {
            auto it = f.halfMap.find(hs[u]);
            if (it != f.halfMap.end() && SameHalf(f, it->second, levels, h, line, u * kHalfW))
                half[u] = it->second;
        }
        if (u + 1 < kUnits && !(blank[u] && blank[u + 1])) {
            auto it = f.fullMap.find(Combine(hs[u], hs[u + 1]));
            if (it != f.fullMap.end() && SameFull(f, it->second, levels, h, line, u * kHalfW))
                full[u] = it->second;
        }
    }
    // Fewest unknown cells; ties prefer a full-width glyph, then half-width, then blank.
    uint8_t cost[kUnits + 1], pick[kUnits];
    cost[kUnits] = 0;
    for (int u = kUnits - 1; u >= 0; --u) {
        uint8_t best = uint8_t(cost[u + 1] + 1), ch = kUnknown;
        if (blank[u] && cost[u + 1] <= best)
            best = cost[u + 1], ch = kBlank;
        if (half[u] >= 0 && cost[u + 1] <= best)
            best = cost[u + 1], ch = kHalf;
        if (full[u] >= 0 && cost[u + 2] <= best)
            best = cost[u + 2], ch = kFull;
        cost[u] = best;
        pick[u] = ch;
    }
    uint32_t unknown = 0;
    for (uint32_t u = 0; u < kUnits;) {
        const uint8_t ch = pick[u];
        out[u] = Unit{ch, 0};
        if (ch == kHalf)
            out[u].id = uint32_t(half[u]);
        if (ch == kFull) {
            out[u].id = uint32_t(full[u]);
            out[u + 1] = Unit{kFullRight, uint32_t(full[u])};
            u += 2;
            continue;
        }
        unknown += ch == kUnknown;
        ++u;
    }
    return unknown;
}

Counts Decode(const Font& f, const uint8_t* levels, uint32_t h)
{
    Counts c;
    Unit units[kUnits];
    for (uint32_t l = 0; l < h / kCellH; ++l) {
        if (LineBlank(levels, h, l))
            continue;
        c.lines++;
        c.unknown += DecodeLine(f, levels, h, l, units);
        for (const Unit& u : units)
            c.glyphs += u.kind == kHalf || u.kind == kFull;
    }
    return c;
}

uint32_t Compose(const uint32_t palRgba[16], const Font* font, const Glyphs* glyphs, const uint8_t* levels, uint32_t h, uint32_t k,
                 bool bgra, uint8_t* dst, uint32_t lines[kMaxLines], Counts* counts)
{
    uint32_t pal[16];
    for (int i = 0; i < 16; ++i)
        pal[i] = bgra ? SwapRb(palRgba[i]) : palRgba[i];
    const bool glyphMode = font && glyphs && glyphs->k == k && k >= kMinScale && k <= kMaxScale;
    const uint32_t* ramp = glyphMode ? (bgra ? glyphs->rampBgra : glyphs->ramp) : nullptr;
    const uint32_t hw = kHalfW * k, fw = kFullW * k, ch = kCellH * k, rowTexels = kPageW * k;
    const size_t rowBytes = size_t(rowTexels) * 4;
    uint32_t* row = t_row;
    Counts c;
    uint32_t blocks = 0;
    Unit units[kUnits];
    for (uint32_t l = 0; l < h / kCellH; ++l) {
        if (LineBlank(levels, h, l))
            continue;
        c.lines++;
        if (font) {
            c.unknown += DecodeLine(*font, levels, h, l, units);
            for (const Unit& u : units)
                c.glyphs += u.kind == kHalf || u.kind == kFull;
        }
        uint8_t* block = dst + size_t(blocks) * rowBytes * ch;
        for (uint32_t j = 0; j < ch; ++j) {
            const uint32_t yy = ch - 1 - j;
            const uint8_t* src = PageRow(levels, h, l, yy / k);
            if (!glyphMode) {
                for (uint32_t x = 0; x < kPageW; ++x) {
                    const uint32_t v = pal[src[x]];
                    for (uint32_t s = 0; s < k; ++s)
                        row[x * k + s] = v;
                }
            } else {
                for (uint32_t u = 0; u < kUnits; ++u) {
                    uint32_t* o = row + u * hw;
                    switch (units[u].kind) {
                    case kHalf: {
                        const uint8_t* g = glyphs->half.data() + size_t(units[u].id) * hw * ch + size_t(yy) * hw;
                        for (uint32_t x = 0; x < hw; ++x)
                            o[x] = ramp[g[x]];
                        break;
                    }
                    case kFull: {
                        const uint8_t* g = glyphs->full.data() + size_t(units[u].id) * fw * ch + size_t(yy) * fw;
                        for (uint32_t x = 0; x < fw; ++x)
                            o[x] = ramp[g[x]];
                        break;
                    }
                    case kFullRight:
                        break;
                    case kUnknown:
                        for (uint32_t x = 0; x < kHalfW; ++x) {
                            const uint32_t v = pal[src[u * kHalfW + x]];
                            for (uint32_t s = 0; s < k; ++s)
                                o[x * k + s] = v;
                        }
                        break;
                    default:
                        for (uint32_t x = 0; x < hw; ++x)
                            o[x] = pal[0];
                        break;
                    }
                }
                for (uint32_t x = kUnits * hw; x < rowTexels; ++x)
                    row[x] = pal[0];
            }
            memcpy(block + size_t(j) * rowBytes, row, rowBytes);
        }
        lines[blocks++] = l;
    }
    if (counts)
        *counts = c;
    return blocks;
}

} // namespace cg::textpage
