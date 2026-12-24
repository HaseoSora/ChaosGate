#include "area.h"

#include <algorithm>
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

Lamps Flames(double now)
{
    std::lock_guard<std::mutex> lk(g_lock);
    Move(now);
    const Flame* order[std::size(g_flames)];
    int n = 0;
    for (const Flame& f : g_flames)
        if (f.used && f.power > 0.01f)
            order[n++] = &f;
    Lamps out{};
    out.count = std::min(n, int(std::size(out.lamp)));
    std::partial_sort(order, order + out.count, order + n, [](const Flame* a, const Flame* b) { return a->power > b->power; });
    for (int i = 0; i < out.count; i++) {
        const Flame& f = *order[i];
        std::memcpy(out.lamp[i].at, f.at, sizeof f.at);
        for (int c = 0; c < 3; c++)
            out.lamp[i].colour[c] = f.colour[c] * f.power;
        out.lamp[i].nearest = f.nearest;
        out.lamp[i].range = f.range;
    }
    return out;
}

} // namespace cg::area
