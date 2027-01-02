#include "toon.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string_view>
#include <utility>

#include "four.h"
#include "ink.h"
#include "spell.h"
#include "steady.h"

#ifndef CG_INK_STANDALONE
#include <windows.h>

#include "area.h"
#include "codewrite.h"
#include "earlyz.h"
#include "light.h"
#include "log.h"
#include "memory.h"
#include "order.h"
#include "place.h"
#include "scenery.h"
#include "shadow.h"
#include "shapes.h"
#include "ultrawide.h"
#endif

namespace cg::toon {
namespace {

constexpr std::string_view kBegin = "@group(0) @binding(0) var tex: texture_2d<f32>;";
constexpr std::string_view kLast = "o.depth = floor(i.pos.z * 4294967296.0) / 4294967296.0;";
constexpr std::string_view kFragment = "@fragment\nfn fs(i: VOut) -> FOut {";
constexpr std::string_view kColour = "let vc = i.colour;";
constexpr std::string_view kColourToon = "var vc = i.colour;\nif ((p & 0x2800000u) == 0x2000000u) { vc = toon(i, t.rgb, slope); }";
constexpr std::string_view kAlpha = "clamp(a / 128.0, 0.0, 1.0));";
// The two lowest bits of alpha: 0 a sprite, 1 a lit body, 2 scene, 3 flat drawing over it. The present shader reads them.
// Blending reads this alpha too, so it moves by the least that gives those bits.
constexpr std::string_view kAlphaMarked = "(floor(clamp(a * 0.498046875 + 0.375 - i.mark * 0.25, 0.0, 63.0)) * 4.0 + i.mark) / 255.0);\n"
                                          "if (((p & 0x10000000u) != 0u) & (a < 0.75)) { discard; }";
constexpr std::string_view kInput = "@location(7) @interpolate(linear) screen_uv: vec2<f32>,";
constexpr std::string_view kInputMark = "\n@location(8) @interpolate(flat) mark: f32,\n@location(9) @interpolate(flat) toon_area: vec3f,";
constexpr std::string_view kCorner = "o.screen_uv = v.uv;";
constexpr std::string_view kCornerMark = "\no.mark = scene_mark(v.params, v.clip.w);\no.toon_area = toon_parts(-4.0 - v.pattern_blend.z).xyz * (127.0 / 63.0);";
constexpr size_t kMaxText = 0x4000;

// params bit 25 alone is ours; the client sets it only on water, with bit 23. Marked vertices: light angle in colour.r, view angle
// in colour.g, lit colour in region, style in pattern_blend (z: -1 on an outline, else -4 minus the shadow's colour).
constexpr uint32_t kMarked = 1u << 25;
// Set by Flat, unused by the client: nothing to see where alpha is 0, a sprite that writes depth, part of the scene.
constexpr uint32_t kClear = 1u << 28, kSprite = 1u << 29, kInScene = 1u << 30;
// A character or a monster. Unused by the client.
constexpr uint32_t kBody = 1u << 31;
constexpr std::string_view kAfterTexture = "if ((i.params & (1u << 21u)) != 0u) {";
// fxc moves a slope into the only branch that uses it, so every test that differs between points uses the slopes too.
constexpr std::string_view kSlope = R"(var slope = vec2f();
if ((i.params & 0x2800000u) == 0x2000000u) { slope = fwidth(vec2f(i.colour.r, abs(i.colour.g))); }
)";
// The client draws every part twice, the second time (bit 19) only to keep the points that fail the alpha test.
constexpr std::string_view kDrop = R"(if ((i.params & 0x6800FFu) == 0x800BCu) {
if ((select(t.a * 127.5, 128.0, t.a >= 1.0) * floor(i.colour.a + 0.03125) >= f32((i.params >> 1u) & 0x7F80u)) & (slope.x + slope.y >= 0.0)) { discard; return FOut(); }
}
)";
constexpr std::string_view kToon = R"(fn scene_mark(p: u32, w: f32) -> f32 { return select(2.0 - f32((p >> 28u) & 2u) - f32(p >> 31u), 3.0, w == 1.0 && (p & 0x40C00000u) == 0u); }
fn toon_parts(v: f32) -> vec4f {
let q = floor(v * vec3f(1.0 / 128.0, 1.0 / 16384.0, 1.0 / 2097152.0));
return vec4f((vec3f(v, q.xy) - q * 128.0) / 127.0, q.z / 7.0);
}
fn toon(i: VOut, t: vec3f, slope: vec2f) -> vec4f {
let k = i.colour.r;
let e = abs(i.colour.g);
let w = slope.x + 0.005;
let v = slope.y + 0.01;
let c = unpack4x8unorm(i.region);
let s = i.pattern_blend;
if (s.z == -1.0) { return vec4f(c.rgb * 128.0, i.colour.a); }
let x = toon_parts(s.x);
let y = toon_parts(s.y);
let at = k - (y.z * 2.0 - 1.0);
let g = 0.5 / (x.z * 0.5 + w);
let lit = smoothstep(0.0, 1.0, at * g + 0.5);
var much = vec3f(1.0);
if (lit < 1.0) {
let far = smoothstep(0.0, 1.0, (at + 0.45) * g + 0.5);
let hue = mix(vec3f(1.0), t / max(max(t.r, max(t.g, t.b)), 0.01), x.w);
let m = y.w;
let deep = x.x * mix(1.0, mix(1.3, 0.62, dot(t, vec3f(0.3, 0.59, 0.11))), m);
let warm = smoothstep(-0.02, 0.18, t.r - t.b);
let kind = mix(vec3f(0.84, 0.94, 1.12), vec3f(1.03, 0.92, 0.82), warm);
let area = mix(i.toon_area, vec3f(1.0), 0.6 * warm * m);
let dark = hue * mix(vec3f(1.0), kind, m) * area * (vec3f(1.0) - deep * vec3f(1.0, 1.0, 0.92)) * (1.0 - (1.0 - far) * x.y);
much = mix(dark, much, lit);
}
if ((lit > 0.0) & (e < 0.3 + v)) { much = much + lit * (1.0 - smoothstep(0.3 - v, 0.3 + v, e)) * y.x; }
if (lit > 0.0) { much = much + lit * smoothstep(0.95 - w, 0.95 + w, (k + e) / (c.a * 2.0 + 0.01)) * y.y; }
return vec4f(c.rgb * 128.0 * much, i.colour.a);
}
)";

// The client's text from kAfterTexture to the end of its alpha test. kDrop repeats that test.
constexpr std::string_view kResult = "var o: FOut;";
constexpr uint64_t kKnownTest = 0x6AB491463A8ACFEC;

uint64_t Hash(std::string_view text)
{
    uint64_t h = 0xCBF29CE484222325;
    for (const char c : text)
        h = (h ^ uint8_t(c)) * 0x100000001B3;
    return h;
}

size_t Count(std::string_view text, std::string_view part)
{
    size_t n = 0;
    for (size_t at = text.find(part); at != std::string_view::npos; at = text.find(part, at + part.size()))
        n++;
    return n;
}

float Bright(const float* c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }

int KeyLight(const Lights& l)
{
    int key = 0;
    for (int i = 1; i < 3; i++)
        if (Bright(l.colour[i]) > Bright(l.colour[key]))
            key = i;
    return key;
}

// How much each light counts as the one that draws the shadow. Blended lights count the same, or the sum would jump with them.
void Shares(const Lights& l, float* share)
{
    const steady::Kind kind = steady::KindOf(l);
    const int key = kind == steady::kMain ? 0 : KeyLight(l);
    for (int i = 0; i < 3; i++)
        share[i] = kind == steady::kBlend ? steady::kBlendShare : float(i == key);
}

} // namespace

bool Rewrite(char* text, size_t size, std::string& why, bool wide)
{
    const std::string_view source(text, size);
    if (source.find("/*") != std::string_view::npos) {
        why = "block comments";
        return false;
    }
    std::string out = ink::Compact(source);
    if (Count(out, kFragment) != 1 || Count(out, kColour) != 1 || Count(out, "let p = i.params;") != 1 || Count(out, "toon") != 0 || Count(out, "i.colour") != 1 ||
        Count(out, "25u") != 0 || Count(out, "28u") != 0 || Count(out, "31u") != 0 || Count(out, kAlpha) != 1 || Count(out, "if (i.pattern_blend.z > 0.0) {") != 1 ||
        Count(out, kInput) != 1 || Count(out, kCorner) != 1 || Count(out, "@location(8)") != 0 || Count(out, "@location(9)") != 0 ||
        Count(out, "mark") != 0 || Count(out, "slope") != 0 || Count(out, kAfterTexture) != 1) {
        why = "the shader changed";
        return false;
    }
    const size_t from = out.find(kAfterTexture), to = out.find(kResult);
    const bool known = to != std::string::npos && to > from && Hash(std::string_view(out).substr(from, to - from)) == kKnownTest;
    out.replace(out.find(kColour), kColour.size(), kColourToon);
    out.replace(out.find(kAlpha), kAlpha.size(), kAlphaMarked);
    if (known)
        out.insert(out.find(kAfterTexture), kDrop);
    out.insert(known ? out.find(kDrop) : out.find(kAfterTexture), kSlope);
    out.insert(out.find(kFragment), kToon);
    out.insert(out.find(kInput) + kInput.size(), kInputMark);
    out.insert(out.find(kCorner) + kCorner.size(), kCornerMark);
    if (wide) {
        constexpr std::string_view pos = "o.pos = v.clip;";
        constexpr std::string_view fs = "fn fs(i: VOut) -> FOut {";
        if (Count(out, pos) != 1 || Count(out, fs) != 1) { why = "scene inputs changed"; return false; }
        out.insert(out.find(pos) + pos.size(), R"(
let x = v.clip.x;
let y = v.clip.y;
let caret = y < -0.52 && x < 0.35 && v.colour.r > v.colour.g && v.colour.g >= v.colour.b && v.colour.g > 0.0;
let chat = (caret || (v.colour.b >= v.colour.r && v.colour.b >= v.colour.g)) && v.clip.w == 1.0 && all(v.uv == vec2<f32>(0.001953125)) && (v.params & 0xAFFFFFFFu) == 0u &&
    x > -1.0001 && x < -0.490013 && y > -0.630013 && y < -0.222013 &&
    ((y > -0.650 && (y < 0.533 || y > 0.547)) || x < -0.4739 || (x > -0.464 && x < -0.0635) || x > -0.0535 || y < -0.565013);
o.pos.x = x * 1.000017 + select(0.0, 0.000017, chat);)");
        out.replace(out.find(fs), fs.size(), R"(fn fs(input_v: VOut) -> FOut {
var i = input_v;
let d = textureDimensions(tex);
let n = d.x / 512u;
let scene = n >= 1u && n <= 16u && d.x == n * 512u && d.y == n * 448u;
i.uv.x = select(i.uv.x, i.uv.x * 1.000019 + 0.000019, scene);
i.screen_uv.x = select(i.screen_uv.x, i.screen_uv.x * 1.000019 + 0.000019, scene);)");
    }
    // A line break after one of these separates nothing.
    size_t kept = 0;
    char last = 0;
    for (const char c : out) {
        if (c != '\n' || !std::strchr(";{},", last))
            out[kept++] = c;
        last = c;
    }
    out.resize(kept);
    if (out.size() > size) {
        why = "no room (" + std::to_string(out.size()) + " of " + std::to_string(size) + " bytes)";
        return false;
    }
    out.resize(size, ' ');
    std::memcpy(text, out.data(), size);
    why = known ? "" : "the alpha test changed, the second copy of each part runs in full";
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

namespace {

float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

void Normalize(float* v)
{
    const float length = std::sqrt(Dot(v, v));
    for (int i = 0; i < 3; i++)
        v[i] = length > 1e-9f ? v[i] / length : 0.0f;
}

// The matrix is column major. w, the distance into the screen, grows along (m3, m7, m11); the x and y rows hold a part of
// it too, because the client's screen centre is not 0.
struct Camera {
    float view[3], right[3], up[3];
};
Camera Look(const float* m)
{
    Camera c = {{-m[3], -m[7], -m[11]}, {m[0], m[4], m[8]}, {-m[1], -m[5], -m[9]}};
    Normalize(c.view);
    for (float* axis : {c.right, c.up}) {
        const float along = Dot(axis, c.view);
        for (int i = 0; i < 3; i++)
            axis[i] -= along * c.view[i];
        Normalize(axis);
    }
    return c;
}

// Brings the key light down toward the horizon, so models keep a shaded side. z is up in the space of the normals. It must
// not depend on the camera, or the shading slides over the models as the view turns.
void KeyDirection(const Lights& l, float side, float* light)
{
    const bool steady = steady::KindOf(l) != steady::kNone;
    const int key = steady ? 0 : KeyLight(l);
    std::memcpy(light, l.dir[key], 12);
    Normalize(light);
    // A light from straight above takes its side from the other lights.
    const float flat = std::sqrt(light[0] * light[0] + light[1] * light[1]);
    if (flat < 0.1f && !steady) {
        for (int i = 0; i < 3; i++) {
            if (i == key)
                continue;
            for (int c = 0; c < 2; c++)
                light[c] += (0.1f - flat) * Bright(l.colour[i]) * l.dir[i][c];
        }
    }
    light[2] *= 1.0f - 0.9f * std::clamp(side, 0.0f, 1.0f);
    if (Dot(light, light) < 1e-6f)
        light[2] = 1.0f;
    Normalize(light);
}

uint32_t Bits(float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 127.0f + 0.5f); }

// A unit vector's screen part as one whole number a float holds exactly.
four::F PackSide(four::F x, four::F y)
{
    const auto part = [](four::F v) { return four::Whole(four::Clamp(v * 0.5f + 0.5f, 0.0f, 1.0f) * 4095.0f + 0.5f); };
    return _mm_cvtepi32_ps(__m128i(part(x) | part(y) << 12));
}
void UnpackSide(float packed, float& x, float& y)
{
    const uint32_t v = uint32_t(packed);
    x = float(v & 4095u) / 2047.5f - 1.0f;
    y = float(v >> 12) / 2047.5f - 1.0f;
}

} // namespace

Draw Describe(const Lights& l, const float* matrix, const Style& style)
{
    float share[3], power = 0.0f;
    Shares(l, share);
    for (int i = 0; i < 3; i++)
        power += share[i] * Bright(l.colour[i]);
    Draw d{};
    const float y[3] = {matrix[1], matrix[5], matrix[9]}, w[3] = {matrix[3], matrix[7], matrix[11]};
    d.focal = std::sqrt(Dot(y, y) / std::max(Dot(w, w), 1e-9f));
    // The highlight needs the length of light + view; both are unit vectors.
    const Camera camera = Look(matrix);
    float light[3];
    KeyDirection(l, style.side, light);
    const float half = std::sqrt(std::max(0.0f, 2.0f + 2.0f * Dot(light, camera.view)));
    d.lit = uint32_t(std::clamp(half * 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f) << 24;
    d.line = 0xFF000000u;
    const float tint = std::clamp(style.tint, 0.0f, 1.0f);
    float full[3], most = 0.0f;
    for (int c = 0; c < 3; c++) {
        full[c] = l.ambient[c];
        for (int i = 0; i < 3; i++)
            full[c] += (steady::kFill + steady::kKey * share[i]) * l.colour[i][c];
        most = std::max(most, full[c]);
    }
    // A light brighter than white keeps some of its colour.
    const float over = std::max(1.0f, most * 0.9f);
    for (int c = 0; c < 3; c++) {
        const float v = 0.5f * (std::min(full[c], 1.0f) + std::clamp(full[c] / over, 0.0f, 1.0f));
        d.lit |= uint32_t(v * 255.0f + 0.5f) << (8 * c);
        d.line |= uint32_t(v * tint * 255.0f + 0.5f) << (8 * c);
    }
    // A weak key light casts a weak shadow.
    const float cast = std::clamp(0.5f * power / 0.12f, 0.0f, 1.0f);
    d.shade = float(Bits(style.shadow * cast) | Bits(style.deep * cast) << 7 | Bits(style.soft) << 14 |
                    uint32_t(std::clamp(style.rich * cast, 0.0f, 1.0f) * 7.0f + 0.5f) << 21);
    d.shine = float(Bits(style.rim * cast) | Bits(style.highlight * cast) << 7 | Bits(style.edge * 0.5f + 0.5f) << 14 |
                    uint32_t(std::clamp(style.material, 0.0f, 1.0f) * 7.0f + 0.5f) << 21);
    // What the main light does not reach has the colour of the ambient light, at the same brightness. 63 is 1.
    float all[3];
    for (int c = 0; c < 3; c++)
        all[c] = float(d.lit >> (8 * c) & 255u);
    const float dim = Bright(l.ambient), much = dim > 0.02f ? std::clamp(style.place, 0.0f, 1.0f) : 0.0f;
    uint32_t tone = 0;
    for (int c = 0; c < 3; c++) {
        const float part = much > 0.0f ? l.ambient[c] / dim * Bright(all) / std::max(all[c], 1.0f) : 1.0f, turned = part * std::sqrt(part);
        tone |= Bits((1.0f + (std::clamp(turned, 0.7f, 1.25f) - 1.0f) * much) * (63.0f / 127.0f)) << (7 * c);
    }
    d.tint = -4.0f - float(tone);
    return d;
}

bool IsHead(size_t vertices, uint32_t bone)
{
    static constexpr uint32_t kHeads[] = {
#include "heads.inc"
    };
    return vertices < 0x10000 && bone < 0x100 && std::binary_search(std::begin(kHeads), std::end(kHeads), uint32_t(vertices) << 8 | bone);
}

Style HeadStyle(Style style)
{
    const float face = std::clamp(style.face, 0.0f, 1.0f);
    style.side *= 1.0f - 0.3f * face;
    style.edge -= 0.38f * face;
    style.shadow *= 1.0f - 0.4f * face;
    style.deep *= 1.0f - face;
    return style;
}

void Angles(const Lights& l, const float* m, const float* n, float* colour, size_t count, float side)
{
    const Camera c = Look(m);
    float key[3];
    KeyDirection(l, side, key);
    four::Points(n, colour, count, [&](const float* normal, float* out) {
        four::F x, y, z, k[3], alpha;
        four::Columns(normal, x, y, z);
        four::Columns(out, k[0], k[1], k[2], alpha);
        const auto along = [&](const float* axis) { return x * axis[0] + y * axis[1] + z * axis[2]; };
        four::Store(out, along(key), along(c.view), PackSide(along(c.right), along(c.up)), alpha);
    });
}

void Mark(const Draw& d, uint8_t* vertex, size_t count, bool body)
{
    uint8_t style[16];
    std::memcpy(style, &d.lit, 4);
    std::memcpy(style + 4, &d.shade, 4);
    std::memcpy(style + 8, &d.shine, 4);
    std::memcpy(style + 12, &d.tint, 4);
    const __m128i all = _mm_loadu_si128(reinterpret_cast<const __m128i*>(style));
    const uint32_t bits = body ? kMarked | kBody : kMarked;
    for (size_t i = 0; i < count; i++, vertex += 0x44) {
        uint32_t params;
        std::memcpy(&params, vertex + 0x28, 4);
        params |= bits;
        std::memcpy(vertex + 0x28, &params, 4);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(vertex + 0x34), all);
    }
}

void Shell(const Draw& d, const Style& style, const uint8_t* vertex, size_t count, const uint32_t* index, size_t indices,
           float screenWidth, float screenHeight, std::vector<uint8_t>& outVertex, std::vector<uint32_t>& outIndex)
{
    // Distances are in the client's units: a character is about 160 tall and the town camera about 1850 away from it.
    constexpr float kNear = 8.01f, kFull = 1900.0f, kPush = 1.2f, kFacing = 0.5f, kGone = 6000.0f;
    outVertex.clear();
    outIndex.clear();
    float nearest = 1e9f;
    for (size_t i = 0; i < count; i += 1 + count / 16) {
        float w;
        std::memcpy(&w, vertex + i * 0x44 + 12, 4);
        if (w > 0.0f)
            nearest = std::min(nearest, w);
    }
    if (nearest > kGone)
        return;
    if (count < 3 || indices < 3 || style.width <= 0.0f || screenWidth < 1.0f || screenHeight < 1.0f)
        return;
    struct In {
        float clip[4], uv[2], angle[2], side, alpha;
    };
    static_assert(sizeof(In) == 0x28);
    const auto in = [&](size_t i) { return reinterpret_cast<const In*>(vertex + i * 0x44); };
    // Vertices at one place share a direction, or the line opens where the mesh is split at a hard edge.
    size_t slots = 16;
    while (slots < count * 2)
        slots *= 2;
    thread_local std::vector<uint32_t> table, group, made;
    thread_local std::vector<float> side;
    table.assign(slots, UINT32_MAX);
    group.resize(count);
    made.assign(count, UINT32_MAX);
    side.assign(count * 2, 0.0f);
    for (size_t i = 0; i < count; i++) {
        uint32_t key[3];
        std::memcpy(key, vertex + i * 0x44, 8);
        std::memcpy(key + 2, vertex + i * 0x44 + 12, 4);
        size_t at = ((key[0] * 0x9E3779B1u ^ key[1]) * 0x85EBCA77u ^ key[2]) * 0xC2B2AE3Du;
        at = (at ^ at >> 15) & (slots - 1);
        while (table[at] != UINT32_MAX &&
               (in(table[at])->clip[0] != in(i)->clip[0] || in(table[at])->clip[1] != in(i)->clip[1] ||
                in(table[at])->clip[3] != in(i)->clip[3]))
            at = (at + 1) & (slots - 1);
        if (table[at] == UINT32_MAX)
            table[at] = uint32_t(i);
        group[i] = table[at];
        float x, y;
        UnpackSide(in(i)->side, x, y);
        side[group[i] * 2] += x;
        side[group[i] * 2 + 1] += y;
    }
    const float wide = style.width * std::max(1.0f, screenHeight / 1080.0f);
    // How far back the line sits: more for a wide one, or it shows through sloped faces.
    const float back = 2.0f * wide * 2.0f / screenHeight / std::max(d.focal, 0.1f);
    // Direction and width once per place.
    for (size_t i = 0; i < count; i++) {
        if (group[i] != i)
            continue;
        float *x = &side[i * 2], *y = x + 1;
        const float length = std::max(std::sqrt(*x * *x + *y * *y), 1e-3f);
        const float w = in(i)->clip[3], pixels = wide * std::clamp(kFull / std::max(w, 1.0f), style.thin, 1.0f);
        *x *= pixels * 2.0f / screenWidth * w / length;
        *y *= pixels * 2.0f / screenHeight * w / length;
    }
    outVertex.resize(count * 0x44);
    outIndex.resize(indices);
    uint32_t vertices = 0;
    size_t used = 0;
    for (size_t t = 0; t + 2 < indices; t += 3) {
        const uint32_t* tri = index + t;
        if (tri[0] >= count || tri[1] >= count || tri[2] >= count)
            continue;
        const In *a = in(tri[0]), *b = in(tri[1]), *c = in(tri[2]);
        if (a->angle[1] + b->angle[1] + c->angle[1] > 3.0f * kFacing)
            continue;
        // Cut vertices sit on the near plane and carry no direction. A fading model gets no line.
        if (std::min({a->clip[3], b->clip[3], c->clip[3]}) < kNear || std::min({a->alpha, b->alpha, c->alpha}) < 127.0f)
            continue;
        for (int j = 0; j < 3; j++) {
            const uint32_t i = tri[j];
            if (made[i] == UINT32_MAX) {
                made[i] = vertices++;
                uint8_t* v = outVertex.data() + size_t(made[i]) * 0x44;
                std::memcpy(v, vertex + size_t(i) * 0x44, 0x44);
                const float* move = &side[size_t(group[i]) * 2];
                const In* from = in(i);
                const float clip[3] = {from->clip[0] + move[0], from->clip[1] + move[1],
                                       from->clip[2] * (1.0f - std::max(kPush / from->clip[3], back * std::clamp(kFull / from->clip[3], style.thin, 1.0f)))};
                std::memcpy(v, clip, 12);
                const float line = -1.0f;
                std::memcpy(v + 0x34, &d.line, 4);
                std::memcpy(v + 0x40, &line, 4);
            }
            outIndex[used++] = uint32_t(count) + made[i];
        }
    }
    outVertex.resize(size_t(vertices) * 0x44);
    outIndex.resize(used);
}

#ifndef CG_INK_STANDALONE

namespace {

// Where client 0.1.825a_1 keeps the text; anywhere else costs a scan of the read-only data.
constexpr uint32_t kTextRva = 0x3B4C4CB;
// sameCall compares two draw records + 0xA0; their matrices are at + 0x168.
struct Places {
    uint32_t light, lightCall, lightMany, lightManyCall, converted, build, same, sameCall, bake, step, blend;
};
// at: where 0.1.825a_1 has it, looked at first. Elsewhere the pattern must match once, and the calls between the places are checked.
// No id: nothing but the pattern tells the place, so it is not searched for. skip: from the pattern's start to the place.
struct Site {
    uint32_t Places::*place;
    const char* id;
    uint32_t at, skip;
    const char* pattern;
};
constexpr Site kSites[] = {
    {&Places::converted, nullptr, 0xB6CB68, 0, "48 83 FF FD 48 8B 9D F0 00 00 00"},
    {&Places::build, nullptr, 0xFF75E0, 0,
     "41 57 41 56 41 55 41 54 56 57 55 53 48 81 EC 28 01 00 00 44 0F 29 BC 24 10 01 00 00 44 0F 29 B4 24 00 01 00 00 "
     "44 0F 29 AC 24 F0 00 00 00 44 0F 29 A4 24 E0 00 00 00 66 44 0F 7F 9C 24 D0 00 00 00"},
    {&Places::bake, nullptr, 0xB1410, 0,
     "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC C8 00 00 00 48 8D AC 24 80 00 00 00 48 C7 45 40 FE FF FF FF 4C 89 CF 48 89 CE"},
    {&Places::step, nullptr, 0x45DC70, 0,
     "55 41 57 41 56 56 57 53 48 81 EC ?? ?? 00 00 48 8D AC 24 80 00 00 00 44 0F 29 ?? ?? ?? 00 00 44 0F 29 ?? ?? ?? 00 00 "
     "44 0F 29 ?? ?? ?? 00 00 44 0F 29 ?? ?? ?? 00 00 44 0F 29 ?? ?? ?? 00 00 44 0F 29 ?? ?? ?? 00 00 44 0F 29 ?? ?? ?? 00 00 "
     "44 0F 29 ?? ?? ?? 00 00 0F 29 BD ?? ?? 00 00 0F 29 B5 ?? ?? 00 00 48 C7 85 ?? ?? 00 00 FE FF FF FF 4C 89 CF"},
    {&Places::blend, nullptr, 0x62D850, 0,
     "56 48 81 EC ?? ?? 00 00 44 0F 29 BC 24 ?? ?? 00 00 44 0F 29 B4 24 ?? ?? 00 00 44 0F 29 AC 24 ?? ?? 00 00 44 0F 29 A4 24 ?? ?? 00 00 "
     "44 0F 29 9C 24 ?? ?? 00 00 44 0F 29 94 24 ?? ?? 00 00 44 0F 29 8C 24 ?? ?? 00 00 44 0F 29 84 24 ?? ?? 00 00 "
     "0F 29 BC 24 ?? ?? 00 00 0F 29 B4 24 ?? ?? 00 00 0F 57 C0 0F 2E C2 0F 83"},
    {&Places::light, "cg.toon.light", 0xB6CF50, 0,
     "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC E8 00 00 00 48 8D AC 24 80 00 00 00 44 0F 29 6D 50"},
    {&Places::lightCall, "cg.toon.light.call", 0xB44898, 0, "E8 ?? ?? ?? ?? 90 0F 10 85 60 03 00 00 0F 29 85 80 02 00 00"},
    {&Places::lightMany, "cg.toon.lightmany", 0xB2FFC0, 0, "49 89 D0 48 8B 42 30 31 D2"},
    {&Places::lightManyCall, "cg.toon.lightmany.call", 0xB447B1, 0, "E8 ?? ?? ?? ?? 90 0F 10 85 50 01 00 00 0F 29 85 80 02 00 00"},
    {&Places::same, "cg.toon.same", 0xB20D20, 0, "56 57 48 83 EC 28 0F B6 41 54"},
    {&Places::sameCall, "cg.toon.same.call", 0xB12F89, 14,
     "48 8D ?? A0 00 00 00 48 8D ?? A0 00 00 00 E8 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? 0F B6"},
};
// The start of the function that picks a model's lights.
constexpr uint8_t kBuildCode[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x28, 0x01};
constexpr size_t kBuildMoved = 6;
constexpr uint8_t kBakeCode[] = {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xC8, 0};
constexpr size_t kBakeMoved = 5;
constexpr uint8_t kStepCode[] = {0x55, 0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC};
constexpr size_t kStepMoved = 8;
// add rsp,170h; pop rsi; ret. The only way out of blend. Its start stays untouched, as plugins compare it with the client's own code.
constexpr uint8_t kBlendLast[] = {0x48, 0x81, 0xC4, 0x70, 0x01, 0x00, 0x00, 0x5E, 0xC3};
constexpr uint32_t kBlendEnd = 0x289;
// cmp rdi,-3; mov rbx,[rbp+0F0h]
constexpr uint8_t kConvertedCode[] = {0x48, 0x83, 0xFF, 0xFD, 0x48, 0x8B, 0x9D, 0xF0, 0x00, 0x00, 0x00};
// The region repeat, frame copy and water draws read region or the vertex uv themselves.
constexpr uint32_t kSkip = 1u << 21 | 1u << 22 | 1u << 23;

struct Vec {
    size_t capacity;
    uint8_t* data;
    size_t size;
};
// The lighting stage's context. lights points into the converter's argument slots: matrix at -3, params at +4.
struct Context {
    const Lights** lights;
    const Vec* normals;
    const void* rest[2];
    const uint8_t* mesh;
    size_t begin, end;
};
struct Output {
    size_t* size;
    size_t start;
    float* data;
};

std::atomic<bool> g_ready{false}, g_on{false}, g_glow{false};
// Written by the plugin, read by the client's threads: a reader takes the newest finished copy.
Style g_styles[8];
std::atomic<uint32_t> g_style{0};
void (*g_light)(const Context*, Output*);
void* (*g_lightMany)(Vec*, const Context*);

// The converter lights a mesh and returns it on the same thread, so this tells Converted which mesh it has.
thread_local bool t_head = false, t_shines = false;
thread_local const void* t_mesh = nullptr;

struct LightSet {
    int64_t tag;
    const inklog::SceneLight* lights;
    size_t count;
    uint8_t unknown[0x18];
    float ambient[4];
};
static_assert(offsetof(LightSet, ambient) == 0x30);
void* (*g_build)(Lights*, const LightSet*, const float*, uint64_t);
void* (*g_step)(void*, void*, void*, const float*, const float*, uint64_t, void*);

bool (*g_same)(const uint8_t*, const uint8_t*);

bool Same(const uint8_t* record, const uint8_t* before)
{
    const auto* clip = reinterpret_cast<const float*>(record + 0x168 - 0xA0);
    if (!g_same(record, before) || scenery::Stale(clip))
        return false;
    light::Still(clip);
    return true;
}

// The client moves about 30 times a second and hands over the camera of each step here.
void* Step(void* history, void* tick, void* controller, const float* view, const float* focus, uint64_t blends, void* state)
{
    if (scenery::On()) {
        place::Camera(view);
        area::Player(focus);
    }
    return g_step(history, tick, controller, view, focus, blends, state);
}

// Each picture is drawn with a camera between the last two steps, unless the camera has just jumped.
const float* Blended(const float* view)
{
    if (scenery::On())
        place::Camera(view);
    return view;
}

void* Build(Lights* out, const LightSet* set, const float* matrix, uint64_t flag)
{
    const bool cel = g_on.load(std::memory_order_relaxed), map = scenery::On();
    if (!(cel || map || shadow::On()) || set->tag == -1 || !set->count)
        return g_build(out, set, matrix, flag);
    LARGE_INTEGER now, hz;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&hz);
    const double seconds = double(now.QuadPart) / double(hz.QuadPart);
    LightSet more;
    const LightSet* given = set;
    inklog::SceneLight lights[32];
    if (map && set->count <= 24)
        if (const int glows = area::Glows(seconds, scenery::Flames(), lights + set->count, 8)) {
            std::memcpy(static_cast<void*>(lights), set->lights, set->count * sizeof *lights);
            more = *set;
            more.lights = lights;
            more.count += glows;
            given = &more;
        }
    void* r = g_build(out, given, matrix, flag);
    if (map || shadow::On())
        area::Seen(set->lights, set->count, set->ambient, seconds);
    if (cel)
        steady::Apply(*out, set->lights, set->count, matrix, seconds);
    if (map)
        place::Model(out, matrix);
    if (inklog::On())
        inklog::Built(out, set->lights, set->count, matrix);
    return r;
}

void LogHead(const Lights& l, const Draw& d, const Vec& v)
{
    inklog::Head h{};
    h.vertices = v.size;
    std::memcpy(&h.distance, v.data + 12, 4);
    for (int i = 0; i < 3; i++) {
        h.slots[i] = Bright(l.colour[i]);
        h.ambient[i] = l.ambient[i];
    }
    h.brightest = KeyLight(l);
    h.sun = steady::KindOf(l) == steady::kMain;
    h.lit = d.lit & 0xFFFFFF;
    h.mesh = t_mesh;
    inklog::Shaded(h, &l);
}

bool Wanted(const Lights* lights, uint32_t params)
{
    return lights && !(params & kSkip) && g_on.load(std::memory_order_relaxed);
}

// A mesh on one bone has 1 at +0xB8 and the bone at +0xBC.
bool Head(const Context& c)
{
    uint32_t bone[2];
    std::memcpy(bone, c.mesh + 0xB8, 8);
    return bone[0] == 1 && IsHead(c.normals->size, bone[1]);
}

// Things the client lights like a body, by their points: the two rings of the Chaos Gate and the symbol of a field.
bool Shines(size_t points)
{
    return points == 944 || points == 822 || points == 644;
}

void Shade(const Context& c, float* colour, size_t count)
{
    const auto* slot = reinterpret_cast<const uint64_t*>(c.lights);
    t_head = false;
    t_shines = Shines(c.normals->size);
    if (!Wanted(*c.lights, uint32_t(slot[4])) || c.begin + count > c.normals->size)
        return;
    t_head = Head(c);
    t_mesh = c.mesh;
    const Style& style = g_styles[g_style.load(std::memory_order_acquire)];
    Angles(**c.lights, reinterpret_cast<const float*>(slot[-3]), reinterpret_cast<const float*>(c.normals->data) + c.begin * 3,
           colour, count, t_head ? HeadStyle(style).side : style.side);
    // Too far away to see. The matrix' last part of w is the distance.
    if (!c.begin && count == c.normals->size && slot[-3] && reinterpret_cast<const float*>(slot[-3])[15] < 5000.0f)
        shapes::Smooth(c.mesh, reinterpret_cast<const float*>(c.normals->data), colour, count);
}

// The converter keeps the points on screen, 4 floats each, in a Vec 0x2C0 below its lights argument.
void Scenery(const Context& c, float* colour, size_t count)
{
    const auto* slot = reinterpret_cast<const uint64_t*>(c.lights);
    const auto* screen = reinterpret_cast<const Vec*>(reinterpret_cast<const uint8_t*>(c.lights) - 0x2C0);
    const bool whole = screen->size == c.normals->size && screen->data;
    scenery::Part(c.mesh, reinterpret_cast<const float*>(c.normals->data) + c.begin * 3,
                  whole ? reinterpret_cast<const float*>(screen->data) + c.begin * 4 : nullptr, reinterpret_cast<const float*>(slot[-3]),
                  colour, count, uint32_t(slot[4]));
    if (slot[4] & 1u << 18 && slot[6] && shadow::On())
        shadow::Fog(reinterpret_cast<const float*>(slot[6]));
}

void Body(const Context& c, size_t count)
{
    const auto* slot = reinterpret_cast<const uint64_t*>(c.lights);
    const auto* screen = reinterpret_cast<const Vec*>(reinterpret_cast<const uint8_t*>(c.lights) - 0x2C0);
    if (!c.begin && count == c.normals->size && screen->size == count && screen->data && slot[-3])
        light::Body(c.mesh, reinterpret_cast<const float*>(slot[-3]), reinterpret_cast<const float*>(screen->data), count);
}

void Lit(const Context& c, float* colour, size_t count)
{
    if (*c.lights) {
        Shade(c, colour, count);
        Body(c, count);
    }
    else if (c.begin + count <= c.normals->size)
        Scenery(c, colour, count);
}

void Light(const Context* c, Output* out)
{
    const Context context = *c;
    const Output o = *out;
    g_light(c, out);
    Lit(context, o.data + o.start * 4, *o.size - o.start);
}

void* LightMany(Vec* out, const Context* c)
{
    const Context context = *c;
    void* r = g_lightMany(out, c);
    Lit(context, reinterpret_cast<float*>(out->data), out->size);
    return r;
}

// One line a minute: what was shaded and what it cost. A thread hands its numbers in after every 32nd part.
void Report(const Vec& v, size_t added, bool head, uint64_t ticks)
{
    struct Sums {
        uint64_t models = 0, lined = 0, heads = 0, spent = 0, most = 0;
        uint32_t nearest = UINT32_MAX, farthest = 0;
    };
    const auto add = [](Sums& to, const Sums& s) {
        to.models += s.models;
        to.lined += s.lined;
        to.heads += s.heads;
        to.spent += s.spent;
        to.most = std::max(to.most, s.most);
        to.nearest = std::min(to.nearest, s.nearest);
        to.farthest = std::max(to.farthest, s.farthest);
    };
    thread_local Sums mine;
    float w;
    std::memcpy(&w, v.data + 12, 4);
    const uint32_t at = uint32_t(std::clamp(w, 0.0f, 1e6f));
    add(mine, {1, added != 0, head, ticks, ticks, at, at});
    if (mine.models < 32)
        return;
    static std::mutex lock;
    static uint64_t next = 0;
    static Sums all;
    const std::unique_lock held(lock, std::try_to_lock);
    if (!held)
        return;
    add(all, std::exchange(mine, {}));
    const uint64_t now = GetTickCount64();
    if (now < next)
        return;
    if (std::exchange(next, now + 60000)) {
        LARGE_INTEGER hz;
        QueryPerformanceFrequency(&hz);
        const double us = 1e6 / double(hz.QuadPart);
        Log("toon: %llu parts shaded in the last minute, %llu with a line, %llu heads, distance %u to %u, avg %.1f us, max %.1f us", all.models,
            all.lined, all.heads, all.nearest, all.farthest, double(all.spent) * us / double(all.models), double(all.most) * us);
        all = {};
    }
}

// The client's lists come from the process heap, and it frees them there.
bool Append(Vec& list, const void* data, size_t count, size_t size)
{
    if (list.size + count > list.capacity) {
        if (!list.capacity)
            return false;
        void* p = HeapReAlloc(GetProcessHeap(), 0, list.data, (list.size + count) * size);
        if (!p)
            return false;
        list.data = static_cast<uint8_t*>(p);
        list.capacity = list.size + count;
    }
    std::memcpy(list.data + list.size * size, data, count * size);
    list.size += count;
    return true;
}

struct Result {
    Vec vertices, indices;
};

void Converted(Result* r, const Lights* lights, uint32_t params, const float* matrix)
{
    if (const order::Cloud cloud = scenery::TakeCloud(); cloud != order::Cloud::kNone)
        order::Made(cloud, r->indices.size);
    if (!r->vertices.size)
        return;
    if (lights && scenery::On())
        place::Check(lights, matrix);
    if (!Wanted(lights, params)) {
        if (lights && !(params & kSkip) && !t_shines && g_glow.load(std::memory_order_relaxed))
            for (size_t i = 0; i < r->vertices.size; i++)
                r->vertices.data[i * 0x44 + 0x2B] |= kBody >> 24;
        return;
    }
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    Style style = g_styles[g_style.load(std::memory_order_acquire)];
    const bool head = std::exchange(t_head, false);
    if (head)
        style = HeadStyle(style);
    const Draw draw = Describe(*lights, matrix, style);
    if (head && inklog::On())
        LogHead(*lights, draw, r->vertices);
    Mark(draw, r->vertices.data, r->vertices.size, !t_shines);
    size_t added = 0;
    if (style.line) {
        thread_local std::vector<uint8_t> vertex;
        thread_local std::vector<uint32_t> index;
        Shell(draw, style, r->vertices.data, r->vertices.size, reinterpret_cast<const uint32_t*>(r->indices.data), r->indices.size,
              float(stats.swapWidth.load(std::memory_order_relaxed)), float(stats.swapHeight.load(std::memory_order_relaxed)),
              vertex, index);
        // Vertices first: indices without them would point past the end.
        if (!index.empty() && Append(r->vertices, vertex.data(), vertex.size() / 0x44, 0x44) &&
            Append(r->indices, index.data(), index.size(), 4))
            added = vertex.size() / 0x44;
    }
    QueryPerformanceCounter(&end);
    Report(r->vertices, added, head, uint64_t(end.QuadPart - start.QuadPart));
}

bool Jump(const char* key, uint64_t target, uint64_t& at)
{
    uint8_t code[14] = {0xFF, 0x25, 0, 0, 0, 0};
    std::memcpy(code + 6, &target, 8);
    at = codewrite::CaveAt(key, sizeof code, 0);
    return at && codewrite::CaveWrite(key, at, sizeof code, code, sizeof code) == codewrite::kDone;
}

// The client lights each piece of a field once while the field loads. Nothing else calls this.
using Bake = void* (*)(void*, void*, void*, uint64_t, void*, uint64_t);
Bake g_bake;
void* Baked(void* a, void* b, void* c, uint64_t d, void* e, uint64_t f)
{
    scenery::FieldLoaded();
    return g_bake(a, b, c, d, e, f);
}

int32_t Rel(uint64_t to, uint64_t next) { return int32_t(int64_t(to - next)); }

// The mist of a field lies flat over the screen like the HUD. 0x18 kind of texture, 0x28 its name, 0x30 the name's length.
bool Mist(const uint8_t* draw)
{
    constexpr std::string_view kTexture = "field_eff";
    uint64_t kind, length;
    const char* name;
    std::memcpy(&kind, draw + 0x18, 8);
    std::memcpy(&name, draw + 0x28, 8);
    std::memcpy(&length, draw + 0x30, 8);
    return kind == 1ull << 63 && length == kTexture.size() && std::memcmp(name, kTexture.data(), kTexture.size()) == 0;
}

// A flat piece as the client is about to write it. 0x08 points of 0x18 bytes (x, y, colour at 0x14), 0x10 their number, 0x60 depth
// write, 0x61 depth test (1 always), 0x67 blend (A - B) * C + D, 0x6D alpha test (fail 0xFF none).
uint32_t Flat(uint8_t* draw, uint32_t params)
{
    const bool blend = draw[0x67] != 0xFF && draw[0x69] == 0 && draw[0x6A] == 1, over = blend && !draw[0x60];
    const bool scene = draw[0x61] != 1;
    // Points that fail this test write no depth, so the see-through ones can go.
    const bool tested = blend && scene && draw[0x6D] == 1;
    if (over || tested)
        params |= kClear;
    // Nothing of a glow passes. Colour only keeps the marks below it.
    if (tested && draw[0x6E] == 0)
        draw[0x6D] = 3;
    if (scene)
        params |= draw[0x60] ? kInScene | kSprite : kInScene;
    const uint8_t* points;
    size_t count;
    std::memcpy(&points, draw + 0x08, 8);
    std::memcpy(&count, draw + 0x10, 8);
    const bool textured = params & 8;
    if (over && textured && !scene && draw[0x6D] == 0xFF && Mist(draw)) {
        draw[0x6D] = 3;
        draw[0x6E] = 0;
        return params;
    }
    if (!over || (textured && !scene) || draw[0x6D] != 0xFF || (count != 2 && count != 4))
        return params;
    const uint8_t* last = points + (count - 1) * 0x18;
    float a[2], b[2];
    std::memcpy(a, points, 8);
    std::memcpy(b, last, 8);
    if (std::abs(b[0] - a[0]) < 500.0f || std::abs(b[1] - a[1]) < 440.0f)
        return params;
    // A fade or a blur over everything keeps the marks below it: "never pass, on fail write colour only". A bright fade
    // hides the scene, so it counts as HUD until half of it is gone.
    if (scene || last[0x17] <= 64 || std::max({last[0x14], last[0x15], last[0x16]}) < 64) {
        draw[0x6D] = 3;
        draw[0x6E] = 0;
    }
    return params;
}

// Without it HUD pieces that show nothing still take the outlines and the glow away.
void HookFlat(uint64_t image)
{
    // lea r8,[rbp+4F0h]; lea r9,[rbp+0CB0h]; call the writer. rdx holds the piece, [rsp+20h] the params.
    constexpr uint32_t kSite = 0xB13F28;
    constexpr uint8_t kStock[7] = {0x4C, 0x8D, 0x85, 0xF0, 0x04, 0, 0};
    const uint64_t site = memory::ResolveNear("cg.toon.flat", "4C 8D 85 F0 04 00 00 4C 8D 8D B0 0C 00 00 E8 ?? ?? ?? ?? 90", kSite);
    if (!site || std::memcmp(reinterpret_cast<const void*>(site - 7), "\x48\x8D\x8D\xE0\x0A\0\0", 7) != 0) {
        Log("toon: the flat pieces are not where it knows them, see-through HUD parts take outlines and glow away");
        return;
    }
    // mov rcx,rdx; mov edx,[rsp+20h]; mov rax,Flat; call rax; mov [rsp+20h],eax; lea rcx,[rbp+0AE0h]; mov rdx,[rbp+0CA8h];
    // the moved lea; jmp back
    uint8_t code[64] = {0x48, 0x89, 0xD1, 0x8B, 0x54, 0x24, 0x20, 0x48, 0xB8};
    size_t n = 9;
    const auto put = [&](const void* bytes, size_t size) {
        std::memcpy(code + n, bytes, size);
        n += size;
    };
    const uint64_t target = uint64_t(&Flat);
    put(&target, 8);
    constexpr uint8_t kRest[] = {0xFF, 0xD0, 0x89, 0x44, 0x24, 0x20, 0x48, 0x8D, 0x8D, 0xE0, 0x0A, 0, 0, 0x48, 0x8B, 0x95, 0xA8, 0x0C, 0, 0};
    put(kRest, sizeof kRest);
    put(kStock, sizeof kStock);
    const uint64_t at = codewrite::CaveAt("toon.flat", sizeof code, 0);
    code[n++] = 0xE9;
    const int32_t back = Rel(site + sizeof kStock, at + n + 4);
    put(&back, 4);
    uint8_t jump[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
    const int32_t to = Rel(at, site + 5);
    std::memcpy(jump + 1, &to, 4);
    if (!at || codewrite::CaveWrite("toon.flat", at, sizeof code, code, uint32_t(n)) != codewrite::kDone ||
        codewrite::Swap(site, sizeof jump, kStock, jump, 0) != codewrite::kDone)
        Log("toon: the flat pieces could not be reached, see-through HUD parts take outlines and glow away");
}

bool Hook(uint64_t image, std::string& why)
{
    const auto calls = [&](uint32_t site, uint32_t target) {
        int32_t rel;
        std::memcpy(&rel, reinterpret_cast<const void*>(image + site + 1), 4);
        return *reinterpret_cast<const uint8_t*>(image + site) == 0xE8 && rel == int32_t(target) - int32_t(site + 5);
    };
    const auto starts = [&](uint32_t site, const auto& code) { return std::memcmp(reinterpret_cast<const void*>(image + site), code, sizeof code) == 0; };
    Places p{};
    const bool found = std::all_of(std::begin(kSites), std::end(kSites), [&](const Site& s) {
        const uint64_t at = memory::ResolveNear(s.id, s.pattern, s.at - s.skip);
        p.*s.place = at ? uint32_t(at - image) + s.skip : 0;
        return at != 0;
    });
    if (!found || !calls(p.lightCall, p.light) || !calls(p.lightManyCall, p.lightMany) || !calls(p.sameCall, p.same) ||
        !starts(p.build, kBuildCode) || !starts(p.step, kStepCode) || !starts(p.blend + kBlendEnd, kBlendLast) ||
        !starts(p.bake, kBakeCode) || !starts(p.converted, kConvertedCode)) {
        why = "the model code is not one it knows";
        return false;
    }
    uint64_t one = 0, many = 0, build = 0, step = 0, same = 0, bake = 0;
    if (!Jump("toon.light", uint64_t(&Light), one) || !Jump("toon.lightmany", uint64_t(&LightMany), many) ||
        !Jump("toon.build", uint64_t(&Build), build) || !Jump("toon.step", uint64_t(&Step), step) ||
        !Jump("toon.same", uint64_t(&Same), same) || !Jump("toon.bake", uint64_t(&Baked), bake)) {
        why = "no code cave";
        return false;
    }
    // rax holds the converter's result, rsi the lights, [rsp+80h] the params, [rsp+48h] the matrix; the call area below rsp+20h is free here.
    uint8_t cave[64] = {0x48, 0x89, 0xC1, 0x48, 0x89, 0xF2, 0x44, 0x8B, 0x84, 0x24, 0x80, 0, 0, 0, 0x4C, 0x8B, 0x4C, 0x24, 0x48,
                        0x48, 0xB8};
    size_t n = 21;
    const uint64_t target = uint64_t(&Converted);
    std::memcpy(cave + n, &target, 8);
    n += 8;
    cave[n++] = 0xFF;
    cave[n++] = 0xD0;
    std::memcpy(cave + n, kConvertedCode, sizeof kConvertedCode);
    n += sizeof kConvertedCode;
    const uint64_t at = codewrite::CaveAt("toon.converted", sizeof cave, 0);
    if (!at) {
        why = "no code cave";
        return false;
    }
    cave[n++] = 0xE9;
    const int32_t back = Rel(image + p.converted + sizeof kConvertedCode, at + n + 4);
    std::memcpy(cave + n, &back, 4);
    n += 4;
    if (codewrite::CaveWrite("toon.converted", at, sizeof cave, cave, uint32_t(n)) != codewrite::kDone) {
        why = "the code cave could not be written";
        return false;
    }
    // The moved start of a function, then a jump behind it.
    const auto start = [&](const char* key, uint32_t function, size_t size) -> uint64_t {
        const uint64_t moved = codewrite::CaveAt(key, 16, 0);
        if (!moved)
            return 0;
        uint8_t code[kStepMoved + 5];
        static_assert(kBakeMoved <= kStepMoved && kBuildMoved <= kStepMoved && sizeof code <= 16);
        std::memcpy(code, reinterpret_cast<const void*>(image + function), size);
        code[size] = 0xE9;
        const int32_t rest = Rel(image + function + size, moved + size + 5);
        std::memcpy(code + size + 1, &rest, 4);
        return codewrite::CaveWrite(key, moved, 16, code, uint32_t(size + 5)) == codewrite::kDone ? moved : 0;
    };
    const uint64_t building = start("toon.build.start", p.build, kBuildMoved), stepping = start("toon.step.start", p.step, kStepMoved),
                   baking = start("toon.bake.start", p.bake, kBakeMoved);
    // mov rcx,rax; the end of blend without its ret; mov rax,Blended; jmp rax
    uint8_t last[23] = {0x48, 0x89, 0xC1, 0, 0, 0, 0, 0, 0, 0, 0, 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
    std::memcpy(last + 3, kBlendLast, sizeof kBlendLast - 1);
    const uint64_t blended = uint64_t(&Blended), end = codewrite::CaveAt("toon.blend.end", 32, 0);
    std::memcpy(last + 13, &blended, 8);
    const bool ending = end && codewrite::CaveWrite("toon.blend.end", end, 32, last, sizeof last) == codewrite::kDone;
    if (!building || !stepping || !ending || !baking) {
        why = "the code cave could not be written";
        return false;
    }
    g_build = reinterpret_cast<decltype(g_build)>(building);
    g_step = reinterpret_cast<decltype(g_step)>(stepping);
    g_same = reinterpret_cast<decltype(g_same)>(image + p.same);
    g_bake = reinterpret_cast<Bake>(baking);
    g_light = reinterpret_cast<decltype(g_light)>(image + p.light);
    g_lightMany = reinterpret_cast<decltype(g_lightMany)>(image + p.lightMany);
    struct Edit {
        uint64_t at;
        uint32_t size;
        uint8_t from[8], to[8];
    } edits[8] = {{image + p.lightCall + 1, 4}, {image + p.lightManyCall + 1, 4}, {image + p.converted, 5}, {image + p.build, 5},
                 {image + p.step, 5}, {image + p.sameCall + 1, 4}, {image + p.bake, 5}, {image + p.blend + kBlendEnd, 7}};
    const int32_t rel[2] = {Rel(one, image + p.lightCall + 5), Rel(many, image + p.lightManyCall + 5)};
    const int32_t jump = Rel(at, image + p.converted + 5), pick = Rel(build, image + p.build + 5),
                  camera = Rel(step, image + p.step + 5), between = Rel(end, image + p.blend + kBlendEnd + 5),
                  keep = Rel(same, image + p.sameCall + 5), field = Rel(bake, image + p.bake + 5);
    for (Edit& e : edits)
        std::memcpy(e.from, reinterpret_cast<const void*>(e.at), e.size);
    std::memcpy(edits[0].to, &rel[0], 4);
    std::memcpy(edits[1].to, &rel[1], 4);
    edits[2].to[0] = 0xE9;
    std::memcpy(edits[2].to + 1, &jump, 4);
    edits[3].to[0] = 0xE9;
    std::memcpy(edits[3].to + 1, &pick, 4);
    edits[4].to[0] = 0xE9;
    std::memcpy(edits[4].to + 1, &camera, 4);
    std::memcpy(edits[5].to, &keep, 4);
    edits[6].to[0] = 0xE9;
    std::memcpy(edits[6].to + 1, &field, 4);
    edits[7].to[0] = 0xE9;
    std::memcpy(edits[7].to + 1, &between, 4);
    edits[7].to[5] = edits[7].to[6] = 0x90;
    for (int i = 0; i < 8; i++) {
        if (codewrite::Swap(edits[i].at, edits[i].size, edits[i].from, edits[i].to, 0) == codewrite::kDone)
            continue;
        while (i-- > 0)
            codewrite::Swap(edits[i].at, edits[i].size, edits[i].to, edits[i].from, 1);
        why = "the model code could not be written";
        return false;
    }
    return true;
}

enum State { kNotAsked, kReady, kUltrawide, kNoMatch };
std::atomic<int> g_state{kNotAsked};

} // namespace

void Glowing(bool on)
{
    if (g_glow.exchange(on) != on)
        scenery::Redo();
}

void Install(bool vulkan)
{
    static std::atomic<bool> done{false};
    if (done.exchange(true))
        return;
    const std::wstring ini = HomeDir() + L"\\overlay.ini";
    if (GetPrivateProfileIntW(L"celshading", L"enabled", 0, ini.c_str()) != 1)
        return;
    // Ultrawide's world patch matches the hash of the untouched shader.
    if (!vulkan && ultrawide::Enabled()) {
        Log("toon: off, Fragment Ultrawide is on");
        g_state = kUltrawide;
        return;
    }
    char *data = nullptr, *image = nullptr, *text = nullptr;
    size_t size = 0, length = 0;
    if (!ink::ReadOnlyData(data, size, image)) {
        Log("toon: off, the client has no .rdata");
        g_state = kNoMatch;
        return;
    }
    const size_t hint = size_t(image + kTextRva - data);
    if (image + kTextRva >= data && hint < size && size - hint > kMaxText)
        text = Find(data + hint, kMaxText, length);
    if (!text)
        text = ink::Once(Find, data, size, length);
    if (!text) {
        Log("toon: off, the scene shader was not found");
        g_state = kNoMatch;
        return;
    }
    const auto write = [&](const std::string& s) {
        DWORD old = 0;
        if (!VirtualProtect(text, length, PAGE_READWRITE, &old))
            return false;
        std::memcpy(text, s.data(), length);
        VirtualProtect(text, length, old, &old);
        return true;
    };
    const std::string stock(text, length);
    std::string copy = stock, why;
    if (!Rewrite(copy.data(), length, why, vulkan && ultrawide::Enabled())) {
        Log("toon: off, %s", why.c_str());
        g_state = kNoMatch;
        return;
    }
    if (!why.empty())
        Log("toon: %s", why.c_str());
    if (!write(copy)) {
        Log("toon: off, the shader text could not be written (%lu)", GetLastError());
        g_state = kNoMatch;
        return;
    }
    // After the text: on DX12 the client is already running and a search takes long. Unhooked, the new text draws the game's own picture.
    if (!Hook(uint64_t(image), why)) {
        write(stock);
        Log("toon: off, %s", why.c_str());
        g_state = kNoMatch;
        return;
    }
    Log("toon: cel shading added to the scene shader at +0x%llX", (unsigned long long)(text - image));
    // skip_hidden=0 is for graphics cards on which the promise in earlyz.h shows faults.
    if (GetPrivateProfileIntW(L"celshading", L"skip_hidden", 1, ini.c_str()) != 0)
        earlyz::Arm(copy);
    g_ready = true;
    g_state = kReady;
    HookFlat(uint64_t(image));
    scenery::SetReady();
    shadow::Install(uint64_t(image));
    spell::Install(uint64_t(image));
    order::Install();
}

#endif

} // namespace cg::toon

#ifndef CG_INK_STANDALONE
// Why the last game start did or did not add the shaders; see State.
extern "C" int CgToonState() { return cg::toon::g_state; }

// Returns 0 when cel shading is not in this session or the plugin was built for another Style.
extern "C" int CgToonStyle(const cg::toon::Style* style, uint32_t size)
{
    using namespace cg::toon;
    if (!g_ready || !style || (size != sizeof(Style) && size != offsetof(Style, material)))
        return 0;
    // Inkwell up to 0.9.2 sends the style without the last two.
    Style given{};
    std::memcpy(&given, style, size);
    style = &given;
    if (std::memcmp(&g_styles[g_style.load()], style, sizeof(Style)) != 0)
        cg::scenery::Redo();
    const uint32_t next = (g_style.load() + 1) % 8;
    g_styles[next] = *style;
    g_style.store(next, std::memory_order_release);
    g_on = style->cel != 0;
    cg::inklog::Line("settings: cel %u, outline %u, shadow %.2f, second %.2f, soft %.2f, colour %.2f, size %.2f, highlight %.2f, rim %.2f, "
                     "side light %.2f, face %.2f, material %.2f, place %.2f", style->cel, style->line, style->shadow, style->deep, style->soft, style->rich, style->edge,
                     style->highlight, style->rim, style->side, style->face, style->material, style->place);
    return 1;
}
#endif
