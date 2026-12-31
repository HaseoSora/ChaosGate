#include "shadow.h"

#include <emmintrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <utility>

#ifndef CG_INK_STANDALONE
#include <windows.h>

#include <mutex>

#include "area.h"
#include "codewrite.h"
#include "ink.h"
#include "inklog.h"
#include "light.h"
#include "log.h"
#include "memory.h"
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
    return clamp((8.00006 / (depth + 7.626e-6) - start) / (end - start), 0., most);
}
@fragment fn count(face: Face) -> @location(0) f32 {
    let uv = face.screen.xy / inputs.dimensions.xy;
    var area = inputs.capture;
    if (area.w > inputs.dimensions.w) { area = vec4<f32>(area.x, 0., area.z, inputs.dimensions.w); }
    let p = mix(area.xy, area.zw, uv);
    if any(p < vec2<f32>(0.)) || any(p >= inputs.dimensions.zw) { discard; }
    let depth = textureLoad(scene_depth, vec2<i32>(p), 0).r;
    let fade = floor(hidden(depth) * 8. + 0.5);
    if face.z <= depth || fade > 7. { discard; }
    return face.increment * (1. - fade / 64.);
}
)";

// The client's rectangle over the picture, cut down to the part shadows can reach (see Carry).
const std::string_view kQuad = R"(
struct Quad {
    @builtin(position) screen: vec4<f32>,
    @location(0) uv: vec2<f32>,
}
fn corner(index: u32) -> vec2<f32> {
    let at = array<vec2<f32>, 6>(vec2<f32>(0.,0.), vec2<f32>(1.,0.),
        vec2<f32>(0.,1.), vec2<f32>(0.,1.), vec2<f32>(1.,0.), vec2<f32>(1.,1.))[index];
    let unit = inputs.dimensions.w / 7340032.;
    let far = u32(max((inputs.capture.w - inputs.dimensions.w) / unit + 0.5, 0.));
    if (inputs.weights.z <= 0. || far == 0u) { return at; }
    let near = u32(inputs.capture.y / unit + 0.5);
    let low = vec2<f32>(vec2<u32>(near & 127u, near >> 7u));
    let high = vec2<f32>(vec2<u32>(far & 127u, far >> 7u) + vec2<u32>(1u));
    return select(low, high, at > vec2<f32>(0.)) / 128.;
}
@vertex fn whole(@builtin(vertex_index) index: u32) -> Quad {
    var result: Quad;
    result.uv = corner(index);
    result.screen = vec4<f32>(result.uv * vec2<f32>(2.,-2.) + vec2<f32>(-1.,1.), 0.,1.);
    return result;
}
@vertex fn placed(@builtin(vertex_index) index: u32) -> Quad {
    var result: Quad;
    result.uv = corner(index);
    var area = inputs.destination;
    if (inputs.weights.z > 0. && area.w > inputs.dimensions.w) { area = vec4<f32>(area.x, 0., area.z, inputs.dimensions.w); }
    let p = mix(area.xy, area.zw, result.uv);
    result.screen = vec4<f32>(p / inputs.dimensions.zw * vec2<f32>(2.,-2.)
        + vec2<f32>(-1.,1.), 0.,1.);
    return result;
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

void Carry(const float* low, const float* high, const float* size, float* capture)
{
    // The soft edge reaches 7 points of the finer mask further, and reading between points one more.
    constexpr float kRoom = 9.0f / 1024.0f;
    const auto step = [](float v) { return uint32_t(std::clamp(v, 0.0f, 127.0f)); };
    uint32_t near_ = 0, far_ = 0;
    for (int c = 0; c < 2; c++) {
        near_ |= step(std::floor((low[c] / size[c] - kRoom) * 128.0f)) << 7 * c;
        far_ |= step(std::ceil((high[c] / size[c] + kRoom) * 128.0f) - 1.0f) << 7 * c;
    }
    // 0 stands for the whole picture.
    far_ = std::max(far_, 1u);
    if (low[0] > high[0])
        near_ = 0;
    capture[1] = float(near_) / 16384.0f;
    capture[3] = kHeight + float(far_) / 16384.0f;
}

uint64_t Keep(Polygon* polygons, uint64_t count, const float* size, float* low, float* high)
{
    const auto two = [](const float* a, const float* b) {
        return _mm_loadh_pi(_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(a))), reinterpret_cast<const __m64*>(b));
    };
    const __m128 zero = _mm_setzero_ps(), edge = two(size, size);
    __m128 least = two(low, low), most = two(high, high);
    for (uint64_t i = 0; i < count;) {
        // Each face has its own memory, mostly over two cache lines.
        if (i + 16 < count) {
            const char* next = reinterpret_cast<const char*>(polygons[i + 16].points);
            _mm_prefetch(next, _MM_HINT_T0);
            _mm_prefetch(next + 40, _MM_HINT_T0);
        }
        const Polygon& p = polygons[i];
        bool in = p.count >= 3;
        if (in) {
            const __m128 one = two(p.points[0], p.points[1]), other = two(p.points[2], p.points[p.count > 3 ? 3 : 2]);
            __m128 a = _mm_min_ps(one, other), b = _mm_max_ps(one, other);
            for (uint64_t k = 4; k < p.count; k++) {
                const __m128 at = two(p.points[k], p.points[k]);
                a = _mm_min_ps(a, at);
                b = _mm_max_ps(b, at);
            }
            a = _mm_min_ps(a, _mm_movehl_ps(a, a));
            b = _mm_max_ps(b, _mm_movehl_ps(b, b));
            in = !(_mm_movemask_ps(_mm_or_ps(_mm_cmple_ps(b, zero), _mm_cmpge_ps(a, edge))) & 3);
            if (in) {
                // Of a point that is no number, min and max keep the second value.
                least = _mm_min_ps(a, least);
                most = _mm_max_ps(b, most);
            }
        }
        if (in)
            i++;
        else
            std::swap(polygons[i], polygons[--count]);
    }
    _mm_storel_pi(reinterpret_cast<__m64*>(low), least);
    _mm_storel_pi(reinterpret_cast<__m64*>(high), most);
    return count;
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

// Each shader part: its length and how the text begins. The last two are the same text.
struct Part {
    uint32_t length;
    std::string_view begins, ours;
};
constexpr std::string_view kQuadBegins = "\nstruct Quad {\n    @builtin(position) screen: vec4<f32>,\n    @location(0) uv: vec2<f32>,\n}\nfn corner(";
const Part kParts[] = {
    {0x3C1, "\n// Unfiltered float bindings", kCount},
    {0xE0, "\n@group(0) @binding(1) var winding", kSelect},
    {0x11F, "\n@group(0) @binding(1) var opacity", kDarken},
    {0x341, kQuadBegins, kQuad},
    {0x341, kQuadBegins, kQuad},
};
// text: pointer and length of each shader part. weights: mov qword [rbp+118h], 0, whose immediate is replaced.
struct Places {
    uint32_t text[std::size(kParts)], call, pass, weights;
};
// Where client 0.1.825a_1 has them; anywhere else is searched for and must match once.
constexpr Places kKnown = {{0x3B53430, 0x3B53890, 0x3B539F8, 0x3B53880, 0x3B539E8}, 0xB16F00, 0xB3ECF0, 0xB3F52A};
constexpr char kPassSig[] = "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 08 03 00 00 48 8D AC 24 80 00 00 00 44 0F 29 BD 70 02 00 00";
constexpr char kCallSig[] = "E8 ?? ?? ?? ?? 90 48 89 FA 45 31 E4";
constexpr char kWeightsSig[] = "C7 85 10 01 00 00 00 00 00 00 F3 0F 11 95 14 01 00 00";
constexpr uint32_t kWeightsSkip = 0x12;
constexpr uint8_t kWeightsCode[] = {0x48, 0xC7, 0x85, 0x18, 0x01, 0x00, 0x00, 0, 0, 0, 0};

struct Group {
    uint8_t first[0x20];
    Polygon* polygons;
    uint64_t count;
    uint8_t opacity;
    uint8_t rest[7];
};
static_assert(sizeof(Group) == 0x38 && offsetof(Group, polygons) == 0x20 && offsetof(Group, opacity) == 0x30);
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

// g and h are the size of the picture, i the render scale.
void* Shadow(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h, uint64_t i, uint64_t j,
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
    uint64_t polygons[kMost];
    const uint64_t groups = std::min(s->groupCount, kMost);
    const float size[2] = {float(s->width), float(s->height)};
    float low[2] = {1e9f, 1e9f}, high[2] = {-1e9f, -1e9f};
    for (uint64_t n = 0; n < groups; n++) {
        Group& group = s->groups[n];
        opacity[n] = group.opacity;
        polygons[n] = group.count;
        group.opacity = uint8_t(std::min(opacity[n] * 255u / 128u, 255u));
        group.count = std::max<uint64_t>(Keep(group.polygons, group.count, size, low, high), std::min<uint64_t>(group.count, 1));
    }
    float capture[4];
    std::memcpy(capture, s->capture, sizeof capture);
    if (groups == s->groupCount && capture[1] == 0.0f && capture[3] == kHeight && uint32_t(h) == 448u * std::max(uint32_t(i), 1u))
        Carry(low, high, size, s->capture);
    else
        // The shaders would take a longer one for Carry's.
        s->capture[3] = std::min(capture[3], float(uint32_t(h)) / float(std::max(uint32_t(i), 1u)));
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
    std::memcpy(s->capture, capture, sizeof capture);
    for (uint64_t n = 0; n < groups; n++) {
        s->groups[n].opacity = opacity[n];
        s->groups[n].count = polygons[n];
    }
    return r;
}

void* Draw(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h, uint64_t i, uint64_t j,
           Shadows* s)
{
    void* r = Shadow(a, b, c, d, e, f, g, h, i, j, s);
    float stretch;
    std::memcpy(&stretch, &j, sizeof stretch);
    light::Draw({reinterpret_cast<void* const*>(b), reinterpret_cast<void* const*>(c), reinterpret_cast<void*>(d), reinterpret_cast<void* const*>(e),
                 reinterpret_cast<void* const*>(f), uint32_t(g), uint32_t(h), uint32_t(i), stretch});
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
    // Check the code before following any pointer.
    const uint64_t pass = memory::ResolveNear("cg.shadow.pass", kPassSig, kKnown.pass),
                   call = pass ? memory::ResolveNear("cg.shadow.call", kCallSig, kKnown.call) : 0,
                   weights = call ? memory::ResolveNear("cg.shadow.weights", kWeightsSig, kKnown.weights - kWeightsSkip) : 0;
    char *data = nullptr, *base = nullptr;
    size_t size = 0;
    int32_t rel = 0;
    Places p{};
    bool known = weights && ink::ReadOnlyData(data, size, base);
    if (known) {
        p = {{}, uint32_t(call - image), uint32_t(pass - image), uint32_t(weights - image) + kWeightsSkip};
        std::memcpy(&rel, reinterpret_cast<const void*>(image + p.call + 1), 4);
        known = *reinterpret_cast<const uint8_t*>(image + p.call) == 0xE8 && rel == int32_t(p.pass) - int32_t(p.call + 5) &&
                std::memcmp(reinterpret_cast<const void*>(image + p.weights), kWeightsCode, sizeof kWeightsCode) == 0;
    }
    const std::string_view all(data, size);
    const auto holds = [&](const Text* t, const Part& part) {
        return t->size == part.length && t->data >= data && t->data + part.length <= data + size &&
               std::string_view(t->data, part.length).starts_with(part.begins);
    };
    // The text must be in the client once, and as many pointers to it as kParts has parts of it.
    const auto search = [&](size_t which) -> Text* {
        const Part& part = kParts[which];
        const size_t at = all.find(part.begins);
        if (at == std::string_view::npos || all.find(part.begins, at + 1) != std::string_view::npos)
            return nullptr;
        size_t before = 0, uses = 0, found = 0;
        for (size_t n = 0; n < kCountOfParts; n++) {
            uses += kParts[n].begins == part.begins;
            before += n < which && kParts[n].begins == part.begins;
        }
        Text* mine = nullptr;
        for (size_t n = 0; n + sizeof(Text) <= size; n += 8) {
            Text* t = reinterpret_cast<Text*>(data + n);
            if (t->data == data + at && found++ == before)
                mine = t;
        }
        return found == uses && holds(mine, part) ? mine : nullptr;
    };
    Text* text[kCountOfParts];
    for (size_t n = 0; known && n < kCountOfParts; n++) {
        char* at = reinterpret_cast<char*>(image + kKnown.text[n]);
        text[n] = reinterpret_cast<Text*>(at);
        if (at < data || at + sizeof(Text) > data + size || !holds(text[n], kParts[n]))
            text[n] = search(n);
        known = text[n] != nullptr;
    }
    if (!known) {
        Log("shadow: off, the shadow code is not one it knows");
        return;
    }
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
    if (done)
        light::Install(image);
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
