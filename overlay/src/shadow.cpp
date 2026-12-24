#include "shadow.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#ifndef CG_INK_STANDALONE
#include <windows.h>

#include <mutex>

#include "area.h"
#include "codewrite.h"
#include "inklog.h"
#include "log.h"
#endif

namespace cg::shadow {

// Shadow volumes come in points of the client's mask, so a finer mask spreads them. The client counts whole faces; ours
// count a little less than 1 where fog hides the ground, in 64ths, which a half float adds up exactly.
const std::string_view kCount = R"(
@group(0) @binding(1) var scene_depth: texture_2d<f32>;
struct Face {
    @builtin(position) screen: vec4<f32>,
    @location(0) z: f32,
    @location(1) @interpolate(flat) increment: f32,
}
@vertex fn face(@location(0) point: vec4<f32>) -> Face {
    let finer = select(1., 4., inputs.weights.z > 0.);
    var result: Face;
    result.screen = vec4<f32>(point.xy * finer / inputs.dimensions.xy * vec2<f32>(2., -2.)
        + vec2<f32>(-1., 1.), 0., 1.);
    result.z = point.z / 4294967296.;
    result.increment = point.w;
    return result;
}
fn hidden(depth: f32) -> f32 {
    let fog = u32(inputs.weights.y * 64.251 + 0.5);
    if (inputs.weights.z <= 0. || fog == 0u) { return 0.; }
    let end = 800. * pow(1.24, f32(fog & 15u));
    let start = end * f32(fog >> 4u) / 16.;
    // Many areas never get fully foggy.
    let most = 1. - array<f32, 4>(0., 0.12, 0.27, 0.7)[(u32(inputs.weights.z) >> 22u) & 3u];
    return clamp((0.5 / (depth + 4.766e-7) - start) / (end - start), 0., most);
}
@fragment fn count(face: Face) -> @location(0) f32 {
    let uv = face.screen.xy / inputs.dimensions.xy;
    let p = mix(inputs.capture.xy, inputs.capture.zw, uv);
    if any(p < vec2<f32>(0.)) || any(p >= inputs.dimensions.zw) { discard; }
    let depth = textureLoad(scene_depth, vec2<i32>(p), 0).r;
    let fade = floor(hidden(depth) * 8. + 0.5);
    if face.z <= depth || fade > 7. { discard; }
    return face.increment * (1. - fade / 64.);
}
)";

const std::string_view kSelect = R"(
@group(0) @binding(1) var winding: texture_2d<f32>;
@fragment fn select_bucket(quad: Quad) -> @location(0) f32 {
    let r = textureLoad(winding, vec2<i32>(quad.screen.xy), 0).r;
    if r <= 0. { discard; }
    let faces = ceil(r - 0.008);
    let fade = clamp((faces - r) * 64. / max(faces, 1.), 0., 7.);
    return inputs.weights.x * (1. - fade / 8.);
}
)";

const std::string_view kDarken = R"(
@group(0) @binding(1) var opacity: texture_2d<f32>;
@group(0) @binding(2) var smoothing: sampler;
fn mask(uv: vec2<f32>) -> f32 { return textureSampleLevel(opacity, smoothing, uv, 0.).r; }
fn strongest(uv: vec2<f32>) -> f32 {
    let g = textureGather(0, opacity, smoothing, uv);
    return max(max(g.x, g.y), max(g.z, g.w));
}
@fragment fn darken(quad: Quad) -> @location(0) vec4<f32> {
    let texels = vec2<f32>(textureDimensions(opacity));
    let step = fwidth(quad.uv) * texels;
    let s = u32(max(inputs.weights.z, 0.));
    if (s == 0u) { return vec4<f32>(0.,0.,0., clamp(mask(quad.uv) * inputs.weights.y, 0.,1.)); }
    let soft = f32((s >> 6u) & 15u) / 15.;
    let reach = 0.75 + soft * 6.;
    let d = reach / texels;
    let e = d * vec2<f32>(1., -1.);
    let corners = mask(quad.uv + d) + mask(quad.uv - d) + mask(quad.uv + e) + mask(quad.uv - e);
    // Most of the picture has no shadow.
    if (corners <= 0.) { return vec4<f32>(0.); }
    let q = d * 0.7;
    let sum = corners + mask(quad.uv + vec2<f32>(q.x, 0.)) + mask(quad.uv - vec2<f32>(q.x, 0.))
        + mask(quad.uv + vec2<f32>(0., q.y)) + mask(quad.uv - vec2<f32>(0., q.y));
    let top = max(max(strongest(quad.uv + d), strongest(quad.uv - d)), max(strongest(quad.uv + e), strongest(quad.uv - e)));
    let m = sum * 0.125 / max(top, 0.001);
    let edge = 0.35 * max(step.x, step.y) / reach;
    let w = clamp(soft * 0.4 + edge, 0.01, 0.4);
    let a = smoothstep(0.42 - w, 0.42 + w, m) * top * f32(s & 63u) / 63.;
    return vec4<f32>(vec3<f32>(vec3<u32>(s >> 10u, s >> 14u, s >> 18u) & vec3<u32>(15u)) / 30., a);
}
)";

float Pack(const Style& style, const float* ambient, uint32_t floor)
{
    if (!style.on)
        return 0.0f;
    const auto bits = [](float v, float most) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * most + 0.5f); };
    uint32_t n = bits(style.dark, 63.0f) | bits(style.soft, 15.0f) << 6 | (floor & 3) << 22;
    constexpr float kBlue[3] = {0.10f, 0.14f, 0.36f};
    const float grey = ambient ? std::max(0.30f * ambient[0] + 0.59f * ambient[1] + 0.11f * ambient[2], 1e-3f) : 1.0f;
    for (int c = 0; c < 3; c++) {
        const float hue = ambient ? std::pow(std::clamp(ambient[c] / grey, 0.6f, 1.6f), 0.7f) : 1.0f;
        n |= bits(kBlue[c] * hue * std::clamp(style.tint, 0.0f, 1.0f) * 2.0f, 15.0f) << (10 + 4 * c);
    }
    return float(std::max(n, 1u));
}

uint8_t FogCode(float slope, float base)
{
    if (!(slope < 0.0f))
        return 0;
    const float end = -base / slope, start = std::max((255.0f - base) / slope, 0.0f);
    if (!(end > 800.0f) || end > 40000.0f)
        return end > 0.0f && end <= 800.0f ? 1 : 0;
    const int far_ = std::clamp(int(std::lround(std::log(end / 800.0f) / std::log(1.24f))), 1, 15);
    return uint8_t(far_ | std::clamp(int(start / end * 16.0f + 0.5f), 0, 15) << 4);
}

uint32_t FogFloor(float least)
{
    const float clear = least / 255.0f;
    return clear < 0.06f ? 0 : clear < 0.195f ? 1 : clear < 0.485f ? 2 : 3;
}

#ifndef CG_INK_STANDALONE
namespace {

// Each shader part: its length and how the text begins.
struct Part {
    uint32_t length;
    std::string_view begins, ours;
};
const Part kParts[] = {
    {0x3C1, "\n// Unfiltered float bindings", kCount},
    {0xE0, "\n@group(0) @binding(1) var winding", kSelect},
    {0x11F, "\n@group(0) @binding(1) var opacity", kDarken},
};
// Where the pointer and length of each shader part are, and the code. weights is mov qword [rbp+118h], 0, the last two shader
// weights; its immediate becomes the first of them.
struct Places {
    uint32_t text[std::size(kParts)], call, pass, weights;
};
constexpr Places kPlaces[] = {
    // 0.1.825a
    {{0x3770F70, 0x37713D0, 0x3771538}, 0xB01E40, 0xB29FA0, 0xB2A7DA},
};
constexpr uint8_t kWeightsCode[] = {0x48, 0xC7, 0x85, 0x18, 0x01, 0x00, 0x00, 0, 0, 0, 0};

struct Group {
    uint8_t polygons[0x30];
    uint8_t opacity;
    uint8_t rest[7];
};
static_assert(sizeof(Group) == 0x38);
struct Shadows {
    uint64_t tapCapacity;
    float (*taps)[2];
    uint64_t tapCount, groupCapacity;
    Group* groups;
    uint64_t groupCount;
    float capture[4];
    uint16_t width, height;
    uint8_t alpha;
};
static_assert(offsetof(Shadows, capture) == 0x30 && offsetof(Shadows, alpha) == 0x44);

using Pass = void* (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, Shadows*);
Pass g_pass;
uint64_t g_number;
std::atomic<bool> g_ready{false}, g_on{false};
std::mutex g_lock;
std::atomic<uint8_t> g_fog{0}, g_floor{0};
Style g_style{};
float g_live = 0.0f;

// Puts the number for the settings and the area's light into the client's code. Caller holds g_lock.
bool Apply()
{
    area::Light light;
    const float next = Pack(g_style, area::Main(light) ? light.ambient : nullptr, g_floor.load(std::memory_order_relaxed)), none = 0.0f;
    if (next == g_live)
        return true;
    const auto bytes = [](const float& v) { return reinterpret_cast<const uint8_t*>(&v); };
    if (g_live != 0.0f) {
        if (codewrite::Swap(g_number, 4, bytes(g_live), bytes(none), 1) != codewrite::kDone)
            return false;
        g_live = 0.0f;
    }
    if (next != 0.0f && codewrite::Swap(g_number, 4, bytes(none), bytes(next), 0) == codewrite::kDone)
        g_live = next;
    g_on = g_live != 0.0f;
    return g_live == next;
}

// One line a minute: what the client asked for.
void Report(const Shadows& s)
{
    static uint64_t next = 0;
    const uint64_t now = GetTickCount64();
    if (now < next)
        return;
    next = now + 60000;
    Log("shadow: %llu groups, first opacity %u, %llu taps, first %08x %08x, alpha %u, size %ux%u, capture %.0f %.0f %.0f %.0f",
        (unsigned long long)s.groupCount, s.groups[0].opacity, (unsigned long long)s.tapCount,
        reinterpret_cast<const uint32_t*>(s.taps)[0], reinterpret_cast<const uint32_t*>(s.taps)[1], s.alpha, s.width, s.height,
        s.capture[0], s.capture[1], s.capture[2], s.capture[3]);
}

void* Draw(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h, uint64_t i, uint64_t j,
           Shadows* s)
{
    constexpr uint64_t kMost = 32;
    if (!s || !s->tapCount || !s->groupCount)
        return g_pass(a, b, c, d, e, f, g, h, i, j, s);
    Report(*s);
    if (inklog::On())
        inklog::Shadow(s->groupCount, s->groups[0].opacity, g_fog | g_floor << 8, s->width, s->height);
    // The number in the code and the size of the mask belong together until the pass is done.
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_on.load(std::memory_order_relaxed))
        Apply();
    if (g_live == 0.0f)
        return g_pass(a, b, c, d, e, f, g, h, i, j, s);
    // One centred tap. 128 is a full shadow; the client fades some with less.
    uint8_t opacity[kMost];
    const uint64_t groups = std::min(s->groupCount, kMost);
    for (uint64_t n = 0; n < groups; n++) {
        opacity[n] = s->groups[n].opacity;
        s->groups[n].opacity = uint8_t(std::min(opacity[n] * 255u / 128u, 255u));
    }
    const uint8_t alpha = s->alpha;
    s->alpha = g_fog;
    s->width *= 4;
    s->height *= 4;
    const uint64_t taps = s->tapCount;
    float tap[2];
    std::memcpy(tap, s->taps[0], sizeof tap);
    std::memset(s->taps[0], 0, sizeof tap);
    s->tapCount = 1;
    void* r = g_pass(a, b, c, d, e, f, g, h, i, j, s);
    s->tapCount = taps;
    s->alpha = alpha;
    s->width /= 4;
    s->height /= 4;
    std::memcpy(s->taps[0], tap, sizeof tap);
    for (uint64_t n = 0; n < groups; n++)
        s->groups[n].opacity = opacity[n];
    return r;
}

} // namespace

bool On() { return g_on.load(std::memory_order_relaxed); }

void Fog(const float* line)
{
    const uint8_t code = line ? FogCode(line[0], line[1]) : 0;
    if (g_fog.load(std::memory_order_relaxed) != code)
        g_fog.store(code, std::memory_order_relaxed);
    const uint8_t floor = code ? uint8_t(FogFloor(line[2])) : 0;
    if (g_floor.load(std::memory_order_relaxed) != floor)
        g_floor.store(floor, std::memory_order_relaxed);
}

void Install(uint64_t image)
{
    struct Text {
        const char* data;
        uint64_t size;
    };
    constexpr size_t kCountOfParts = std::size(kParts);
    // The code first: the pointers of another client could lead anywhere.
    int32_t rel = 0;
    const Places* found = std::find_if(std::begin(kPlaces), std::end(kPlaces), [&](const Places& p) {
        std::memcpy(&rel, reinterpret_cast<const void*>(image + p.call + 1), 4);
        return *reinterpret_cast<const uint8_t*>(image + p.call) == 0xE8 && rel == int32_t(p.pass) - int32_t(p.call + 5) &&
               std::memcmp(reinterpret_cast<const void*>(image + p.weights), kWeightsCode, sizeof kWeightsCode) == 0;
    });
    Text* text[kCountOfParts];
    bool known = found != std::end(kPlaces);
    for (size_t n = 0; known && n < kCountOfParts; n++) {
        text[n] = reinterpret_cast<Text*>(image + found->text[n]);
        known = text[n]->size == kParts[n].length && std::string_view(text[n]->data, kParts[n].length).starts_with(kParts[n].begins);
    }
    if (!known) {
        Log("shadow: off, the shadow code is not one it knows");
        return;
    }
    const Places& p = *found;
    uint8_t code[14] = {0xFF, 0x25, 0, 0, 0, 0};
    const uint64_t target = uint64_t(&Draw);
    std::memcpy(code + 6, &target, 8);
    const uint64_t at = codewrite::CaveAt("shadow.pass", sizeof code, 0);
    if (!at || codewrite::CaveWrite("shadow.pass", at, sizeof code, code, sizeof code) != codewrite::kDone) {
        Log("shadow: off, no code cave");
        return;
    }
    g_pass = reinterpret_cast<Pass>(image + p.pass);
    g_number = image + p.weights + 7;
    const auto write = [](Text* at, const Text& value) {
        DWORD old = 0;
        if (!VirtualProtect(at, sizeof *at, PAGE_READWRITE, &old))
            return false;
        *at = value;
        VirtualProtect(at, sizeof *at, old, &old);
        return true;
    };
    Text before[kCountOfParts];
    size_t written = 0;
    for (; written < kCountOfParts; written++) {
        before[written] = *text[written];
        if (!write(text[written], {kParts[written].ours.data(), kParts[written].ours.size()}))
            break;
    }
    const int32_t to = int32_t(int64_t(at - (image + p.call + 5)));
    const bool done = written == kCountOfParts && codewrite::Swap(image + p.call + 1, 4, reinterpret_cast<const uint8_t*>(&rel), reinterpret_cast<const uint8_t*>(&to), 0) == codewrite::kDone;
    // The parts are only good together.
    for (size_t n = 0; !done && n < written; n++)
        write(text[n], before[n]);
    g_ready = done;
    Log(done ? "shadow: drawn shadows ready" : "shadow: off, the shadow code could not be written");
}

#endif
} // namespace cg::shadow

#ifndef CG_INK_STANDALONE
// Returns 0 when drawn shadows are not in this session or the plugin was built for another Style.
extern "C" int CgToonShadow(const cg::shadow::Style* style, uint32_t size)
{
    using namespace cg;
    using namespace cg::shadow;
    if (!g_ready || !style || size != sizeof(Style))
        return 0;
    inklog::Line("settings: ground shadows %u, dark %.2f, soft %.2f, colour %.2f", style->on, style->dark, style->soft, style->tint);
    std::lock_guard<std::mutex> lk(g_lock);
    g_style = *style;
    return Apply();
}
#endif
