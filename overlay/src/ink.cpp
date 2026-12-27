#include "ink.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

#ifndef CG_INK_STANDALONE
#include <windows.h>

#include "fxaa.h"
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
constexpr std::string_view kShadeInk = "* ambient_visibility(uv) * ink(uv);";
// The alpha of fs_srgb and fs_plain.
constexpr std::string_view kSolid[] = {"p.pos.xy))), 1.0);", "p.pos.xy)), 1.0);"};
constexpr std::string_view kMarked[] = {"p.pos.xy))), mark(p.pos.xy));", "p.pos.xy)), mark(p.pos.xy));"};
constexpr size_t kMaxText = 0x4000;

// The game draws its HUD on a copy of the picture and this shader adds the difference.
constexpr std::string_view kHudBegin = "@group(0) @binding(0) var original: texture_2d<f32>;";
constexpr std::string_view kHudLast = "return background + delta;";
constexpr std::string_view kHudStock = R"(let background = textureLoad(original, vec2<i32>(i.position.xy), 0);
let delta = textureSampleLevel(after, linear_sampler, i.uv, 0.)
- textureSampleLevel(before, linear_sampler, i.uv, 0.);
return background + delta;)";
// The mark of scene_mark (toon.cpp) after the HUD: 3 where the HUD shows, the scene's own where it left alpha alone or drew
// a see-through quad. The HUD's copy can be smaller than the picture, so the mark cannot come out of the sum.
constexpr std::string_view kHudMarked = R"(let s = textureLoad(original, vec2<i32>(i.position.xy), 0);
let h = textureSampleLevel(after, linear_sampler, i.uv, 0.);
let d = h - textureSampleLevel(before, linear_sampler, i.uv, 0.);
let m = vec2<u32>(saturate(vec2<f32>(s.a + d.a, s.a)) * 255. + 0.5);
let keep = abs(d.a) < 0.002 || (h.a < 0.1 && all(abs(d.rgb) < vec3<f32>(0.002)));
return vec4<f32>(s.rgb + d.rgb, f32((m.x & 252u) | select(3u, m.y & 3u, keep)) / 255.);)";

// Stored Z is linear across a flat surface on screen, so its second difference is 0 on floors and walls at any angle.
// It is positive on the nearer side of a silhouette: the line sits on the object and is a darker shade of it.
// The two samples of a pair must be the same whole number of texels away, or the slope of the floor shows up.
// Lines come after the spells, so they fade where a fire is burnt out to white.
// crt.w: bits 0-6 strength in percent, 7-11 width in quarter pixels, 12-16 threshold, 17-21 distance fade (31 = none), 22 the glow is on.
// The two lowest bits of alpha are scene_mark's (toon.cpp): 1 and 2 get lines. While the glow (post.h) is on, mark hands on
// 0 for the HUD, 2/3 for what does not glow itself and 254/255 for the rest in the frame's alpha. The client draws its own
// windows (Options) after this shader, which makes alpha 1 there. The glow puts 0 and 2/3 back to 1.
constexpr std::string_view kInk = R"(fn scene_at(p: vec2<i32>) -> vec4<f32> {
let c = textureLoad(src, clamp(p, vec2<i32>(0), vec2<i32>(textureDimensions(src)) - vec2<i32>(1)), 0);
return vec4<f32>(c.rgb, f32(u32(c.a * 255.0 + 0.5) & 3u));
}
fn mark(position: vec2<f32>) -> f32 {
if (effects.crt.w < 4194304.0) { return 1.0; }
let m = scene_at(vec2<i32>((display_uv(position) - crtc.offset.xy) * vec2<f32>(textureDimensions(src)))).a;
return select(select(0.9961, 0.6667, m == 1.0), 0.0, m == 3.0);
}
fn ink_z(p: vec2<i32>) -> f32 {
let hi = vec2<i32>(textureDimensions(scene_depth)) - vec2<i32>(1);
return textureLoad(scene_depth, clamp(p, vec2<i32>(0), hi), 0).r;
}
fn ink(uv: vec2<f32>) -> f32 {
let v = u32(effects.crt.w);
if ((v & 127u) == 0u) { return 1.0; }
let dims = vec2<f32>(textureDimensions(scene_depth));
let p = vec2<i32>(floor((uv - crtc.offset.xy) * dims));
let z = ink_z(p);
let c = scene_at(vec2<i32>((uv - crtc.offset.xy) * vec2<f32>(textureDimensions(src))));
if (z <= 0.0 || c.a == 0.0 || c.a == 3.0) { return 1.0; }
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
line *= 1.0 - smoothstep(0.85, 1.0, min(c.r, min(c.g, c.b)));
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
        Count(out, "effects.crt.w") != 0 || Count(out, "ink") != 0 || Count(out, kSolid[0]) != 1 || Count(out, kSolid[1]) != 1) {
        why = "the shader changed";
        return false;
    }
    out.replace(out.find(kShade), kShade.size(), kShadeInk);
    for (int i = 0; i < 2; i++)
        out.replace(out.find(kSolid[i]), kSolid[i].size(), kMarked[i]);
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

bool RewriteHud(char* text, size_t size, std::string& why)
{
    std::string out = Compact(std::string_view(text, size));
    if (Count(out, kHudStock) != 1) {
        why = "the shader changed";
        return false;
    }
    out.replace(out.find(kHudStock), kHudStock.size(), kHudMarked);
    out = Squeeze(out);
    if (out.size() > size) {
        why = "no room (" + std::to_string(out.size()) + " of " + std::to_string(size) + " bytes)";
        return false;
    }
    out.resize(size, ' ');
    std::memcpy(text, out.data(), size);
    return true;
}

char* FindHud(char* data, size_t size, size_t& length)
{
    const std::string_view all(data, size);
    const size_t at = all.find(kHudBegin);
    if (at == std::string_view::npos)
        return nullptr;
    const std::string_view text = all.substr(at, kMaxText);
    const size_t last = text.find(kHudLast);
    const size_t end = last == std::string_view::npos ? last : text.find("\n}", last);
    if (end == std::string_view::npos || text.find('\0') < end)
        return nullptr;
    length = end + 2;
    return data + at;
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
// The HUD's shader is within this many bytes of the present shader.
constexpr size_t kHudNear = 0x10000;
std::atomic<bool> g_marks{false};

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

bool Marks() { return g_marks; }

char* Once(char* (*find)(char*, size_t, size_t&), char* data, size_t size, size_t& length)
{
    char* text = find(data, size, length);
    size_t other = 0;
    return text && !find(text + length, size - size_t(text + length - data), other) ? text : nullptr;
}

namespace {

bool Write(char* text, const std::string& copy)
{
    DWORD old = 0;
    if (!VirtualProtect(text, copy.size(), PAGE_READWRITE, &old))
        return false;
    std::memcpy(text, copy.data(), copy.size());
    VirtualProtect(text, copy.size(), old, &old);
    return true;
}

void EditHud(char* data, size_t size, const char* present)
{
    const size_t at = size_t(present - data), from = at > kHudNear ? at - kHudNear : 0;
    size_t length = 0;
    char* text = FindHud(data + from, (size - from > 2 * kHudNear ? 2 * kHudNear : size - from), length);
    std::string copy(text ? text : "", length), why = "not found";
    if (!text || !RewriteHud(copy.data(), length, why))
        Log("ink: see-through HUD parts hide outlines and glow, %s", why.c_str());
    else if (!Write(text, copy))
        Log("ink: the HUD shader could not be written (%lu)", GetLastError());
}

} // namespace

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
    if (!Write(text, copy)) {
        Log("ink: off, the shader text could not be written (%lu)", GetLastError());
        return;
    }
    g_marks = true;
    EditHud(data, size, text);
    if (!fxaa::Edit(why))
        Log("ink: the client's FXAA hides outlines and glow, %s", why.c_str());
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    Log("ink: outlines added to the present shader at +0x%llX in %lld us", (unsigned long long)(text - image),
        (long long)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart));
}

#endif

} // namespace cg::ink
