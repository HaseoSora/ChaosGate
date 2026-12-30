#include "area.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>

namespace cg::area {
namespace {

std::mutex g_lock;

struct Vote {
    Light light;
    int count;
};
Vote g_votes[8];
Light g_sun, g_before;
bool g_has = false, g_had = false;
double g_next = 0.0;

struct Flame {
    float at[3], colour[3], nearest, range, power, target;
    double seen;
    uint32_t set;
    bool used;
};
Flame g_flames[24];
double g_moved = 0.0;
uint32_t g_set = 0;

Glow g_glows[16];
std::atomic<float> g_player[2] = {1e9f, 1e9f};
std::atomic<double> g_glowing{0.0};  // when the last one is out

// Waves that never line up, so it does not look like a loop. Lightning strikes at most three times a second.
float Beat(Burn burn, float t)
{
    if (burn == Burn::kFlame)
        return 0.86f + 0.09f * std::sin(t * 23.0f) + 0.05f * std::sin(t * 41.0f + 1.0f);
    if (burn == Burn::kRipple)
        return 0.90f + 0.10f * std::sin(t * 7.0f);
    if (burn == Burn::kFlash) {
        const float beat = t * 2.6f + 0.25f * std::sin(t * 3.7f), since = beat - std::floor(beat);
        return 0.50f + 0.60f * std::exp(-5.0f * since);
    }
    return 1.0f;
}

float PowerOf(const Glow& g, double now)
{
    const float t = float(now - g.start);
    if (!(t > 0.0f) || !(t < g.rise + g.hold + g.fade))
        return 0.0f;
    return std::min({1.0f, t / g.rise, (g.rise + g.hold + g.fade - t) / g.fade}) * Beat(g.burn, t);
}

bool Same(const float* a, const float* b, float most)
{
    for (int i = 0; i < 3; i++)
        if (std::fabs(a[i] - b[i]) > most)
            return false;
    return true;
}

bool Same(const Light& a, const Light& b)
{
    return Same(a.dir, b.dir, 0.01f) && Same(a.ambient, b.ambient, 0.03f) && Same(a.colour, b.colour, 0.03f);
}

void Count(const Light& light, double now)
{
    for (Vote& v : g_votes) {
        if (v.count && !Same(v.light, light))
            continue;
        v.light = light;
        v.count++;
        break;
    }
    if (now < g_next)
        return;
    g_next = now + 0.25;
    // Menus light their own models, so the light most models get counts, twice in a row.
    const Vote* best = std::max_element(std::begin(g_votes), std::end(g_votes), [](const Vote& a, const Vote& b) { return a.count < b.count; });
    if (g_had && Same(g_before, best->light)) {
        g_sun = best->light;
        g_has = g_sun.dir[0] != 0.0f || g_sun.dir[1] != 0.0f || g_sun.dir[2] != 0.0f;
    }
    g_before = best->light;
    g_had = true;
    for (Vote& v : g_votes)
        v.count = 0;
}

// The client draws the flame of a symbol only within 7000 of a player, but its light burns at any distance.
float Near(const float* at, const float* player) { return std::clamp((7000.0f - std::hypot(at[0] - player[0], at[1] - player[1])) / 400.0f, 0.0f, 1.0f); }

// Strengths follow the client's a little late, so a flame glows instead of blinking, and a light that ends fades out.
void Move(double now)
{
    const double passed = now - g_moved;
    if (passed < 0.002)
        return;
    g_moved = now;
    const float k = float(1.0 - std::exp(-std::min(passed, 1.0) / 0.08));
    for (Flame& f : g_flames) {
        if (!f.used)
            continue;
        const bool gone = now - f.seen > 0.1;
        f.power += ((gone ? 0.0f : f.target) - f.power) * k;
        if (gone && f.power < 0.01f)
            f.used = false;
    }
}

} // namespace

void Seen(const inklog::SceneLight* lights, size_t count, const float* ambient, double now)
{
    Light main{};
    std::memcpy(main.ambient, ambient, sizeof main.ambient);
    for (size_t i = 0; i < count; i++) {
        const inklog::SceneLight& l = lights[i];
        if (l.kind == 2 || l.kind == 4)
            continue;
        const float n = std::sqrt(l.dir[0] * l.dir[0] + l.dir[1] * l.dir[1] + l.dir[2] * l.dir[2]);
        if (!(n > 1e-4f))
            continue;
        for (int c = 0; c < 3; c++) {
            main.dir[c] = -l.dir[c] / n;
            main.colour[c] = l.colour[c] * std::clamp(l.intensity, 0.0f, 3.0f);
        }
        break;
    }
    std::lock_guard<std::mutex> lk(g_lock);
    Count(main, now);
    // Lights of a menu stand in another world.
    if (g_has && !Same(main.dir, g_sun.dir, 0.01f))
        return;
    g_set++;
    for (size_t i = 0; i < count; i++) {
        const inklog::SceneLight& l = lights[i];
        if (l.kind != 4 || l.priority < 1 || !(l.range > 1.0f) || !(l.range < 5000.0f))
            continue;
        Flame *mine = nullptr, *spare = nullptr;
        float nearest = 150.0f * 150.0f;
        for (Flame& f : g_flames) {
            if (!f.used) {
                spare = spare ? spare : &f;
                continue;
            }
            const float d[3] = {f.at[0] - l.at[0], f.at[1] - l.at[1], f.at[2] - l.at[2]};
            const float far = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            // One flame of ours for each of the client's, also when two burn side by side.
            if (f.set != g_set && far < nearest && Same(f.colour, l.colour, 0.02f)) {
                nearest = far;
                mine = &f;
            }
        }
        if (!mine) {
            if (!spare)
                continue;
            mine = spare;
            *mine = {};
            mine->used = true;
            if (inklog::On())
                inklog::Line("flame lit: colour %.2f %.2f %.2f, strength %.2f, near %.0f, range %.0f, at %.0f %.0f %.0f", l.colour[0], l.colour[1],
                             l.colour[2], l.intensity, l.nearest, l.range, l.at[0], l.at[1], l.at[2]);
        }
        std::memcpy(mine->at, l.at, sizeof mine->at);
        std::memcpy(mine->colour, l.colour, sizeof mine->colour);
        mine->nearest = std::clamp(l.nearest, 0.0f, l.range);
        mine->range = l.range;
        mine->target = std::clamp(l.intensity, 0.0f, 3.0f);
        mine->seen = now;
        mine->set = g_set;
    }
}

bool Main(Light& light)
{
    std::lock_guard<std::mutex> lk(g_lock);
    light = g_sun;
    return g_has;
}

void Add(const Glow& glow)
{
    std::lock_guard<std::mutex> lk(g_lock);
    const auto end = [](const Glow& g) { return g.start + g.rise + g.hold + g.fade; };
    *std::min_element(std::begin(g_glows), std::end(g_glows), [&](const Glow& a, const Glow& b) { return end(a) < end(b); }) = glow;
    g_glowing.store(std::max(g_glowing.load(std::memory_order_relaxed), end(glow)), std::memory_order_relaxed);
}

int Glows(double now, float strength, inklog::SceneLight* out, int most)
{
    if (now > g_glowing.load(std::memory_order_relaxed))
        return 0;
    std::lock_guard<std::mutex> lk(g_lock);
    int n = 0;
    for (const Glow& g : g_glows) {
        const float power = PowerOf(g, now) * strength;
        if (n == most || !(power > 0.01f))
            continue;
        inklog::SceneLight& l = out[n++];
        l = {};
        std::memcpy(l.at, g.at, sizeof l.at);
        std::memcpy(l.colour, g.colour, sizeof l.colour);
        l.intensity = power;
        l.range = g.range;
        l.kind = 4;
        l.priority = 1;
    }
    return n;
}

void Player(const float* at)
{
    for (int a = 0; a < 2; a++)
        g_player[a].store(at[a], std::memory_order_relaxed);
}

Lamps Flames(double now)
{
    std::lock_guard<std::mutex> lk(g_lock);
    Move(now);
    struct Burning {
        const float *at, *colour;
        float power, nearest, range;
    };
    Burning all[std::size(g_flames) + std::size(g_glows)];
    int n = 0;
    const float player[2] = {g_player[0].load(std::memory_order_relaxed), g_player[1].load(std::memory_order_relaxed)};
    for (const Flame& f : g_flames)
        if (const float power = f.used ? f.power * Near(f.at, player) : 0.0f; power > 0.01f)
            all[n++] = {f.at, f.colour, power, f.nearest, f.range};
    if (now <= g_glowing.load(std::memory_order_relaxed))
        for (const Glow& g : g_glows)
            if (const float power = PowerOf(g, now); power > 0.01f)
                all[n++] = {g.at, g.colour, power, 0.0f, g.range};
    std::sort(all, all + n, [](const Burning& a, const Burning& b) { return a.power > b.power; });
    Lamps out{};
    for (int i = 0; i < n && out.count < int(std::size(out.lamp)); i++) {
        const Burning& b = all[i];
        // The spirit of a spring has two strong lights in one place, which would flood the room.
        const bool twin = std::any_of(all, all + i, [&](const Burning& a) { return Same(a.at, b.at, 150.0f) && Same(a.colour, b.colour, 0.02f); });
        if (twin)
            continue;
        Lamp& lamp = out.lamp[out.count++];
        std::memcpy(lamp.at, b.at, sizeof lamp.at);
        for (int c = 0; c < 3; c++)
            lamp.colour[c] = b.colour[c] * std::min(b.power, 1.0f);
        lamp.nearest = b.nearest;
        lamp.range = b.range;
    }
    return out;
}

} // namespace cg::area
