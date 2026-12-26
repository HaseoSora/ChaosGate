#include "scenery.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "area.h"
#include "inklog.h"
#include "log.h"
#include "place.h"

namespace cg::scenery {
namespace {

struct Sun {
    uint32_t key;
    uint8_t from;
};
constexpr Sun kSuns[] = {
#include "suns.inc"
};

// Everything that does not depend on the vertex, by its brightest channel or by the cosine to the sun.
struct Table {
    float lift[256], painted[256], facing[256];
    float indoors[256], raise[256];
    float cold[3], warm[3], coldIndoors[3], warmIndoors[3], direction, glow, own, rich, flames;
    // Fields, by the cosine to the sun: what the light changes by, how lit it is, and what turns a colour into its paint.
    float relit[256][3], sunny[256], paint[256], coldField[3], warmField[3];
    bool area;
};

std::atomic<bool> g_ready{false}, g_on{false};
// A reader takes the newest finished copy.
Table g_tables[4];
std::atomic<uint32_t> g_table{0};
std::mutex g_fill;
Style g_style{};
// Pieces the game adds itself take the light of the map they stand in.
std::atomic<uint8_t> g_sun{kNoSun};

// Until when every part is made again, in milliseconds.
std::atomic<uint64_t> g_redo{0};

double Seconds()
{
    static const double tick = [] {
        LARGE_INTEGER hz;
        QueryPerformanceFrequency(&hz);
        return 1.0 / double(hz.QuadPart);
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart) * tick;
}

// Where a part made while something burned stands, by the matrix that drew it. Parts can share a matrix, so a ball grows
// over all of them. A radius below 0 is a part that takes no light.
struct Kept {
    uint64_t key;
    float at[3], radius;
    double reached;
};
constexpr size_t kKept = 8192, kLocks = 16;
Kept g_kept[kKept];
std::mutex g_keptLock[kLocks];
std::atomic<double> g_burned{-10.0};

uint64_t KeyOf(const float* clip)
{
    uint64_t v[8], h = 0x9E3779B97F4A7C15;
    std::memcpy(v, clip, sizeof v);
    for (uint64_t x : v) {
        h = (h ^ x) * 0xFF51AFD7ED558CCD;
        h ^= h >> 32;
    }
    return h | 1;
}

void Keep(const float* clip, const float* at, float radius, bool reached, double now)
{
    const uint64_t key = KeyOf(clip);
    const size_t slot = (key >> 8) % kKept;
    std::lock_guard<std::mutex> lk(g_keptLock[slot % kLocks]);
    Kept& k = g_kept[slot];
    if (k.key != key) {
        k = {key, {at[0], at[1], at[2]}, radius, -10.0};
    } else if (radius >= 0.0f) {
        const float d[3] = {at[0] - k.at[0], at[1] - k.at[1], at[2] - k.at[2]};
        if (k.radius < 0.0f)
            k = {key, {at[0], at[1], at[2]}, radius, k.reached};
        else
            k.radius = std::max(k.radius, std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) + radius);
    }
    if (reached)
        k.reached = now;
}

// When the client last lit a new field, 0 once a known piece of it is drawn: the old area still votes while it loads.
std::atomic<uint64_t> g_entering{0};

// With a still camera only moving props are drawn, and dungeons share many of them. So each piece counts once per area.
constexpr size_t kPieces = std::size(kSuns);
constexpr uint32_t kFew = 8, kMemory = 12;
std::atomic<uint32_t> g_seen[kPieces], g_points[kPieces];
std::atomic<uint64_t> g_drawn[kPieces];
std::atomic<uint32_t> g_look{1}, g_since{1};
// When the area's light last changed, 0 once handled. Every part is redrawn within kView of it.
std::atomic<uint64_t> g_relit{0};
constexpr uint64_t kQuarter = 250, kView = 100;

void Judge(uint64_t now)
{
    static int before = -1;
    const uint32_t look = g_look.load(std::memory_order_relaxed);
    const uint8_t current = g_sun.load(std::memory_order_relaxed);
    uint32_t here = 0, same = 0;
    for (size_t i = 0; i < kPieces; i++)
        if (g_drawn[i].load(std::memory_order_relaxed) + kQuarter > now) {
            here++;
            same += kSuns[i].from == current;
        }
    uint64_t relit = g_relit.load(std::memory_order_relaxed);
    const bool light = relit && now >= relit + kView && g_relit.compare_exchange_strong(relit, 0);
    // New light, or many pieces and none of the current map: maybe a new area.
    const uint64_t from = light ? relit + 1 : here >= kFew && !same ? now - kQuarter + 1 : 0;
    const uint32_t since = g_since.load(std::memory_order_relaxed);
    uint64_t votes[kField + 1] = {};
    for (size_t i = 0; i < kPieces; i++) {
        if (g_drawn[i].load(std::memory_order_relaxed) < from)
            g_seen[i] = 0;
        const uint32_t seen = g_seen[i].load(std::memory_order_relaxed);
        // Dungeon props are common in towns, town pieces are rare in dungeons.
        if (seen >= since && look - seen < kMemory)
            votes[kSuns[i].from] += uint64_t(g_points[i].load(std::memory_order_relaxed)) * (kSuns[i].from == kNoSun ? 1 : 4);
    }
    const uint64_t* most = std::max_element(std::begin(votes), std::end(votes));
    const int best = *most ? int(most - votes) : -1;
    // Twice in a row, so a look at one corner does not turn the light.
    if (best >= 0 && (std::exchange(before, best) == best || light))
        g_sun.store(uint8_t(best), std::memory_order_relaxed);
    if (here >= kFew)
        g_look = look + 1;
}

// Maps borrow props from other maps, so the pieces vote by size and one sun lights the whole map.
void Vote(size_t piece, size_t count)
{
    static std::atomic<uint64_t> next{0};
    const uint64_t now = GetTickCount64();
    if (const uint64_t entered = g_entering.load(std::memory_order_relaxed)) {
        if (kSuns[piece].from != kField && now - entered < 20000)
            return;
        g_entering = 0;
        g_since = ++g_look;
    }
    g_points[piece].store(uint32_t(count), std::memory_order_relaxed);
    g_seen[piece].store(g_look.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_drawn[piece].store(now, std::memory_order_relaxed);
    uint64_t due = next.load(std::memory_order_relaxed);
    const uint64_t relit = g_relit.load(std::memory_order_relaxed);
    if ((now >= due || (relit && now >= relit + kView)) && next.compare_exchange_strong(due, now + kQuarter))
        Judge(now);
}

float Smooth(float from, float to, float v)
{
    const float t = std::clamp((v - from) / (to - from), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

float Grey(const float* c) { return 0.30f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }

// The hue of a colour at the brightness of white.
void Hue(const float* c, float low, float high, float* out)
{
    const float grey = std::max(Grey(c), 1e-3f);
    for (int i = 0; i < 3; i++)
        out[i] = std::clamp(c[i] / grey, low, high);
}

// A drawn colour moved toward the hue of the area's light, as bright as it was.
void Blend(const float* drawn, float share, const float* light, float weight, float* out)
{
    float a[3], b[3];
    Hue(drawn, 0.0f, 9.0f, a);
    Hue(light, 0.6f, 1.6f, b);
    for (int c = 0; c < 3; c++)
        a[c] = std::pow(a[c], share) * std::pow(b[c], weight);
    const float scale = Grey(drawn) / std::max(Grey(a), 1e-3f);
    for (int c = 0; c < 3; c++)
        out[c] = std::clamp(a[c] * scale, 0.45f, 1.5f);
}

// Less for a light that has a colour of its own.
float Plain(const float* c)
{
    const float top = std::max({c[0], c[1], c[2]});
    return 1.0f - 0.9f * (top - std::min({c[0], c[1], c[2]})) / std::max(top, 1e-3f);
}

// The client lights a field once when it loads: paint * (ambient + facing * sun). The smooth light is taken out again and put
// back with a drawn edge. Flat ground keeps its brightness.
void FillField(const Style& style, const area::Light& light, const float* cold, const float* warm, Table& t)
{
    const float lift = 1.0f + 0.25f * std::clamp(style.lift, 0.0f, 1.0f), ground = std::max(light.dir[2], 0.3f);
    const float shade = std::clamp(style.shade, 0.0f, 1.0f) * 0.85f * Plain(light.ambient),
                sun = std::clamp(style.warm, 0.0f, 1.0f) * Plain(light.colour), *A = light.ambient, *S = light.colour;
    float blue[3], gold[3];
    Hue(cold, 0.0f, 9.0f, blue);
    Hue(warm, 0.0f, 9.0f, gold);
    for (int c = 0; c < 3; c++) {
        t.coldField[c] = 1.0f + (blue[c] - 1.0f) * shade;
        t.warmField[c] = 1.0f + (gold[c] - 1.0f) * sun;
    }
    for (int i = 0; i < 256; i++) {
        const float facing = float(i) / 255.0f, drawn = ground * Smooth(0.04f, 0.30f, facing) + std::max(facing - ground, 0.0f) * 0.6f,
                    now = facing + (drawn - facing) * t.direction;
        float most = 0.0f;
        for (int c = 0; c < 3; c++) {
            const float full = A[c] + facing * S[c];
            most = std::max(most, full);
            t.relit[i][c] = (A[c] + ground * S[c]) / std::max(A[c] * lift + ground * S[c], 0.02f) * (A[c] * lift + now * S[c]) / std::max(full, 0.02f);
        }
        t.sunny[i] = std::min(now / ground, 1.0f);
        t.paint[i] = 256.0f / 255.0f / std::max(most, 0.05f);
    }
}

void Fill(const Style& style, const area::Light* light, Table& t)
{
    constexpr float kCold[3] = {0.62f, 0.76f, 1.12f}, kWarm[3] = {1.20f, 1.06f, 0.76f};
    // Blue-grey of the same brightness as white.
    constexpr float kIndoors[3] = {0.78f, 0.98f, 1.50f};
    const float shade = std::clamp(style.shade, 0.0f, 1.0f), lift = std::clamp(style.lift, 0.0f, 1.0f) * 0.55f,
                warm = std::clamp(style.warm, 0.0f, 1.0f);
    for (int i = 0; i < 256; i++) {
        const float light = float(i) / 128.0f, side = float(i) / 127.5f - 1.0f;
        t.indoors[i] = Smooth(0.1f, 0.95f, light);
        const float up = std::clamp(light, 0.02f, 1.0f);
        t.lift[i] = 1.0f + (std::min(std::pow(up, -lift), 3.0f) - 1.0f) * (1.0f - t.indoors[i]);
        // A room's light is painted: its bright places gain, the dark ones hardly.
        t.raise[i] = (1.0f + (std::pow(up, -lift * 0.27f) - 1.0f) * (1.0f - t.indoors[i])) *
                     (1.0f + warm * (0.40f * Smooth(0.55f, 1.0f, light) - 0.20f));
        t.painted[i] = Smooth(0.35f, 0.9f, light);
        t.facing[i] = Smooth(-0.02f, 0.30f, side);
    }
    float cold[3], sunlit[3], room[3];
    std::memcpy(cold, kCold, sizeof cold);
    std::memcpy(sunlit, kWarm, sizeof sunlit);
    std::memcpy(room, kIndoors, sizeof room);
    if (light) {
        Blend(kCold, 0.6f, light->ambient, 0.8f, cold);
        Blend(kWarm, 0.6f, light->colour, 0.6f, sunlit);
        Blend(kIndoors, 0.4f, light->ambient, 0.6f, room);
    }
    for (int c = 0; c < 3; c++) {
        t.cold[c] = 1.0f + (cold[c] - 1.0f) * shade;
        t.coldIndoors[c] = 1.0f + (room[c] - 1.0f) * shade * 0.45f;
        t.warm[c] = 1.0f + (sunlit[c] - 1.0f) * warm;
        t.warmIndoors[c] = 1.0f + (kWarm[c] - 1.0f) * warm * 0.35f;
    }
    t.direction = std::clamp(style.direction, 0.0f, 1.0f);
    t.own = 0.50f * warm;
    t.rich = 0.60f * warm;
    t.glow = 0.30f * std::clamp(style.lift, 0.0f, 1.0f);
    t.flames = std::clamp(style.flames, 0.0f, 1.0f);
    t.area = light != nullptr;
    if (light)
        FillField(style, *light, kCold, kWarm, t);
}

void Refill(const Style* style)
{
    std::lock_guard<std::mutex> lk(g_fill);
    if (style)
        g_style = *style;
    area::Light light;
    const bool known = area::Main(light);
    const uint32_t next = (g_table.load() + 1) % 4;
    Fill(g_style, known ? &light : nullptr, g_tables[next]);
    g_table.store(next, std::memory_order_release);
}

// The light on one part, in the part's own space.
struct Rays {
    bool sun, indoors, field;
    float dir[3];
    float level;  // the cosine of flat ground, a little less
};

// Coloured paint is the glow of a torch or a crystal: it keeps its hue and gains the most. Plain stone stays plain.
void ShadeRoom(const Table& t, const Rays& r, const float* normals, float* colour, size_t count)
{
    const float side = r.sun ? 0.16f * t.direction : 0.0f;
    for (size_t i = 0; i < count; i++, colour += 4, normals += 3) {
        const float top = std::clamp(std::max({colour[0], colour[1], colour[2]}), 0.0f, 255.0f);
        const float low = std::min({colour[0], colour[1], colour[2]});
        const int light = int(top);
        const float hue = Smooth(0.10f, 0.45f, (top - low) / std::max(top, 1.0f)), lit = t.indoors[light];
        float up = t.raise[light] * (1.0f + t.own * hue);
        // A piece without surface directions takes none.
        if (normals[0] * normals[0] + normals[1] * normals[1] + normals[2] * normals[2] >= 0.25f)
            up *= 1.0f + side * std::clamp(normals[0] * r.dir[0] + normals[1] * r.dir[1] + normals[2] * r.dir[2], -1.0f, 1.0f);
        const float grey = 0.30f * colour[0] + 0.59f * colour[1] + 0.11f * colour[2], rich = 1.0f + t.rich * hue;
        float k[3];
        for (int c = 0; c < 3; c++) {
            const float tint = t.coldIndoors[c] + (t.warmIndoors[c] - t.coldIndoors[c]) * lit;
            k[c] = std::max(grey + (colour[c] - grey) * rich, 0.0f) * up * (1.0f + (tint - 1.0f) * (1.0f - hue));
        }
        const float most = std::max({k[0], k[1], k[2], 255.0f});
        for (int c = 0; c < 3; c++)
            colour[c] = k[c] * (255.0f / most);
    }
}

void ShadeField(const Table& t, const Rays& r, const float* normals, float* colour, size_t count)
{
    // A piece without surface directions was not lit by the client.
    const int flat = int(std::clamp(r.dir[2], 0.3f, 1.0f) * 255.0f);
    for (size_t i = 0; i < count; i++, colour += 4, normals += 3) {
        const bool turned = normals[0] * normals[0] + normals[1] * normals[1] + normals[2] * normals[2] >= 0.25f;
        const float s = normals[0] * r.dir[0] + normals[1] * r.dir[1] + normals[2] * r.dir[2];
        const int facing = turned ? int(std::clamp(s, 0.0f, 1.0f) * 255.0f) : flat;
        const int paint = int(std::clamp(std::max({colour[0], colour[1], colour[2]}) * t.paint[facing], 0.0f, 128.0f));
        const float lit = t.painted[paint] * t.sunny[facing], up = t.lift[paint];
        float k[3];
        for (int c = 0; c < 3; c++)
            k[c] = std::max(colour[c], 0.0f) * t.relit[facing][c] * up * (t.coldField[c] + (t.warmField[c] - t.coldField[c]) * lit);
        const float most = std::max({k[0], k[1], k[2], 255.0f});
        for (int c = 0; c < 3; c++)
            colour[c] = k[c] * (255.0f / most);
    }
}

void Shade(const Table& t, const Rays& r, const float* normals, float* colour, size_t count)
{
    if (r.indoors)
        return ShadeRoom(t, r, normals, colour, count);
    if (r.field && t.area)
        return ShadeField(t, r, normals, colour, count);
    // Flat ground is the middle: brightening it would burn out snow and sand.
    const float more = 0.16f * t.direction / (1.0f - r.level), less = 0.50f * t.direction / (1.0f + r.level);
    for (size_t i = 0; i < count; i++, colour += 4, normals += 3) {
        const float top = std::clamp(std::max({colour[0], colour[1], colour[2]}), 0.0f, 255.0f);
        const int light = int(top);
        // Paint with a colour of its own is the glow of a lamp and keeps it.
        const float plain = 1.0f - 0.85f * Smooth(0.10f, 0.45f, (top - std::min({colour[0], colour[1], colour[2]})) / std::max(top, 1.0f));
        const float n = normals[0] * normals[0] + normals[1] * normals[1] + normals[2] * normals[2];
        const float s = std::clamp(normals[0] * r.dir[0] + normals[1] * r.dir[1] + normals[2] * r.dir[2], -1.0f, 1.0f);
        const bool turned = n >= 0.25f;
        // A piece without surface directions counts as facing the sun.
        const float facing = turned ? t.facing[int((s + 1.0f) * 127.5f)] : 1.0f;
        const float lit = t.painted[light] * (1.0f - t.direction * (1.0f - facing));
        float up = t.lift[light];
        if (turned)
            up *= 1.0f + (s - r.level) * (s > r.level ? more : less);
        up *= 1.0f + t.glow * (1.0f - lit);
        for (int c = 0; c < 3; c++)
            colour[c] = std::min(colour[c] * up * (1.0f + (t.cold[c] + (t.warm[c] - t.cold[c]) * lit - 1.0f) * plain), 255.0f);
    }
}

// Adds the light of flames and spells, full up to nearest and falling evenly to nothing at their range, as on characters. Works where the camera sees things:
// distances are the same there, and the converter has the positions on screen already. Returns how many reached the part.
int Burn(const area::Lamps& lamps, float strength, const place::Spot& spot, const float* normals, const float* screen, float* colour, size_t count, float* ball)
{
    thread_local std::vector<float> seen;
    seen.resize(count * 3);
    float low[3] = {1e9f, 1e9f, 1e9f}, high[3] = {-1e9f, -1e9f, -1e9f}, axes[9];
    for (size_t i = 0; i < count; i++) {
        float* p = &seen[i * 3];
        place::Unproject(screen + i * 4, p);
        for (int c = 0; c < 3; c++) {
            low[c] = std::min(low[c], p[c]);
            high[c] = std::max(high[c], p[c]);
        }
    }
    for (int a = 0; a < 3; a++) {
        const float* axis = spot.seen + a * 3;
        const float length = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
        for (int c = 0; c < 3; c++)
            axes[a * 3 + c] = axis[c] / std::max(length, 1e-6f);
    }
    float middle[3], square = 0.0f;
    for (int c = 0; c < 3; c++) {
        middle[c] = 0.5f * (low[c] + high[c]) - spot.camera[9 + c];
        square += 0.25f * (high[c] - low[c]) * (high[c] - low[c]);
    }
    for (int c = 0; c < 3; c++)
        ball[c] = middle[0] * spot.camera[c * 3] + middle[1] * spot.camera[c * 3 + 1] + middle[2] * spot.camera[c * 3 + 2];
    ball[3] = std::sqrt(square);
    int reached = 0;
    for (int l = 0; l < lamps.count; l++) {
        const area::Lamp& lamp = lamps.lamp[l];
        float at[3], away = 0.0f;
        for (int c = 0; c < 3; c++) {
            at[c] = lamp.at[0] * spot.camera[c] + lamp.at[1] * spot.camera[3 + c] + lamp.at[2] * spot.camera[6 + c] + spot.camera[9 + c];
            const float out = std::max({low[c] - at[c], at[c] - high[c], 0.0f});
            away += out * out;
        }
        const float range = lamp.range, wide = range * range;
        if (!(away < wide))
            continue;
        reached++;
        for (size_t i = 0; i < count; i++) {
            const float *p = &seen[i * 3], *n = normals + i * 3;
            const float d[3] = {at[0] - p[0], at[1] - p[1], at[2] - p[2]};
            const float square = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            if (!(square < wide))
                continue;
            const float length = std::max(std::sqrt(square), 1.0f), fade = std::min((range - length) / std::max(range - lamp.nearest, 1.0f), 1.0f);
            const float along = n[0] * (d[0] * axes[0] + d[1] * axes[1] + d[2] * axes[2]) + n[1] * (d[0] * axes[3] + d[1] * axes[4] + d[2] * axes[5]) +
                                n[2] * (d[0] * axes[6] + d[1] * axes[7] + d[2] * axes[8]);
            // A little past the edge, or a flame in a wall's plane would not reach it.
            const float facing = (along / length + 0.2f) / 1.2f;
            if (!(facing > 0.0f))
                continue;
            // The void around rooms is painted black and stays so.
            const float painted = std::min(std::max({colour[i * 4], colour[i * 4 + 1], colour[i * 4 + 2]}) / 16.0f, 1.0f);
            const float add = 230.0f * strength * fade * std::min(facing, 1.0f) * painted;
            float* k = colour + i * 4;
            for (int c = 0; c < 3; c++)
                k[c] += add * lamp.colour[c];
            // Dimmed as a whole, or a flame turns yellow where it is brightest.
            const float most = std::max({k[0], k[1], k[2]});
            for (int c = 0; most > 255.0f && c < 3; c++)
                k[c] *= 255.0f / most;
        }
    }
    return reached;
}

// One line a minute, with the commonest params to tell scenery from effects.
void Report(size_t count, uint32_t params, int sun, uint64_t ticks)
{
    static std::mutex lock;
    static uint64_t next, parts, vertices, spent;
    static struct {
        uint32_t params;
        uint64_t parts;
    } kinds[12];
    const std::unique_lock held(lock, std::try_to_lock);
    if (!held)
        return;
    parts++;
    vertices += count;
    spent += ticks;
    for (auto& k : kinds) {
        if (k.parts && k.params != params)
            continue;
        k.params = params;
        k.parts++;
        break;
    }
    const uint64_t now = GetTickCount64();
    if (now < next)
        return;
    const bool first = !next;
    next = now + (first ? 10000 : 60000);
    if (first)
        return;
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    std::string text;
    char one[40];
    for (auto& k : kinds) {
        if (!k.parts)
            break;
        snprintf(one, sizeof one, " %08X:%llu", k.params, (unsigned long long)k.parts);
        text += one;
        k.parts = 0;
    }
    Log("scenery: %llu parts, %llu vertices, %.1f ms in all, sun %d, params%s", (unsigned long long)parts, (unsigned long long)vertices,
        double(spent) * 1e3 / double(hz.QuadPart), sun, text.c_str());
    parts = vertices = spent = 0;
}

} // namespace

static uint32_t Hash(const uint8_t* normals, size_t count)
{
    uint32_t h = 0x811C9DC5;
    const auto add = [&](uint8_t v) { h = (h ^ v) * 0x1000193; };
    for (int i = 0; i < 4; i++)
        add(uint8_t(count >> (i * 8)));
    for (size_t i = 0; i < 16; i++)
        for (size_t c = 0; c < 3; c++)
            add(normals[i * count / 16 * 3 + c]);
    return h;
}

// Index in kSuns, or -1.
static int Find(const uint8_t* normals, size_t count)
{
    const uint32_t h = Hash(normals, count);
    const Sun* s = std::lower_bound(std::begin(kSuns), std::end(kSuns), h, [](const Sun& a, uint32_t key) { return a.key < key; });
    return s != std::end(kSuns) && s->key == h ? int(s - kSuns) : -1;
}

int SunOf(const uint8_t* normals, size_t count)
{
    const int piece = Find(normals, count);
    return piece < 0 ? -1 : kSuns[piece].from;
}

bool On() { return g_on.load(std::memory_order_relaxed); }

void FieldLoaded()
{
    g_entering = GetTickCount64();
    g_sun.store(kField, std::memory_order_relaxed);
}

static bool Changed(uint64_t tick);

void Part(const uint8_t* mesh, const float* normals, const float* screen, const float* clip, float* colour, size_t count, uint32_t params)
{
    // Frame copies and water draw the finished picture again. The sky is drawn without fog.
    if (!On())
        return;
    if (params & (1u << 22 | 1u << 23) || !(params & 1u << 18)) {
        // OBJ_sr2clo_1_2 of Dun Loireag. The client leaves out the solid layer under it, so it becomes the solid one.
        if (count == 5392) {
            uint64_t at[2];
            std::memcpy(at, mesh + 0x20, sizeof at);
            if (at[0] && at[1] == count && Hash(reinterpret_cast<const uint8_t*>(at[0]), count) == 0x402B2746)
                for (size_t i = 0; i < count; i++)
                    colour[i * 4 + 3] = 640.0f;
        }
        const double now = Seconds();
        const float none[3] = {};
        if (now - g_burned.load(std::memory_order_relaxed) < 0.5)
            Keep(clip, none, -1.0f, false, now);
        return;
    }
    LARGE_INTEGER start, end, hz;
    QueryPerformanceCounter(&start);
    QueryPerformanceFrequency(&hz);
    // Stale only runs for parts that did not move.
    Changed(GetTickCount64());
    uint64_t own[2];
    std::memcpy(own, mesh + 0x20, sizeof own);
    if (own[0] && own[1] == count && count >= 40) {
        const int piece = Find(reinterpret_cast<const uint8_t*>(own[0]), count);
        if (piece >= 0)
            Vote(size_t(piece), count);
    }
    const Table& t = g_tables[g_table.load(std::memory_order_acquire)];
    const uint8_t painted = g_sun.load(std::memory_order_relaxed);
    Rays r{};
    r.indoors = painted == kNoSun;
    r.field = painted == kField;
    place::Spot spot;
    area::Light main;
    const float* sun = main.dir;
    const bool placed = place::Find(clip, spot);
    int from = -1;
    if (placed && area::Main(main)) {
        // The light on the characters, turned into the part's space.
        r.sun = true;
        r.level = 0.8f * std::max(sun[2], 0.0f);
        for (int a = 0; a < 3; a++) {
            const float* axis = spot.world + a * 3;
            const float length = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
            r.dir[a] = (axis[0] * sun[0] + axis[1] * sun[1] + axis[2] * sun[2]) / std::max(length, 1e-6f);
        }
        from = (int(std::lround(std::atan2(sun[1], sun[0]) * 57.29578f)) + 360) % 360;
    } else if (!r.indoors) {
        // The direction the map was painted with, 42 degrees high.
        const float at = (r.field ? 63.0f : float(painted)) * 0.0872665f;
        r.field = false;
        r.sun = true;
        r.dir[0] = 0.743f * std::cos(at);
        r.dir[1] = 0.743f * std::sin(at);
        r.dir[2] = 0.669f;
        r.level = 0.8f * r.dir[2];
        from = painted == kField ? 315 : painted * 5;
    }
    Shade(t, r, normals, colour, count);
    int burning = 0, reached = 0;
    if (placed && screen && t.flames > 0.0f) {
        const area::Lamps all = area::Flames(double(start.QuadPart) / double(hz.QuadPart));
        burning = all.count;
        if (burning && count) {
            float ball[4];
            reached = Burn(all, t.flames, spot, normals, screen, colour, count, ball);
            Keep(clip, ball, ball[3], reached > 0, Seconds());
        }
    }
    QueryPerformanceCounter(&end);
    const place::State camera = place::Now();
    if (inklog::On())
        inklog::Scenery({count, from, painted == kField, r.indoors, placed, burning, reached, camera.age, camera.agreed, camera.off});
    Report(count, params, from, uint64_t(end.QuadPart - start.QuadPart));
}

void SetReady() { g_ready = true; }

void Redo() { g_redo.store(GetTickCount64() + 200, std::memory_order_relaxed); }

// Once a tick is enough to notice another sun or camera.
static bool Changed(uint64_t tick)
{
    static std::atomic<uint64_t> looked{0};
    uint64_t last = looked.load(std::memory_order_relaxed);
    if (tick == last || !looked.compare_exchange_strong(last, tick))
        return false;
    constexpr int kLight = sizeof(area::Light) / sizeof(float), kValues = kLight + 2;
    static float before[kValues];
    float now[kValues] = {};
    area::Light main;
    if (area::Main(main))
        std::memcpy(now, &main, sizeof main);
    now[kValues - 2] = place::Now().age >= 0;
    now[kValues - 1] = g_sun.load(std::memory_order_relaxed);
    float change = 0.0f, light = 0.0f;
    for (int i = 0; i < kValues; i++) {
        change += std::fabs(now[i] - before[i]);
        if (i < kLight)
            light = change;
    }
    if (change <= 0.02f)
        return false;
    std::memcpy(before, now, sizeof before);
    if (light > 0.02f)
        g_relit = tick;
    Refill(nullptr);
    Redo();
    return true;
}

bool Stale(const float* clip)
{
    const uint64_t tick = GetTickCount64();
    if (tick < g_redo.load(std::memory_order_relaxed))
        return true;
    if (!On())
        return false;
    if (Changed(tick))
        return true;
    const float strength = g_tables[g_table.load(std::memory_order_acquire)].flames;
    if (!(strength > 0.0f) || place::Now().age < 0)
        return false;
    thread_local area::Lamps lamps{};
    thread_local double read = -10.0;
    const double now = Seconds();
    if (now - read > 0.002) {
        lamps = area::Flames(now);
        read = now;
        if (lamps.count)
            g_burned.store(now, std::memory_order_relaxed);
    }
    if (now - g_burned.load(std::memory_order_relaxed) > 0.5)
        return false;
    const uint64_t key = KeyOf(clip);
    const size_t slot = (key >> 8) % kKept;
    std::lock_guard<std::mutex> lk(g_keptLock[slot % kLocks]);
    const Kept& k = g_kept[slot];
    if (k.key != key)
        return lamps.count > 0;
    // A little longer than the light itself, so its last glow goes too.
    if (now - k.reached < 0.25)
        return true;
    for (int l = 0; l < lamps.count && k.radius >= 0.0f; l++) {
        const float *a = lamps.lamp[l].at, d[3] = {a[0] - k.at[0], a[1] - k.at[1], a[2] - k.at[2]}, r = lamps.lamp[l].range + k.radius;
        if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < r * r)
            return true;
    }
    return false;
}

} // namespace cg::scenery

// Returns 0 when the model hooks are not in this session or the plugin was built for another Style.
extern "C" int CgToonScenery(const cg::scenery::Style* style, uint32_t size)
{
    using namespace cg::scenery;
    if (!g_ready || !style || size != sizeof(Style))
        return 0;
    static Style last{};
    if (std::memcmp(&last, style, sizeof last) != 0) {
        last = *style;
        Redo();
    }
    Refill(style);
    g_on = style->on != 0;
    cg::inklog::Line("settings: scenery %u, direction %.2f, brighter %.2f, blue %.2f, warm %.2f, flames %.2f", style->on, style->direction,
                     style->lift, style->shade, style->warm, style->flames);
    return 1;
}
