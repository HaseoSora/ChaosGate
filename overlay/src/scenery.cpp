#include "scenery.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

#include "inklog.h"
#include "log.h"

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
    float lift[256], painted[256], indoors[256], facing[256], high[256];
    float cold[3], coldIndoors[3], warm[3], sun, gain;
};

std::atomic<bool> g_ready{false}, g_on{false};
// A reader takes the newest finished copy.
Table g_tables[4];
std::atomic<uint32_t> g_table{0};
// Pieces the game adds itself take the light of the map they stand in.
std::atomic<uint8_t> g_sun{kNoSun};

// Maps borrow props from other maps, so the pieces on screen vote by size and one sun lights the whole map.
void Vote(int sun, size_t count)
{
    constexpr uint64_t kWindow = 250;
    static std::atomic<uint32_t> votes[kNoSun + 1];
    static std::atomic<uint64_t> next{0};
    static std::atomic<int> before{-1};
    votes[sun].fetch_add(uint32_t(count), std::memory_order_relaxed);
    const uint64_t now = GetTickCount64();
    uint64_t due = next.load(std::memory_order_relaxed);
    if (now < due || !next.compare_exchange_strong(due, now + kWindow))
        return;
    int best = -1;
    uint32_t most = 0;
    for (int i = 0; i <= kNoSun; i++) {
        // Dungeon props are common in towns, town pieces are rare in dungeons.
        const uint32_t v = votes[i].exchange(0, std::memory_order_relaxed) * (i == kNoSun ? 1 : 4);
        if (v > most) {
            most = v;
            best = i;
        }
    }
    // Twice in a row, so a look at one corner does not turn the light.
    if (best >= 0 && before.exchange(best, std::memory_order_relaxed) == best)
        g_sun.store(uint8_t(best), std::memory_order_relaxed);
}

float Smooth(float from, float to, float v)
{
    const float t = std::clamp((v - from) / (to - from), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

void Fill(const Style& style, Table& t)
{
    constexpr float kCold[3] = {0.70f, 0.80f, 1.06f}, kWarm[3] = {1.20f, 1.06f, 0.76f};
    // Blue-grey of the same brightness as white: rooms keep their mood.
    constexpr float kIndoors[3] = {0.918f, 0.998f, 1.236f};
    const float shade = std::clamp(style.shade, 0.0f, 1.0f), lift = std::clamp(style.lift, 0.0f, 1.0f) * 0.55f,
                warm = std::clamp(style.warm, 0.0f, 1.0f);
    for (int i = 0; i < 256; i++) {
        const float light = float(i) / 128.0f, side = float(i) / 127.5f - 1.0f;
        t.indoors[i] = Smooth(0.1f, 0.95f, light);
        t.lift[i] = 1.0f + (std::min(std::pow(std::clamp(light, 0.02f, 1.0f), -lift), 3.0f) - 1.0f) * (1.0f - t.indoors[i]);
        t.painted[i] = Smooth(0.35f, 0.8f, light);
        t.facing[i] = Smooth(-0.02f, 0.22f, side);
        t.high[i] = Smooth(0.55f, 0.9f, side);
    }
    for (int c = 0; c < 3; c++) {
        t.cold[c] = 1.0f + (kCold[c] - 1.0f) * shade;
        t.coldIndoors[c] = 1.0f + (kIndoors[c] - 1.0f) * shade;
        t.warm[c] = 1.0f + (kWarm[c] - 1.0f) * warm;
    }
    t.sun = std::clamp(style.sun, 0.0f, 1.0f);
    t.gain = 0.12f * warm * t.sun;
}

void Shade(const Table& t, uint8_t sun, const float* normals, float* colour, size_t count)
{
    const bool outside = sun != kNoSun && t.sun > 0;
    // 42 degrees high.
    const float at = float(sun) * 0.0872665f, dir[3] = {0.743f * std::cos(at), 0.743f * std::sin(at), 0.669f};
    for (size_t i = 0; i < count; i++, colour += 4, normals += 3) {
        const int light = int(std::clamp(std::max({colour[0], colour[1], colour[2]}), 0.0f, 255.0f));
        float lit = t.indoors[light], up = t.lift[light];
        const float* cold = t.coldIndoors;
        if (outside) {
            const float n = normals[0] * normals[0] + normals[1] * normals[1] + normals[2] * normals[2];
            const float s = normals[0] * dir[0] + normals[1] * dir[1] + normals[2] * dir[2];
            // A piece without surface directions counts as facing the sun.
            const int k = n < 0.25f ? 200 : int(std::clamp((s + 1.0f) * 127.5f, 0.0f, 255.0f));
            lit = t.painted[light] * (1.0f - t.sun * (1.0f - t.facing[k]));
            up *= 1.0f + t.gain * t.high[k] * lit;
            cold = t.cold;
        }
        for (int c = 0; c < 3; c++)
            colour[c] = std::min(colour[c] * up * (cold[c] + (t.warm[c] - cold[c]) * lit), 255.0f);
    }
}

// One line a minute, with the commonest params to tell scenery from effects.
void Report(size_t count, uint32_t params, uint8_t sun, uint64_t ticks)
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
        double(spent) * 1e3 / double(hz.QuadPart), sun == kNoSun ? -1 : sun * 5, text.c_str());
    parts = vertices = spent = 0;
}

} // namespace

int SunOf(const uint8_t* normals, size_t count)
{
    uint32_t h = 0x811C9DC5;
    const auto add = [&](uint8_t v) { h = (h ^ v) * 0x1000193; };
    for (int i = 0; i < 4; i++)
        add(uint8_t(count >> (i * 8)));
    for (size_t i = 0; i < 16; i++)
        for (size_t c = 0; c < 3; c++)
            add(normals[i * count / 16 * 3 + c]);
    const Sun* s = std::lower_bound(std::begin(kSuns), std::end(kSuns), h, [](const Sun& a, uint32_t key) { return a.key < key; });
    return s != std::end(kSuns) && s->key == h ? s->from : -1;
}

void Light(const Style& style, uint8_t sun, const float* normals, float* colour, size_t count)
{
    Table t;
    Fill(style, t);
    Shade(t, sun, normals, colour, count);
}

void Part(const uint8_t* mesh, const float* normals, float* colour, size_t count, uint32_t params)
{
    // Frame copies and water draw the finished picture again. The sky is drawn without fog.
    if (!g_on.load(std::memory_order_relaxed) || params & (1u << 22 | 1u << 23) || !(params & 1u << 18))
        return;
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    uint64_t own[2];
    std::memcpy(own, mesh + 0x20, sizeof own);
    if (own[0] && own[1] == count && count >= 40) {
        const int sun = SunOf(reinterpret_cast<const uint8_t*>(own[0]), count);
        if (sun >= 0)
            Vote(sun, count);
    }
    const uint8_t sun = g_sun.load(std::memory_order_relaxed);
    Shade(g_tables[g_table.load(std::memory_order_acquire)], sun, normals, colour, count);
    QueryPerformanceCounter(&end);
    if (inklog::On())
        inklog::Scenery(count, sun == kNoSun ? -1 : sun * 5);
    Report(count, params, sun, uint64_t(end.QuadPart - start.QuadPart));
}

void SetReady() { g_ready = true; }

} // namespace cg::scenery

// Returns 0 when the model hooks are not in this session or the plugin was built for another Style.
extern "C" int CgToonScenery(const cg::scenery::Style* style, uint32_t size)
{
    using namespace cg::scenery;
    if (!g_ready || !style || size != sizeof(Style))
        return 0;
    const uint32_t next = (g_table.load() + 1) % 4;
    Fill(*style, g_tables[next]);
    g_table.store(next, std::memory_order_release);
    g_on = style->on != 0;
    cg::inklog::Line("settings: scenery %u, sun %.2f, brighter %.2f, blue %.2f, warm %.2f", style->on, style->sun, style->lift, style->shade,
                     style->warm);
    return 1;
}
