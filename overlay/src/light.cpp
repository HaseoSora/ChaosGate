#include "light.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string_view>
#include <utility>

#include "area.h"
#include "inklog.h"
#include "log.h"
#include "memory.h"
#include "overlay.h"
#include "place.h"
#include "scenery.h"
#include "ultrawide.h"

namespace cg::light {
namespace {

constexpr int kLamps = int(std::size(area::Lamps{}.lamp)), kBodies = 48;

constexpr std::string_view kShared = R"(
struct Lamp { at: vec4<f32>, colour: vec4<f32> }
struct Body { low: vec4<f32>, high: vec4<f32> }
struct Inputs { size: vec4<f32>, lens: vec4<f32>, depth: vec4<f32>, area: vec4<f32>, grain: vec4<f32>, lamps: array<Lamp, 8>, bodies: array<Body, 48> }
@group(0) @binding(0) var<uniform> u: Inputs;
@group(0) @binding(1) var scene: texture_2d<f32>;
@group(0) @binding(2) var scene_depth: texture_2d<f32>;
@vertex fn place(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    let at = array<vec2<f32>, 6>(vec2<f32>(0., 0.), vec2<f32>(1., 0.), vec2<f32>(0., 1.), vec2<f32>(0., 1.), vec2<f32>(1., 0.),
        vec2<f32>(1., 1.))[i];
    return vec4<f32>(mix(u.area.xy, u.area.zw, at) * vec2<f32>(2., -2.) + vec2<f32>(-1., 1.), 0., 1.);
}
fn far(p: vec2<i32>) -> f32 {
    let z = textureLoad(scene_depth, clamp(p, vec2<i32>(0), vec2<i32>(u.size.xy) - 1), 0).r;
    return u.depth.x / max(z - u.depth.y, 1e-9);
}
)";

constexpr std::string_view kCopy = R"(
@fragment fn copy(@builtin(position) p: vec4<f32>) -> @location(0) vec4<f32> {
    return textureLoad(scene, vec2<i32>(p.xy), 0);
}
)";

// The scene's alpha holds what is drawn there in its two lowest bits; 2 is scenery (scene_mark in toon.cpp).
constexpr std::string_view kLight = R"(
fn seen(p: vec2<f32>, w: f32) -> vec3<f32> { return vec3<f32>((p + 0.5 - u.lens.zw) / u.lens.xy * w, w); }
fn hidden(start: vec3<f32>, lamp: vec3<f32>, dither: f32) -> f32 {
    let way = lamp - start;
    let steps = i32(u.depth.w);
    // What stands around the light itself, like the bowl of a torch, throws no shadow.
    let most = 1. - min(90. / max(length(way), 1.), 1.);
    for (var i = 0; i < steps; i++) {
        let at = start + way * most * (f32(i) + dither) / f32(steps);
        if (at.z < 10.) { return 0.; }
        let behind = at.z - far(vec2<i32>(at.xy / at.z * u.lens.xy + u.lens.zw));
        if (behind > 6. + 0.012 * at.z && behind < 60. + 0.03 * at.z) { return 1.; }
    }
    return 0.;
}
// How much of a lamp the bodies leave free, each a capsule.
fn open(here: vec3<f32>, way: vec3<f32>, lamp: u32) -> f32 {
    var free = 1.;
    let aa = dot(way, way);
    for (var i = 0; i < i32(u.depth.z); i++) {
        let body = u.bodies[i];
        if (((u32(body.high.w) >> lamp) & 1u) == 0u) { continue; }
        let axis = body.high.xyz - body.low.xyz;
        let from_ = here - body.low.xyz;
        let ee = max(dot(axis, axis), 0.01);
        let ae = dot(way, axis);
        let af = dot(way, from_);
        let ef = dot(axis, from_);
        let first = clamp((ae * ef - af * ee) / max(aa * ee - ae * ae, 0.01), 0., 1.);
        let t = clamp((ae * first + ef) / ee, 0., 1.);
        let s = clamp((ae * t - af) / aa, 0., 1.);
        let gap = length(from_ + way * s - axis * t);
        let soft = body.low.w * 0.25 + s * sqrt(aa) * 0.03;
        free *= smoothstep(body.low.w - soft, body.low.w + soft, gap);
    }
    return free;
}
@fragment fn light(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> {
    let p = vec2<i32>(at.xy) * i32(u.grain.x) + i32(u.grain.x) / 2;
    let w = far(p);
    let here = seen(vec2<f32>(p), w);
    let l = far(p - vec2<i32>(1, 0));
    let r = far(p + vec2<i32>(1, 0));
    let t = far(p - vec2<i32>(0, 1));
    let b = far(p + vec2<i32>(0, 1));
    let q = vec2<f32>(p);
    let dx = select(seen(q + vec2<f32>(1., 0.), r) - here, here - seen(q - vec2<f32>(1., 0.), l), abs(l - w) < abs(r - w));
    let dy = select(seen(q + vec2<f32>(0., 1.), b) - here, here - seen(q - vec2<f32>(0., 1.), t), abs(t - w) < abs(b - w));
    let c = cross(dx, dy);
    let normal = c / max(length(c), 1e-9) * select(1., -1., dot(c, here) > 0.);
    let away = length(here);
    let ray = here / away;
    let dither = fract(52.9829189 * fract(dot(at.xy, vec2<f32>(0.06711056, 0.00583715))));
    let scenery = (u32(textureLoad(scene, p, 0).a * 255. + 0.5) & 3u) == 2u;
    var sum = vec3<f32>(0.);
    for (var i = 0; i < i32(u.size.z); i++) {
        let lamp = u.lamps[i];
        let way = lamp.at.xyz - here;
        let length_ = length(way);
        // The light in the air up to the first surface.
        let along = dot(ray, lamp.at.xyz);
        let near = sqrt(max(dot(lamp.at.xyz, lamp.at.xyz) - along * along, 0.) + 3600.);
        let thin = max(1. - near / lamp.at.w, 0.);
        sum += lamp.colour.rgb * u.size.w * thin * thin * (atan((away - along) / near) + atan(along / near)) / near;
        if (!scenery || length_ >= lamp.at.w) { continue; }
        let fade = min((lamp.at.w - length_) / max(lamp.at.w - lamp.colour.w, 1.), 1.);
        let facing = clamp((dot(way, normal) / max(length_, 1.) + 0.2) / 1.2, 0., 1.);
        let much = fade * sqrt(fade) * facing;
        if (much < 0.004) { continue; }
        if (u.depth.w > 0. && hidden(here + normal * (2. + 0.004 * w), lamp.at.xyz, dither) > 0.) { continue; }
        sum += lamp.colour.rgb * much * select(1., open(here, way, u32(i)), u.depth.w > 0.);
    }
    return vec4<f32>(sum, min(w, 60000.));
}
)";

// Takes the grain of the steps out of the light. Its alpha is the distance, so nothing runs over an edge.
constexpr std::string_view kSmooth = R"(
@fragment fn soften(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> {
    let p = vec2<i32>(at.xy);
    let last = vec2<i32>(textureDimensions(scene)) - 1;
    let w = textureLoad(scene, p, 0).a;
    var sum = vec4<f32>(0. * u.size.x);
    for (var y = -1; y < 3; y++) {
        for (var x = -1; x < 3; x++) {
            let c = textureLoad(scene, clamp(p + vec2<i32>(x, y), vec2<i32>(0), last), 0);
            sum += vec4<f32>(c.rgb, 1.) * (exp(-abs(c.a - w) / (0.02 * w + 0.5)) + 1e-5);
        }
    }
    return vec4<f32>(sum.rgb / sum.w, w);
}
)";

constexpr std::string_view kJoin = R"(
@group(0) @binding(3) var small_light: texture_2d<f32>;
@fragment fn join(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> {
    let p = vec2<i32>(at.xy);
    let w = far(p);
    let last = vec2<i32>(textureDimensions(small_light)) - 1;
    let middle = at.xy / u.grain.x - 0.5;
    let corner = vec2<i32>(floor(middle));
    let part = middle - floor(middle);
    var sum = vec4<f32>(0.);
    for (var i = 0; i < 4; i++) {
        let d = vec2<i32>(i & 1, i >> 1u);
        let c = textureLoad(small_light, clamp(corner + d, vec2<i32>(0), last), 0);
        let near = mix(1. - part, part, vec2<f32>(d));
        sum += vec4<f32>(c.rgb, 1.) * (near.x * near.y * exp(-abs(c.a - w) / (0.02 * w + 0.5)) + 1e-6);
    }
    let lit = sum.rgb / sum.w;
    let c = textureLoad(scene, p, 0).rgb;
    let top = max(c.r, max(c.g, c.b));
    // The void around rooms is painted black and stays so.
    let more = c + (c * 2. + 0.05 * min(top * 16., 1.)) * lit;
    // Dimmed as a whole, or a flame turns yellow where it is brightest.
    return vec4<f32>(more / max(max(more.r, max(more.g, more.b)), 1.), 1.);
}
)";

// The client's own helpers around its shadow pass; objects are counted and the count is their first word.
struct Text {
    const char* data;
    uint64_t size;
};
struct String {
    uint64_t capacity;
    char* data;
    uint64_t size;
};
struct Names {
    Text vertex, fragment;
};
struct Target {
    uint32_t format[3], source, destination, operation, alphaSource, alphaDestination, alphaOperation, mask;
};
struct TextureInfo {
    Text label;
    uint32_t width, height, layers, mips, samples, dimension, format[3], usage;
    uint64_t formats, formatCount;
};
static_assert(sizeof(TextureInfo) == 0x48 && offsetof(TextureInfo, usage) == 0x34);
struct ViewInfo {
    uint32_t words[18];
};
struct View {
    void* object;
    void* texture;
    uint64_t rest[9];
};
struct BufferInfo {
    Text label;
    uint64_t size;
    uint32_t usage, mapped;
};
struct Buffer {
    void* object;
    void* mapping;
    uint64_t rest[2];
};
struct Entry {
    uint64_t kind;
    const void* what;
    uint64_t offset, size;
    uint32_t binding, pad;
};
static_assert(sizeof(Entry) == 0x28);
struct GroupInfo {
    void* const* layout;
    const Entry* entries;
    uint64_t count;
    Text label;
};
constexpr uint64_t kBufferEntry = 0, kViewEntry = 4;
constexpr uint32_t kRgba8 = 0x15, kRgba16Float = 0x28, kNoBlend = 0xFFFFFFFF, kSampledTarget = 0x14, kUniform = 0x48;

struct Client {
    void (*join)(String*, const Text*, uint64_t, const void*, uint64_t);
    void* (*pipeline)(void*, const String*, const Names*, const Target*, uint64_t);
    void* (*layout)(void*, uint64_t);
    void* (*texture)(void*, const TextureInfo*);
    void* (*view)(void*, const ViewInfo*);
    void (*record)(void*, const void*, uint64_t, void*, void*, void* const*);
    void (*buffer)(Buffer*, void* const*, const BufferInfo*);
    void (*write)(void*, const Buffer*, uint64_t, const void*, uint64_t);
    void* (*group)(void*, const GroupInfo*);
    void (*dropGroup)(void**);
    void (*dropTexture)(void**);
    void (*dropView)(void**);
    void (*dropPipeline)(void**);
    void (*dropLayout)(void**);
    void (*dropBuffer)(void**);
    void (*dropMapping)(void**);
};
struct Place {
    const char *name, *sig;
    uint32_t rva, call;
};
// One call of each helper, in the order of Client. The call's target is the helper.
constexpr Place kPlaces[] = {
    {"join", "41 B9 01 00 00 00 4C 89 F1 E8 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ??", 0xB29994, 9},
    {"pipeline", "48 89 D9 4C 89 F2 E8 ?? ?? ?? ?? 48 89 C7 48 89 45 E8", 0xB299F9, 6},
    {"layout", "48 89 45 B8 31 D2 E8 ?? ?? ?? ?? 90 48 89 45 68", 0xB29B70, 6},
    {"texture", "48 8D 55 50 48 89 F1 E8 ?? ?? ?? ?? 48 89 C7 48 8B 45 60", 0xB2A252, 7},
    {"view", "48 8D 4F 10 48 8D 95 F0 00 00 00 E8 ?? ?? ?? ?? 90 F0 48 FF 07", 0xB2A304, 11},
    {"record", "48 8B 4D 30 4C 89 EA E8 ?? ?? ?? ?? 90 48 8B 85 E0 00 00 00", 0xB2AD68, 7},
    {"buffer", "4C 8D 45 D8 4C 89 F2 E8 ?? ?? ?? ?? 4C 3B 3F 75 09 48 89 F9", 0xB29717, 7},
    {"write", "48 89 D3 45 31 C0 E8 ?? ?? ?? ?? 48 FF 47 18 48 8B 03", 0xB29815, 6},
    {"group", "48 8D 55 A8 48 89 F9 E8 ?? ?? ?? ?? 90 48 89 75 30", 0xB2C0DC, 7},
    {"dropGroup", "75 0D 48 8D 8D E0 00 00 00 E8 ?? ?? ?? ?? 90 48 8B 85 B0 00 00 00", 0xB2AD80, 9},
    {"dropTexture", "89 FE 4C 89 DF E8 ?? ?? ?? ?? 49 89 FB 89 F7 4C 89 F6", 0xB2A580, 5},
    {"dropView", "48 8D 88 A8 00 00 00 E8 ?? ?? ?? ?? 90 48 8B 4D F0 48 8B 81 B0 00 00 00", 0x337CB6, 7},
    {"dropPipeline", "48 8D 4D D0 E8 ?? ?? ?? ?? 48 8D 4D 48", 0xB29DE8, 4},
    {"dropLayout", "48 8D 4D 48 E8 ?? ?? ?? ?? C6 45 75 01", 0xB29D44, 4},
    {"dropBuffer", "4C 89 65 F8 49 8B 04 24 F0 48 FF 08 75 0A 48 8B 4D F8 E8 ?? ?? ?? ?? 90", 0xB297BB, 18},
    {"dropMapping", "48 8D 48 08 E8 ?? ?? ?? ?? 90 0F 10 45 B8 0F 10 4D C8", 0xB297E5, 4},
};
static_assert(sizeof(Client) == std::size(kPlaces) * sizeof(void*));

struct Lamp {
    float at[3], range, colour[3], nearest;
};
struct Inputs {
    float width, height, lamps, air;
    float lens[4];   // focal length and middle in points of the picture
    float depth[4];  // distance = [0] / (depth - [1]); [2] bodies; [3] steps to the light, 0 for no shadows
    float area[4];   // the part of the picture the lights reach
    float grain[4];  // points of the picture for one of the light
    Lamp lamp[kLamps];
    struct {
        float low[3], radius, high[3], lamps;  // lamps: a bit for each one it shades
    } body[kBodies];
};
static_assert(sizeof(Inputs) == 80 + 32 * kLamps + 32 * kBodies && kLamps == 8 && kBodies == 48);

enum Step { kCopyStep, kLightStep, kSmoothStep, kJoinStep, kSteps };

// Render thread only, except where noted.
struct Tools {
    void* pipeline[kSteps];
    void* layout[kSteps];
    Buffer inputs;
};
struct Pictures {
    void *colour, *depth;  // the client's views these groups were made for
    uint32_t width, height;
    View copy, light, smooth;
    void* group[kSteps];
};
Client g_client;
Tools g_tools;
Pictures g_pictures;
bool g_made = false;
std::atomic<bool> g_ready{false}, g_drawing{false}, g_burning{false};
std::atomic<uint64_t> g_event{0};  // the present of the last shadow pass

std::mutex g_lock;
Style g_style{};
struct Eye {
    float camera[12], scale, offset;
    bool known;
};
Eye g_eye{};
std::atomic<uint64_t> g_eyeFrame{0};

// The bodies of the last frames as the camera saw them.
struct Capsule {
    uint64_t key, mesh, frame;
    float low[3], high[3], radius;
};
std::mutex g_bodyLock;
Capsule g_bodies[512];
size_t g_next = 0;
struct Stood {
    std::atomic<uint64_t> key{0}, frame{0};
};
Stood g_stood[256];
std::atomic<uint64_t> g_converted{0};  // the frame the newest of both are from

uint64_t KeyOf(const float* clip)
{
    uint64_t v[8], h = 0;
    std::memcpy(v, clip, sizeof v);
    for (uint64_t x : v)
        h = (h ^ x ^ h >> 29) * 0x9E3779B97F4A7C15;
    return h | 1;
}

uint64_t Presents() { return stats.presents.load(std::memory_order_relaxed); }

void* Inner(void* object) { return static_cast<uint8_t*>(object) + 0x10; }

void Hold(void* object) { InterlockedIncrement64(static_cast<LONG64*>(object)); }

void Release(void*& object, void (*drop)(void**))
{
    if (object && InterlockedDecrement64(static_cast<LONG64*>(object)) == 0)
        drop(&object);
    object = nullptr;
}

void* Pipeline(void* device, std::string_view body, std::string_view fragment, uint32_t format)
{
    const Text pieces[] = {{kShared.data(), kShared.size()}, {body.data(), body.size()}};
    String text{};
    g_client.join(&text, pieces, std::size(pieces), reinterpret_cast<const void*>(1), 0);
    const Names names{{"place", 5}, {fragment.data(), fragment.size()}};
    Target target{};
    target.format[0] = format;
    target.alphaOperation = kNoBlend;
    // The client keeps marks in the scene's alpha.
    target.mask = fragment == "join" ? 7 : 15;
    return g_client.pipeline(device, &text, &names, &target, 0);
}

void Make(void* const* device)
{
    LARGE_INTEGER start, end, hz;
    QueryPerformanceCounter(&start);
    g_tools.pipeline[kCopyStep] = Pipeline(*device, kCopy, "copy", kRgba8);
    g_tools.pipeline[kLightStep] = Pipeline(*device, kLight, "light", kRgba16Float);
    g_tools.pipeline[kSmoothStep] = Pipeline(*device, kSmooth, "soften", kRgba16Float);
    g_tools.pipeline[kJoinStep] = Pipeline(*device, kJoin, "join", kRgba8);
    for (int i = 0; i < kSteps; i++)
        g_tools.layout[i] = g_client.layout(Inner(g_tools.pipeline[i]), 0);
    const BufferInfo info{{"Inkwell light", 13}, sizeof(Inputs), kUniform, 0};
    g_client.buffer(&g_tools.inputs, device, &info);
    g_made = true;
    QueryPerformanceCounter(&end);
    QueryPerformanceFrequency(&hz);
    Log("light: ready in %.1f ms", double(end.QuadPart - start.QuadPart) * 1000.0 / double(hz.QuadPart));
}

View Picture(void* device, uint32_t width, uint32_t height, uint32_t format)
{
    TextureInfo info{};
    info.label = {"Inkwell light", 13};
    info.width = width;
    info.height = height;
    info.layers = info.mips = info.samples = info.dimension = 1;
    info.format[0] = format;
    info.usage = kSampledTarget;
    info.formats = 4;
    View v{};
    v.texture = g_client.texture(Inner(device), &info);
    ViewInfo view{};
    view.words[11] = view.words[12] = 0xFFFFFFFF;
    v.object = g_client.view(Inner(v.texture), &view);
    return v;
}

void* Group(void* device, Step step, const void* const* views, uint64_t count)
{
    Entry entries[4]{};
    entries[0] = {kBufferEntry, &g_tools.inputs, 0, 0, 0, 0};
    for (uint64_t i = 0; i < count; i++)
        entries[i + 1] = {kViewEntry, views[i], 0, 0, uint32_t(i + 1), 0};
    const GroupInfo info{&g_tools.layout[step], entries, count + 1, {"Inkwell light", 13}};
    return g_client.group(Inner(device), &info);
}

// The light is as fine as the game was made for, at any resolution.
uint32_t Grain(const Frame& f) { return std::max(f.scale, 1u); }

void Drop()
{
    Pictures& p = g_pictures;
    for (void*& group : p.group)
        Release(group, g_client.dropGroup);
    for (View* v : {&p.copy, &p.light, &p.smooth}) {
        Release(v->object, g_client.dropView);
        Release(v->texture, g_client.dropTexture);
    }
    Release(p.colour, g_client.dropView);
    Release(p.depth, g_client.dropView);
    p = {};
}

void Fit(const Frame& f)
{
    Pictures& p = g_pictures;
    if (p.colour == *f.colour && p.depth == *f.depth && p.width == f.width && p.height == f.height)
        return;
    Drop();
    const uint32_t grain = Grain(f);
    p.copy = Picture(*f.device, f.width, f.height, kRgba8);
    for (View* v : {&p.light, &p.smooth})
        *v = Picture(*f.device, (f.width + grain - 1) / grain, (f.height + grain - 1) / grain, kRgba16Float);
    // Held, or a new view could come at the address of an old one unnoticed.
    Hold(*f.colour);
    Hold(*f.depth);
    p.colour = *f.colour;
    p.depth = *f.depth;
    p.width = f.width;
    p.height = f.height;
    const void* copy[] = {f.colour};
    const void* light[] = {&p.copy, f.depth};
    const void* smooth[] = {&p.light};
    const void* join[] = {&p.copy, f.depth, &p.smooth};
    p.group[kCopyStep] = Group(*f.device, kCopyStep, copy, 1);
    p.group[kLightStep] = Group(*f.device, kLightStep, light, 2);
    p.group[kSmoothStep] = Group(*f.device, kSmoothStep, smooth, 1);
    p.group[kJoinStep] = Group(*f.device, kJoinStep, join, 3);
}

float Gap(const float* p, const Capsule& c)
{
    float along = 0.0f, square = 0.0f, gap = 0.0f;
    for (int i = 0; i < 3; i++) {
        along += (p[i] - c.low[i]) * (c.high[i] - c.low[i]);
        square += (c.high[i] - c.low[i]) * (c.high[i] - c.low[i]);
    }
    const float t = square > 0.0f ? std::clamp(along / square, 0.0f, 1.0f) : 0.0f;
    for (int i = 0; i < 3; i++) {
        const float d = p[i] - c.low[i] - (c.high[i] - c.low[i]) * t;
        gap += d * d;
    }
    return std::sqrt(gap) - c.radius;
}

// The nearest bodies in reach of the lamps. One around a lamp shades nothing, or a spell on a character would be dark.
void Bodies(Inputs& in)
{
    struct Reached {
        const Capsule* body;
        float gap;
        uint32_t lamps;
    };
    Reached all[std::size(g_bodies)];
    int n = 0;
    const uint64_t now = g_converted.load(std::memory_order_relaxed);
    if (now + 4 < Presents())
        return;
    std::lock_guard<std::mutex> lk(g_bodyLock);
    for (const Capsule& c : g_bodies) {
        const Stood& stood = g_stood[c.key % std::size(g_stood)];
        if (!c.key || (c.frame != now && (stood.key.load(std::memory_order_relaxed) != c.key || stood.frame.load(std::memory_order_relaxed) != now)))
            continue;
        Reached found{&c, 1e9f, 0};
        for (int l = 0; l < int(in.lamps); l++) {
            const float gap = Gap(in.lamp[l].at, c);
            if (gap < 30.0f || gap > in.lamp[l].range)
                continue;
            found.lamps |= 1u << l;
            found.gap = std::min(found.gap, gap);
        }
        if (found.lamps)
            all[n++] = found;
    }
    const int count = std::min(n, kBodies);
    std::partial_sort(all, all + count, all + n, [](const Reached& a, const Reached& b) { return a.gap < b.gap; });
    for (int i = 0; i < count; i++) {
        auto& to = in.body[i];
        std::memcpy(to.low, all[i].body->low, sizeof to.low);
        std::memcpy(to.high, all[i].body->high, sizeof to.high);
        to.radius = all[i].body->radius;
        to.lamps = float(all[i].lamps);
    }
    in.depth[2] = float(count);
}

double Seconds()
{
    LARGE_INTEGER now, hz;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&hz);
    return double(now.QuadPart) / double(hz.QuadPart);
}

// False when no light reaches the picture.
bool Fill(const Frame& f, const Style& style, const Eye& eye, Inputs& in)
{
    const area::Lamps lamps = area::Flames(Seconds(), eye.camera);
    if (!lamps.count)
        return false;
    const float scale = float(std::max(f.scale, 1u)), strength = scenery::Flames(), half = 0.5f * float(f.width) / scale;
    in.width = float(f.width);
    in.height = float(f.height);
    in.air = 60.0f * style.air;
    in.grain[0] = float(Grain(f));
    float squeeze = 1.0f;
    double unused;
    if (!ultrawide::HudGeometry(ultrawide::Vk, squeeze, unused))
        squeeze = 1.0f;
    squeeze *= f.stretch;
    in.lens[0] = place::kX * squeeze * scale;
    in.lens[1] = place::kY * scale;
    in.lens[2] = ((place::kMiddleX - half) * squeeze + half) * scale;
    in.lens[3] = place::kMiddleY * scale;
    in.depth[0] = eye.scale;
    in.depth[1] = eye.offset;
    in.depth[3] = style.shadows ? 12.0f : 0.0f;
    float low[2] = {1.0f, 1.0f}, high[2] = {0.0f, 0.0f};
    int count = 0;
    for (int l = 0; l < lamps.count; l++) {
        const area::Lamp& from = lamps.lamp[l];
        Lamp& to = in.lamp[count];
        for (int c = 0; c < 3; c++) {
            to.at[c] = from.at[0] * eye.camera[c] + from.at[1] * eye.camera[3 + c] + from.at[2] * eye.camera[6 + c] + eye.camera[9 + c];
            to.colour[c] = from.colour[c] * strength;
        }
        to.range = from.range;
        to.nearest = from.nearest;
        const float nearest = to.at[2] - to.range, farthest = to.at[2] + to.range;
        if (farthest < 10.0f)
            continue;
        float a[2] = {0.0f, 0.0f}, b[2] = {1.0f, 1.0f};
        if (nearest > 10.0f)
            for (int c = 0; c < 2; c++) {
                const float size = c ? in.height : in.width, less = to.at[c] - to.range, more = to.at[c] + to.range;
                a[c] = std::clamp((std::min(less / nearest, less / farthest) * in.lens[c] + in.lens[2 + c]) / size, 0.0f, 1.0f);
                b[c] = std::clamp((std::max(more / nearest, more / farthest) * in.lens[c] + in.lens[2 + c]) / size, 0.0f, 1.0f);
            }
        if (!(a[0] < b[0] && a[1] < b[1]))
            continue;
        for (int c = 0; c < 2; c++) {
            low[c] = std::min(low[c], a[c]);
            high[c] = std::max(high[c], b[c]);
        }
        count++;
    }
    in.lamps = float(count);
    std::memcpy(in.area, low, sizeof low);
    std::memcpy(in.area + 2, high, sizeof high);
    return count > 0;
}

} // namespace

bool On()
{
    std::lock_guard<std::mutex> lk(g_lock);
    return g_style.on != 0;
}

bool Drawing() { return g_drawing.load(std::memory_order_relaxed) && Presents() <= g_event.load(std::memory_order_relaxed) + 10; }

void Camera(const float* camera, const float* clip)
{
    if (!g_ready.load(std::memory_order_relaxed))
        return;
    const uint64_t frame = Presents() + 1;
    if (g_eyeFrame.exchange(frame, std::memory_order_relaxed) == frame)
        return;
    int row = 0;
    for (int r = 1; r < 3; r++)
        if (std::fabs(clip[r * 4 + 3]) > std::fabs(clip[row * 4 + 3]))
            row = r;
    if (!(std::fabs(clip[row * 4 + 3]) > 1e-6f))
        return;
    const float offset = clip[row * 4 + 2] / clip[row * 4 + 3], scale = clip[14] - offset * clip[15];
    std::lock_guard<std::mutex> lk(g_lock);
    std::memcpy(g_eye.camera, camera, sizeof g_eye.camera);
    // The client stores depth as Z / 2^28.
    g_eye.offset = offset / 268435456.0f;
    g_eye.scale = scale / 268435456.0f;
    g_eye.known = true;
}

void Body(const void* mesh, const float* clip, const float* screen, size_t count)
{
    if (!g_burning.load(std::memory_order_relaxed) || count < 4)
        return;
    constexpr size_t kMost = 48;
    float p[kMost][3], middle[3] = {}, spread[3][3] = {};
    const size_t step = (count + kMost - 1) / kMost;
    int n = 0;
    for (size_t i = 0; i < count; i += step) {
        if (!(screen[i * 4 + 3] > 1.0f))
            return;
        place::Unproject(screen + i * 4, p[n]);
        for (int c = 0; c < 3; c++)
            middle[c] += p[n][c];
        n++;
    }
    for (float& m : middle)
        m /= float(n);
    for (int i = 0; i < n; i++)
        for (int a = 0; a < 3; a++)
            for (int b = 0; b < 3; b++)
                spread[a][b] += (p[i][a] - middle[a]) * (p[i][b] - middle[b]);
    int longest = 0;
    for (int a = 1; a < 3; a++)
        if (spread[a][a] > spread[longest][longest])
            longest = a;
    // The longest axis of the part.
    float axis[3] = {spread[longest][0], spread[longest][1], spread[longest][2]};
    for (int turn = 0; turn < 5; turn++) {
        const float size = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
        if (!(size > 1e-6f))
            return;
        float next[3] = {};
        for (int a = 0; a < 3; a++)
            for (int b = 0; b < 3; b++)
                next[a] += spread[a][b] * axis[b] / size;
        std::memcpy(axis, next, sizeof axis);
    }
    const float size = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
    float low = 0.0f, high = 0.0f, across = 0.0f;
    for (int i = 0; i < n; i++) {
        float along = 0.0f, whole = 0.0f;
        for (int c = 0; c < 3; c++) {
            along += (p[i][c] - middle[c]) * axis[c] / size;
            whole += (p[i][c] - middle[c]) * (p[i][c] - middle[c]);
        }
        low = std::min(low, along);
        high = std::max(high, along);
        across += std::max(whole - along * along, 0.0f);
    }
    Capsule made{};
    made.radius = std::max(std::sqrt(across / float(n)), 1.0f);
    low = std::min(low + made.radius, 0.0f);
    high = std::max(high - made.radius, 0.0f);
    for (int c = 0; c < 3; c++) {
        made.low[c] = middle[c] + axis[c] / size * low;
        made.high[c] = middle[c] + axis[c] / size * high;
    }
    if (made.radius + (high - low) * 0.5f < 5.0f)
        return;
    made.key = KeyOf(clip);
    made.mesh = reinterpret_cast<uint64_t>(mesh);
    made.frame = Presents();
    g_converted.store(made.frame, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_bodyLock);
    g_bodies[g_next++ % std::size(g_bodies)] = made;
}

void Still(const float* clip)
{
    if (!g_burning.load(std::memory_order_relaxed))
        return;
    const uint64_t key = KeyOf(clip);
    Stood& s = g_stood[key % std::size(g_stood)];
    s.key.store(key, std::memory_order_relaxed);
    s.frame.store(Presents(), std::memory_order_relaxed);
    g_converted.store(Presents(), std::memory_order_relaxed);
}

void Draw(const Frame& f)
{
    if (!g_ready.load(std::memory_order_relaxed))
        return;
    Style style;
    Eye eye;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        style = g_style;
        eye = g_eye;
    }
    const bool can = style.on && scenery::On() && scenery::Flames() > 0.0f && eye.known && place::Now().age >= 0 && f.width && f.height;
    static uint64_t drawn = 0, used = 0;
    const uint64_t now = Presents() + 1;
    if (std::exchange(drawn, now) == now)
        return;
    g_event.store(now, std::memory_order_relaxed);
    if (g_drawing.exchange(can, std::memory_order_relaxed) != can)
        scenery::Redo();
    // At the first picture of the session, or the first flame would stop the game for a moment.
    if (!g_made && style.on)
        Make(f.device);
    Inputs in{};
    const bool lit = can && Fill(f, style, eye, in);
    g_burning.store(lit && style.shadows, std::memory_order_relaxed);
    if (!lit) {
        if (g_pictures.colour && now > used + 600)
            Drop();
        return;
    }
    used = now;
    if (style.shadows)
        Bodies(in);
    Fit(f);
    g_client.write(Inner(*f.queue), &g_tools.inputs, 0, &in, sizeof in);
    void* const none = nullptr;
    const void* const targets[kSteps] = {&g_pictures.copy, &g_pictures.light, &g_pictures.smooth, f.colour};
    for (int i = 0; i < kSteps; i++)
        g_client.record(f.encoder, targets[i], i == kLightStep || i == kSmoothStep, g_tools.pipeline[i], g_pictures.group[i], &none);
    static uint64_t next = 0;
    if (const uint64_t time = GetTickCount64(); time >= next) {
        next = time + 60000;
        const Lamp& l = in.lamp[0];
        Log("light: %d lights, %d bodies, first at %.0f %.0f %.0f, range %.0f, picture %ux%u, scale %u, stretch %.3f, depth %g %g", int(in.lamps),
            int(in.depth[2]), l.at[0], l.at[1], l.at[2], l.range, f.width, f.height, f.scale, f.stretch, in.depth[0], in.depth[1]);
    }
}

void End()
{
    if (!std::exchange(g_made, false))
        return;
    Drop();
    for (int i = 0; i < kSteps; i++) {
        Release(g_tools.pipeline[i], g_client.dropPipeline);
        Release(g_tools.layout[i], g_client.dropLayout);
    }
    Release(g_tools.inputs.object, g_client.dropBuffer);
    Release(g_tools.inputs.mapping, g_client.dropMapping);
}

void Install(uint64_t)
{
    void* found[std::size(kPlaces)];
    for (size_t i = 0; i < std::size(kPlaces); i++) {
        const Place& p = kPlaces[i];
        char id[32];
        snprintf(id, sizeof id, "cg.light.%s", p.name);
        const uint64_t at = memory::ResolveNear(id, p.sig, p.rva);
        if (!at) {
            Log("light: off, %s was not found", p.name);
            return;
        }
        int32_t rel;
        std::memcpy(&rel, reinterpret_cast<const void*>(at + p.call + 1), 4);
        found[i] = reinterpret_cast<void*>(at + p.call + 5 + int64_t(rel));
    }
    std::memcpy(static_cast<void*>(&g_client), found, sizeof g_client);
    g_ready = true;
}

} // namespace cg::light

// Returns 0 when the light is not in this session or the plugin was built for another Style.
extern "C" int CgToonLight(const cg::light::Style* style, uint32_t size)
{
    using namespace cg::light;
    if (!g_ready || !style || size != sizeof(Style))
        return 0;
    std::lock_guard<std::mutex> lk(g_lock);
    g_style = *style;
    cg::inklog::Line("settings: light per point %u, shadows %u, air %.2f", style->on, style->shadows, style->air);
    return 1;
}
