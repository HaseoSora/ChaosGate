#include "fxaa.h"

#include <algorithm>
#include <cstring>

#ifndef CG_INK_STANDALONE
#include "codewrite.h"
#include "ink.h"
#include "memory.h"
#endif

namespace cg::fxaa {
namespace {

constexpr std::string_view kColour = "FragColor = (vec4<f32>(";
constexpr std::string_view kSolid = ", 1f) * 1f);";
// Not sampled: a blend of two marks would be a third one.
constexpr std::string_view kKept =
    ", textureLoad(Source, vec2<i32>(vTexCoord_1 * vec2<f32>(textureDimensions(Source))), 0).w) * 1f);";

struct Bits {
    const uint8_t *at, *end;
    uint32_t held = 0;
    int count = 0;
    bool bad = false;

    // Up to 16. Fewer than 8 stay in held.
    uint32_t Take(int n)
    {
        for (; count < n; count += 8) {
            if (at == end) {
                bad = true;
                return 0;
            }
            held |= uint32_t(*at++) << count;
        }
        const uint32_t value = held & ((1u << n) - 1);
        held >>= n;
        count -= n;
        return value;
    }
};

struct Codes {
    uint16_t count[16] = {}, symbol[288] = {};

    bool Make(const uint8_t* length, int symbols)
    {
        for (int i = 0; i < symbols; i++)
            count[length[i]]++;
        count[0] = 0;
        uint16_t next[17] = {};
        for (int i = 1, left = 1; i < 16; i++) {
            left = left * 2 - count[i];
            if (left < 0)
                return false;
            next[i + 1] = uint16_t(next[i] + count[i]);
        }
        for (int i = 0; i < symbols; i++)
            if (length[i])
                symbol[next[length[i]]++] = uint16_t(i);
        return true;
    }

    int Read(Bits& bits) const
    {
        int code = 0, first = 0, before = 0;
        for (int i = 1; i < 16 && !bits.bad; i++) {
            code += int(bits.Take(1));
            if (code - first < count[i])
                return symbol[before + code - first];
            before += count[i];
            first = (first + count[i]) * 2;
            code *= 2;
        }
        bits.bad = true;
        return 0;
    }
};

bool ReadLengths(Bits& bits, Codes& text, Codes& distance)
{
    static constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    const int texts = int(bits.Take(5)) + 257, distances = int(bits.Take(5)) + 1, codes = int(bits.Take(4)) + 4;
    if (texts > 286 || distances > 30)
        return false;
    uint8_t length[320] = {};
    for (int i = 0; i < codes; i++)
        length[kOrder[i]] = uint8_t(bits.Take(3));
    Codes packed;
    if (!packed.Make(length, 19))
        return false;
    std::memset(length, 0, sizeof length);
    for (int i = 0; i < texts + distances;) {
        const int symbol = packed.Read(bits);
        if (bits.bad || (symbol == 16 && i == 0))
            return false;
        if (symbol < 16) {
            length[i++] = uint8_t(symbol);
            continue;
        }
        const uint8_t value = symbol == 16 ? length[i - 1] : 0;
        const int run = symbol == 16 ? 3 + int(bits.Take(2)) : symbol == 17 ? 3 + int(bits.Take(3)) : 11 + int(bits.Take(7));
        if (i + run > texts + distances)
            return false;
        std::memset(length + i, value, size_t(run));
        i += run;
    }
    return text.Make(length, texts) && distance.Make(length + texts, distances);
}

bool Block(Bits& bits, const Codes& text, const Codes& distance, size_t most, std::string& out)
{
    while (!bits.bad) {
        const int symbol = text.Read(bits);
        if (symbol == 256)
            return !bits.bad;
        if (symbol < 256) {
            if (out.size() >= most)
                return false;
            out.push_back(char(symbol));
            continue;
        }
        const int size = symbol - 257;
        if (size > 28)
            return false;
        const size_t run = size == 28 ? 258 : size < 8 ? size_t(size) + 3
            : 3 + (size_t(4 + (size & 3)) << (size / 4 - 1)) + bits.Take(size / 4 - 1);
        const int far = distance.Read(bits);
        if (far > 29)
            return false;
        const size_t back = far < 4 ? size_t(far) + 1 : 1 + (size_t(2 + (far & 1)) << (far / 2 - 1)) + bits.Take(far / 2 - 1);
        if (bits.bad || back > out.size() || run > most - out.size())
            return false;
        for (size_t i = 0; i < run; i++)
            out.push_back(out[out.size() - back]);
    }
    return false;
}

uint32_t Adler(std::string_view text)
{
    uint32_t a = 1, b = 0;
    for (const char c : text) {
        a = (a + uint8_t(c)) % 65521;
        b = (b + a) % 65521;
    }
    return b << 16 | a;
}

} // namespace

bool Unpack(const uint8_t* data, size_t size, size_t most, std::string& out)
{
    out.clear();
    if (size < 6 || (data[0] & 15) != 8 || (data[1] & 32) || (data[0] * 256 + data[1]) % 31)
        return false;
    Bits bits{data + 2, data + size};
    for (bool last = false; !last;) {
        last = bits.Take(1);
        const uint32_t kind = bits.Take(2);
        if (bits.bad || kind == 3)
            return false;
        if (kind == 0) {
            bits.held = 0;
            bits.count = 0;
            if (bits.end - bits.at < 4)
                return false;
            const size_t length = bits.at[0] | bits.at[1] << 8, check = bits.at[2] | bits.at[3] << 8;
            bits.at += 4;
            if ((length ^ check) != 0xFFFF || length > size_t(bits.end - bits.at) || length > most - out.size())
                return false;
            out.append(reinterpret_cast<const char*>(bits.at), length);
            bits.at += length;
            continue;
        }
        Codes text, distance;
        if (kind == 1) {
            uint8_t length[288 + 30];
            std::memset(length, 8, 144);
            std::memset(length + 144, 9, 112);
            std::memset(length + 256, 7, 24);
            std::memset(length + 280, 8, 8);
            std::memset(length + 288, 5, 30);
            text.Make(length, 288);
            distance.Make(length + 288, 30);
        } else if (!ReadLengths(bits, text, distance)) {
            return false;
        }
        if (!Block(bits, text, distance, most, out))
            return false;
    }
    if (bits.end - bits.at < 4)
        return false;
    const uint32_t check = uint32_t(bits.at[0]) << 24 | bits.at[1] << 16 | bits.at[2] << 8 | bits.at[3];
    return check == Adler(out);
}

std::string Pack(std::string_view text)
{
    std::string out("\x78\x01", 2);
    const uint32_t check = Adler(text);
    do {
        const size_t n = std::min<size_t>(text.size(), 0xFFFF);
        const char head[5] = {char(n == text.size()), char(n), char(n >> 8), char(~n), char(~n >> 8)};
        out.append(head, sizeof head).append(text.substr(0, n));
        text.remove_prefix(n);
    } while (!text.empty());
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(char(check >> shift));
    return out;
}

bool Rewrite(std::string& preset, std::string& why)
{
    why = "the FXAA shader changed";
    const size_t colour = preset.find(kColour);
    if (colour == std::string::npos || preset.find(kColour, colour + 1) != std::string::npos ||
        preset.find("vTexCoord_1 = vTexCoord;") == std::string::npos || preset.find("var Source: texture_2d<f32>;") == std::string::npos)
        return false;
    const size_t end = preset.find(';', colour), solid = preset.find(kSolid, colour);
    if (solid == std::string::npos || solid + kSolid.size() != end + 1)
        return false;
    preset.replace(solid, kSolid.size(), kKept);
    return true;
}

#ifndef CG_INK_STANDALONE

namespace {

// Reads a preset's size and its offset from the table of offsets, where the client picks one.
constexpr uint32_t kPresetsRva = 0xB48C9E;
constexpr const char* kPresets = "41 8D 45 FF 48 8D 0D ?? ?? ?? ?? 0F B6 D8 4C 8B 04 D9 48 8D 05 ?? ?? ?? ?? 48 63 14 98";
constexpr int kFxaa = 2;
constexpr size_t kMost = 0x10000;

bool Swap(const char* at, uint32_t from, uint32_t to, bool back = false)
{
    return codewrite::Swap(uint64_t(at), 4, reinterpret_cast<const uint8_t*>(&from), reinterpret_cast<const uint8_t*>(&to), back) == codewrite::kDone;
}

} // namespace

bool Edit(std::string& why)
{
    char *data = nullptr, *image = nullptr;
    size_t size = 0;
    uint64_t base = 0, span = 0;
    const uint64_t site = memory::ResolveNear("cg.fxaa.presets", kPresets, kPresetsRva);
    if (!site || !ink::ReadOnlyData(data, size, image) || !memory::ClientImage(&base, &span)) {
        why = "the presets were not found";
        return false;
    }
    const auto target = [&](uint32_t at) {
        int32_t rel;
        std::memcpy(&rel, reinterpret_cast<const void*>(site + at), 4);
        return reinterpret_cast<char*>(site) + at + 4 + rel;
    };
    const auto inside = [&](const char* at, size_t bytes) { return at >= data && at <= data + size && bytes <= size_t(data + size - at); };
    char *sizes = target(7), *offsets = target(21);
    uint64_t packed = 0;
    int32_t offset = 0;
    why = "the preset table changed";
    if (!inside(sizes, 24) || !inside(offsets, 12))
        return false;
    std::memcpy(&packed, sizes + 8 * kFxaa, 8);
    std::memcpy(&offset, offsets + 4 * kFxaa, 4);
    std::string preset;
    if (packed > kMost || !inside(offsets + offset, size_t(packed)) ||
        !Unpack(reinterpret_cast<const uint8_t*>(offsets + offset), size_t(packed), kMost, preset) || !Rewrite(preset, why))
        return false;
    const std::string copy = Pack(preset);
    uint8_t* place = codewrite::AllocNearImage(base, span, uint32_t(copy.size()));
    if (!place) {
        why = "no memory near the client";
        return false;
    }
    std::memcpy(place, copy.data(), copy.size());
    // The size first: a stream with bytes behind it still reads.
    const uint32_t before = uint32_t(packed), after = uint32_t(copy.size());
    if (!Swap(sizes + 8 * kFxaa, before, after)) {
        why = "the preset table could not be written";
        return false;
    }
    if (!Swap(offsets + 4 * kFxaa, uint32_t(offset), uint32_t(reinterpret_cast<char*>(place) - offsets))) {
        Swap(sizes + 8 * kFxaa, after, before, true);
        why = "the preset table could not be written";
        return false;
    }
    return true;
}

#endif

} // namespace cg::fxaa
