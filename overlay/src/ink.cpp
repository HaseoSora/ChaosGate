#include "ink.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

#ifndef CG_INK_STANDALONE
#include <windows.h>

#include "log.h"
#include "ultrawide.h"
#endif

namespace cg::ink {
namespace {

constexpr std::string_view kBegin = "@group(0) @binding(0) var src: texture_2d<f32>;";
constexpr std::string_view kDepth = "@group(0) @binding(3) var scene_depth: texture_2d<f32>;";
constexpr std::string_view kEffects = "struct PresentationEffects { base: vec4<f32>, crt: vec4<f32> };";
constexpr std::string_view kLast = "fn fs_overlay_plain(";
constexpr std::string_view kEnhanced = "fn enhanced(uv: vec2<f32>) -> vec3<f32> {";
constexpr std::string_view kShade = "* ambient_visibility(uv);";
constexpr std::string_view kShadeInk = "* ambient_visibility(uv) * ink(uv);\nc = glow(uv, c);";
constexpr size_t kMaxText = 0x4000;

// Stored Z is linear across a flat surface on screen, so its second difference is 0 on floors and walls at any angle.
// It is positive on the nearer side of a silhouette: the line sits on the object and is a darker shade of it.
// The two samples of a pair must be the same whole number of texels away, or the slope of the floor shows up.
// crt.w: bits 0-6 strength in percent, 7-11 width in quarter pixels, 12-16 threshold, 17-21 distance fade (31 = none).
// From 2^22 on it is (2^22 + those bits) * 2^glow, with the glow from 0 to 31.
// The glow reads 32 points a pixel, 128 for each 2 x 2 pixels, on a spiral that is closest in the middle.
// Bright surroundings hold it back, so a lamp in a dark room glows and a desert at noon does not.
// scene_mark in toon.cpp clears the lowest bit of alpha where the HUD is drawn; it gets no line and no glow.
constexpr std::string_view kInk = R"(fn ink_bits() -> vec2<u32> {
let b = bitcast<u32>(effects.crt.w);
if (b < 0x4A800000u) { return vec2<u32>(u32(effects.crt.w), 0u); }
return vec2<u32>((b & 0x7FFFFFu) >> 1u, (b >> 23u) - 149u);
}
fn scene_at(p: vec2<i32>) -> vec4<f32> {
let c = textureLoad(src, clamp(p, vec2<i32>(0), vec2<i32>(textureDimensions(src)) - vec2<i32>(1)), 0);
return vec4<f32>(c.rgb, f32(u32(c.a * 255.0 + 0.5) & 1u));
}
fn glow(uv: vec2<f32>, c: vec3<f32>) -> vec3<f32> {
let much = ink_bits().y;
if (much == 0u) { return c; }
let dims = vec2<f32>(textureDimensions(src));
let at = (uv - crtc.offset.xy) * dims;
let q = vec2<u32>(floor(uv * crtc.viewport.zw + crtc.viewport.xy)) & vec2<u32>(1u);
let turn = f32(q.x + 2u * q.y);
let reach = 0.085 * dims.y * vec2<f32>(dims.x / dims.y * crtc.viewport.w / crtc.viewport.z, 1.0);
var way = vec2<f32>(cos(turn * 2.3999632), sin(turn * 2.3999632));
var sum = vec4<f32>(0.0);
for (var i = 0; i < 32; i++) {
let r = pow((f32(i * 4) + turn + 0.5) / 128.0, 0.75);
let s = scene_at(vec2<i32>(at + way * r * reach));
let near = (1.0 - r * r) * (1.0 - r * r);
sum += near * vec4<f32>(s.rgb * s.a * smoothstep(0.6, 1.0, max(s.r, max(s.g, s.b))), luminance(mix(c, s.rgb, s.a)));
way = vec2<f32>(way.y * 0.174182 - way.x * 0.984713, way.x * -0.174182 - way.y * 0.984713);
}
let side = vec2<f32>(0.5) - vec2<f32>(q);
sum += dpdxFine(sum) * side.x;
sum += dpdyFine(sum) * side.y;
let light = min(sum.rgb * f32(much) / 70.0 * (1.0 - smoothstep(2.0, 6.0, sum.a)), vec3<f32>(1.0));
return select(c, vec3<f32>(1.0) - (vec3<f32>(1.0) - c) * (vec3<f32>(1.0) - light), scene_at(vec2<i32>(at)).a > 0.0);
}
fn ink_z(p: vec2<i32>) -> f32 {
let hi = vec2<i32>(textureDimensions(scene_depth)) - vec2<i32>(1);
return textureLoad(scene_depth, clamp(p, vec2<i32>(0), hi), 0).r;
}
fn ink(uv: vec2<f32>) -> f32 {
let v = ink_bits().x;
if (v == 0u) { return 1.0; }
let dims = vec2<f32>(textureDimensions(scene_depth));
let p = vec2<i32>(floor((uv - crtc.offset.xy) * dims));
let z = ink_z(p);
if (z <= 0.0 || scene_at(vec2<i32>((uv - crtc.offset.xy) * vec2<f32>(textureDimensions(src)))).a == 0.0) { return 1.0; }
let reach = f32((v >> 7u) & 31u) * 0.25 * dims / crtc.viewport.zw;
let low = 0.01 * f32(((v >> 12u) & 31u) + 1u);
let dirs = array<vec2<i32>, 4>(vec2<i32>(1, 0), vec2<i32>(0, 1), vec2<i32>(1, 1), vec2<i32>(1, -1));
var line = 0.0;
for (var i = 0; i < 4; i++) {
let far = max(reach * select(1.0, 0.7, i > 1), vec2<f32>(1.0));
let a = dirs[i] * vec2<i32>(floor(far + 0.5));
let b = dirs[i] * vec2<i32>(max(floor(far * 0.5 + 0.5), vec2<f32>(1.0)));
let outer = 2.0 * z - ink_z(p + a) - ink_z(p - a);
let inner = 2.0 * z - ink_z(p + b) - ink_z(p - b);
line = max(line, 0.5 * (smoothstep(low, low * 2.0, outer / z) + smoothstep(low, low * 2.0, inner / z)));
}
let fade = (v >> 17u) & 31u;
if (fade < 31u) {
let start = exp2(-8.0 - 0.5 * f32(fade));
line *= smoothstep(start * 0.25, start, z);
}
return 1.0 - line * f32(v & 127u) * 0.01;
}
)";

size_t Count(std::string_view text, std::string_view part)
{
    size_t n = 0;
    for (size_t at = text.find(part); at != std::string_view::npos; at = text.find(part, at + part.size()))
        n++;
    return n;
}

} // namespace

std::string Compact(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    while (!text.empty()) {
        const size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
        line = line.substr(0, line.find("//"));
        const size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string_view::npos)
            continue;
        line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
        out.append(line);
        out.push_back('\n');
    }
    return out;
}

std::string Squeeze(std::string_view text)
{
    const auto word = [](char c) { return c == '.' || c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    const auto sign = [](char c) { return std::string_view("+-*/%<>=&|!").find(c) != std::string_view::npos; };
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] != ' ' && text[i] != '\n') {
            out.push_back(text[i]);
            continue;
        }
        if (out.empty() || i + 1 == text.size())
            continue;
        const char before = out.back(), after = text[i + 1];
        if ((word(before) && word(after)) || (sign(before) && sign(after)))
            out.push_back(text[i]);
    }
    // WGSL's own short names.
    for (const char* name : {"vec2<f32>", "vec3<f32>", "vec4<f32>", "vec2<i32>", "vec2<u32>"})
        for (size_t at = out.find(name); at != std::string::npos; at = out.find(name, at + 5))
            out.replace(at, 9, std::string(name, 4) + name[5]);
    return out;
}

bool Rewrite(char* text, size_t size, std::string& why, bool wide)
{
    const std::string_view source(text, size);
    if (source.find("/*") != std::string_view::npos) {
        why = "block comments";
        return false;
    }
    std::string out = Compact(source);
    if (Count(out, kDepth) != 1 || Count(out, kEffects) != 1 || Count(out, kEnhanced) != 1 || Count(out, kShade) != 1 ||
        Count(out, "effects.crt.w") != 0 || Count(out, "ink") != 0 || Count(out, "glow(") != 0) {
        why = "the shader changed";
        return false;
    }
    out.replace(out.find(kShade), kShade.size(), kShadeInk);
    out.insert(out.find(kEnhanced), kInk);
    if (wide) {
        constexpr std::string_view at = "position - crtc.viewport.xy";
        if (Count(out, at) != 1) { why = "display coordinate changed"; return false; }
        out.replace(out.find(at), at.size(),
            "vec2<f32>(position.x * 1.000013 + 0.000013, position.y) - crtc.viewport.xy");
    }
    out = Squeeze(out);
    if (out.size() > size) {
        why = "no room (" + std::to_string(out.size()) + " of " + std::to_string(size) + " bytes)";
        return false;
    }
    out.resize(size, ' ');
    std::memcpy(text, out.data(), size);
    return true;
}

char* Find(char* data, size_t size, size_t& length)
{
    const std::string_view all(data, size);
    for (size_t at = all.find(kBegin); at != std::string_view::npos; at = all.find(kBegin, at + 1)) {
        const std::string_view text = all.substr(at, kMaxText);
        const size_t last = text.find(kLast);
        const size_t end = last == std::string_view::npos ? last : text.find("\n}", last);
        if (end == std::string_view::npos || text.find('\0') < end)
            continue;
        length = end + 2;
        return data + at;
    }
    return nullptr;
}

#ifndef CG_INK_STANDALONE

namespace {

// Where client 0.1.825a keeps the text; anywhere else costs a scan of the read-only data.
constexpr uint32_t kHintRva = 0x376C020;

} // namespace

bool ReadOnlyData(char*& data, size_t& size, char*& image)
{
    image = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, s++) {
        if (std::memcmp(s->Name, ".rdata", 7) != 0)
            continue;
        data = image + s->VirtualAddress;
        size = s->Misc.VirtualSize;
        return true;
    }
    return false;
}

char* Once(char* (*find)(char*, size_t, size_t&), char* data, size_t size, size_t& length)
{
    char* text = find(data, size, length);
    size_t other = 0;
    return text && !find(text + length, size - size_t(text + length - data), other) ? text : nullptr;
}

void EditShader(bool vulkan)
{
    static std::atomic<bool> done{false};
    if (done.exchange(true))
        return;
    const std::wstring ini = HomeDir() + L"\\overlay.ini";
    if (GetPrivateProfileIntW(L"celshading", L"enabled", 0, ini.c_str()) != 1)
        return;
    // Ultrawide's present patch matches the hash of the untouched shader.
    if (!vulkan && ultrawide::Enabled()) {
        Log("ink: off, Fragment Ultrawide is on");
        return;
    }
    LARGE_INTEGER t0, t1, f;
    QueryPerformanceCounter(&t0);
    char *data = nullptr, *image = nullptr;
    size_t size = 0, length = 0;
    if (!ReadOnlyData(data, size, image)) {
        Log("ink: off, the client has no .rdata");
        return;
    }
    char* text = nullptr;
    const size_t hint = size_t(image + kHintRva - data);
    if (image + kHintRva >= data && hint < size && size - hint > kMaxText &&
        std::memcmp(data + hint, kBegin.data(), kBegin.size()) == 0)
        text = Find(data + hint, kMaxText, length);
    if (!text)
        text = Once(Find, data, size, length);
    if (!text) {
        Log("ink: off, the present shader was not found");
        return;
    }
    std::string copy(text, length), why;
    if (!Rewrite(copy.data(), length, why, vulkan && ultrawide::Enabled())) {
        Log("ink: off, %s", why.c_str());
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(text, length, PAGE_READWRITE, &old)) {
        Log("ink: off, the shader text could not be written (%lu)", GetLastError());
        return;
    }
    std::memcpy(text, copy.data(), length);
    VirtualProtect(text, length, old, &old);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    Log("ink: outlines added to the present shader at +0x%llX in %lld us", (unsigned long long)(text - image),
        (long long)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart));
}

#endif

} // namespace cg::ink
