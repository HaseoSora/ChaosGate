#include "earlyz.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#ifndef CG_INK_STANDALONE
#include "log.h"
#endif

namespace cg::earlyz {
namespace {

std::atomic<bool> g_armed{false};

constexpr std::string_view kDepth = "o.depth = floor(i.pos.z * 4294967296.0) / 4294967296.0;";
// Numbers only Inkwell's text has, see kSlope in toon.cpp.
constexpr uint32_t kMask = 0x2800000, kMarked = 0x2000000;

uint32_t Read(const std::vector<unsigned char>& data, size_t at)
{
    uint32_t v;
    std::memcpy(&v, data.data() + at, 4);
    return v;
}

void Write(std::vector<unsigned char>& data, size_t at, uint32_t v) { std::memcpy(data.data() + at, &v, 4); }

// oDepth becomes oDepthLE. fxc demands the position at the centroid with it, which is the middle when there is one sample.
bool Code(std::vector<unsigned char>& data, size_t at, size_t size)
{
    constexpr uint32_t depth = 0x0000C001, lower = 0x00027001;
    const size_t count = size / 4;
    int declared = 0, written = 0, position = 0;
    for (size_t i = 2; i < count;) {
        const uint32_t op = Read(data, at + i * 4), kind = op & 0x7FF;
        const size_t length = kind != 0x35 ? (op >> 24) & 0x7F : i + 1 < count ? Read(data, at + i * 4 + 4) : 0;
        if (!length || length > count - i)
            return false;
        size_t to = i + 1;
        for (uint32_t last = op; kind != 0x35 && last >> 31 && to < i + length; to++)
            last = Read(data, at + to * 4);
        if (kind == 0x64 && length == 4 && (Read(data, at + i * 4 + 12) & 0xFFFF) == 1) {
            if ((op >> 11 & 15) != 4)
                return false;
            Write(data, at + i * 4, (op & ~(15u << 11)) | 5u << 11);
            position++;
        } else if (kind != 0x35 && to < i + length && Read(data, at + to * 4) == depth) {
            Write(data, at + to * 4, lower);
            (kind == 0x65 ? declared : written)++;
        }
        i += length;
    }
    return declared == 1 && written > 0 && position == 1;
}

// The list of outputs with its depth renamed, or empty.
std::vector<unsigned char> Outputs(const std::vector<unsigned char>& data, size_t at, size_t size)
{
    constexpr std::string_view depth("SV_Depth\0", 9), lower("SV_DepthLessEqual\0", 18);
    std::vector<unsigned char> out(data.begin() + ptrdiff_t(at), data.begin() + ptrdiff_t(at + size));
    const size_t count = size >= 8 ? Read(out, 0) : 0;
    for (size_t i = 0; i < count && 8 + (i + 1) * 24 <= size; i++) {
        const size_t name = Read(out, 8 + i * 24);
        if (name > size || size - name < depth.size() || size - name > depth.size() + 3 || std::memcmp(out.data() + name, depth.data(), depth.size()) != 0)
            continue;
        out.resize(name);
        out.insert(out.end(), lower.begin(), lower.end());
        while (out.size() % 4)
            out.push_back(0xAB);
        return out;
    }
    return {};
}

} // namespace

void Arm(std::string_view text)
{
    constexpr std::string_view depth = "o.depth";
    const size_t at = text.find(depth);
    if (at != std::string_view::npos && text.substr(at, kDepth.size()) == kDepth && text.find(depth, at + 1) == std::string_view::npos)
        g_armed = true;
}

bool Armed() { return g_armed; }

bool Match(const uint32_t* words, size_t count)
{
    return g_armed && std::find(words, words + count, kMask) != words + count && std::find(words, words + count, kMarked) != words + count;
}

bool Apply(std::vector<uint32_t>& code)
{
    constexpr uint32_t executionMode = 16, replacing = 12, less = 15;
    for (size_t i = 5; i < code.size();) {
        const size_t length = code[i] >> 16;
        if (!length || length > code.size() - i)
            return false;
        if ((code[i] & 0xFFFF) == executionMode && length == 3 && code[i + 2] == replacing) {
            const uint32_t mode[] = {code[i], code[i + 1], less};
            code.insert(code.begin() + ptrdiff_t(i), mode, mode + 3);
            return true;
        }
        i += length;
    }
    return false;
}

bool Apply(std::vector<unsigned char>& dxbc)
{
    if (dxbc.size() < 32 || std::memcmp(dxbc.data(), "DXBC", 4) != 0 || Read(dxbc, 24) != dxbc.size())
        return false;
    const size_t count = Read(dxbc, 28);
    if (count > 32 || dxbc.size() < 32 + count * 4)
        return false;
    std::vector<unsigned char> copy = dxbc;
    size_t outputs = 0;
    bool code = false;
    for (size_t i = 0; i < count; i++) {
        const size_t at = Read(copy, 32 + i * 4);
        if (at > copy.size() - 8 || Read(copy, at + 4) > copy.size() - at - 8)
            return false;
        if (!std::memcmp(copy.data() + at, "OSGN", 4))
            outputs = at;
        else if (!std::memcmp(copy.data() + at, "SHEX", 4))
            code = Code(copy, at + 8, Read(copy, at + 4));
    }
    if (!code || !outputs)
        return false;
    const size_t size = Read(copy, outputs + 4);
    const std::vector<unsigned char> list = Outputs(copy, outputs + 8, size);
    if (list.empty())
        return false;
    const auto from = copy.begin() + ptrdiff_t(outputs + 8);
    copy.insert(copy.erase(from, from + ptrdiff_t(size)), list.begin(), list.end());
    const uint32_t more = uint32_t(list.size() - size);
    Write(copy, outputs + 4, uint32_t(list.size()));
    Write(copy, 24, uint32_t(copy.size()));
    for (size_t i = 0; i < count; i++)
        if (Read(copy, 32 + i * 4) > outputs)
            Write(copy, 32 + i * 4, Read(copy, 32 + i * 4) + more);
    dxbc.swap(copy);
    return true;
}

void Report(bool accepted)
{
#ifndef CG_INK_STANDALONE
    static std::atomic<int> told{0};
    if (!(told.fetch_or(accepted ? 1 : 2) & (accepted ? 1 : 2)))
        Log(accepted ? "toon: hidden points are left out before the scene shader" : "toon: the driver wants the scene shader's depth as it was");
#endif
}

} // namespace cg::earlyz
