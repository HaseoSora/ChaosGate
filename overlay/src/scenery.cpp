#include "scenery.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

#include "log.h"

namespace cg::scenery {
namespace {

std::atomic<bool> g_ready{false}, g_on{false};
// A reader takes the newest finished copy.
Table g_tables[4];
std::atomic<uint32_t> g_table{0};

float Smooth(float from, float to, float v)
{
    const float t = std::clamp((v - from) / (to - from), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// One line a minute, with the commonest params to tell scenery from effects.
void Report(size_t count, uint32_t params, uint64_t ticks)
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
    Log("scenery: %llu parts, %llu vertices, %.1f ms in all, params%s", (unsigned long long)parts, (unsigned long long)vertices,
        double(spent) * 1e3 / double(hz.QuadPart), text.c_str());
    parts = vertices = spent = 0;
}

} // namespace

void Fill(const Style& style, Table& table)
{
    // Blue-grey of the same brightness as white.
    constexpr float kBlue[3] = {0.891f, 0.997f, 1.315f}, kWarm[3] = {1.06f, 1.01f, 0.90f};
    const float shade = std::clamp(style.shade, 0.0f, 1.0f) * 0.75f, lift = std::clamp(style.lift, 0.0f, 1.0f) * 0.55f,
                warm = std::clamp(style.warm, 0.0f, 1.0f);
    for (int i = 0; i < 256; i++) {
        const float light = float(i) / 128.0f, dark = 1.0f - Smooth(0.1f, 0.95f, light);
        const float up = std::min(std::pow(std::clamp(light, 0.02f, 1.0f), -lift), 3.0f);
        for (int c = 0; c < 3; c++) {
            const float cold = 1.0f + (kBlue[c] - 1.0f) * shade, sun = 1.0f + (kWarm[c] - 1.0f) * warm;
            table.rgb[i][c] = up * (sun + (cold - sun) * dark);
        }
    }
}

void Shade(const Table& table, uint8_t* vertex, size_t count)
{
    for (size_t i = 0; i < count; i++, vertex += 0x44) {
        float c[3];
        std::memcpy(c, vertex + 0x18, 12);
        const float* k = table.rgb[int(std::clamp(std::max({c[0], c[1], c[2]}), 0.0f, 255.0f))];
        for (int j = 0; j < 3; j++)
            c[j] = std::min(c[j] * k[j], 255.0f);
        std::memcpy(vertex + 0x18, c, 12);
    }
}

void Part(uint8_t* vertex, size_t count, uint32_t params)
{
    // Frame copies and water draw the finished picture again.
    if (!g_on.load(std::memory_order_relaxed) || params & (1u << 22 | 1u << 23))
        return;
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    Shade(g_tables[g_table.load(std::memory_order_acquire)], vertex, count);
    QueryPerformanceCounter(&end);
    Report(count, params, uint64_t(end.QuadPart - start.QuadPart));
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
    return 1;
}
