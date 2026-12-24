#include "place.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>

namespace cg::place {
namespace {

// The client's fixed projection at 0x143959300: 45 degrees, view depth in w. It is centred on 2048, and every draw then
// takes 1792 and 1824 off, so the middle of the 512x448 picture is at 256 and 224.
constexpr float kX = 618.0386719f, kY = 721.0451050f, kMiddleX = 2048.0f - 1792.0f, kMiddleY = 2048.0f - 1824.0f;
constexpr int kAges = 8;

struct View {
    float m[16];
};
// Readers stay within the last few of these, so a slot is never rewritten under them.
View g_views[32];
std::atomic<uint32_t> g_newest{0};
std::atomic<int> g_age{-1};
std::atomic<float> g_agreed{0.0f};

struct Known {
    uint64_t key;
    float world[12];
};
std::mutex g_lock;
Known g_known[512];
uint32_t g_match[kAges], g_square, g_total;
uint64_t g_next, g_proven, g_solvedAt;
float g_nearest = 1e9f;
std::atomic<float> g_off{0.0f};
// Cameras worked out from the models themselves, for when none of the built ones fits.
View g_solved[32];
std::atomic<uint32_t> g_newestSolved{0};

uint64_t Key(const void* block)
{
    uint64_t h = 0xCBF29CE484222325;
    for (int i = 0; i < 0x54; i += 4) {
        uint32_t v;
        std::memcpy(&v, static_cast<const uint8_t*>(block) + i, 4);
        h = (h ^ v) * 0x100000001B3;
    }
    return h | 1;
}

void ToView(const float* clip, float* view)
{
    for (int r = 0; r < 4; r++)
        Unproject(clip + r * 4, view + r * 3);
}

bool Inverse(const float* m, float* o)
{
    const float a = m[4] * m[8] - m[5] * m[7], b = m[5] * m[6] - m[3] * m[8], c = m[3] * m[7] - m[4] * m[6];
    const float d = m[0] * a + m[1] * b + m[2] * c;
    if (!(std::fabs(d) > 1e-9f))
        return false;
    const float i[9] = {a, m[2] * m[7] - m[1] * m[8], m[1] * m[5] - m[2] * m[4], b, m[0] * m[8] - m[2] * m[6], m[2] * m[3] - m[0] * m[5],
                        c, m[1] * m[6] - m[0] * m[7], m[0] * m[4] - m[1] * m[3]};
    for (int k = 0; k < 9; k++)
        o[k] = i[k] / d;
    return true;
}

} // namespace

void Unproject(const float* screen, float* seen)
{
    seen[0] = (screen[0] - kMiddleX * screen[3]) * (1.0f / kX);
    seen[1] = (screen[1] - kMiddleY * screen[3]) * (1.0f / kY);
    seen[2] = screen[3];
}

void Camera(const float* view)
{
    const uint32_t n = g_newest.load(std::memory_order_relaxed);
    if (std::memcmp(g_views[n % 32].m, view, sizeof(View)) == 0)
        return;
    std::memcpy(g_views[(n + 1) % 32].m, view, sizeof(View));
    g_newest.store(n + 1, std::memory_order_release);
}

void Model(const void* block, const float* world)
{
    const uint64_t key = Key(block);
    std::lock_guard<std::mutex> lk(g_lock);
    Known& k = g_known[(key >> 20) % std::size(g_known)];
    k.key = key;
    for (int r = 0; r < 4; r++)
        std::memcpy(k.world + r * 3, world + r * 4, 12);
}

void Check(const void* block, const float* clip)
{
    const uint64_t key = Key(block);
    float world[12];
    {
        std::lock_guard<std::mutex> lk(g_lock);
        const Known& k = g_known[(key >> 20) % std::size(g_known)];
        if (k.key != key)
            return;
        std::memcpy(world, k.world, sizeof world);
    }
    // The camera this model was drawn with, from its place in the world and on the screen.
    float inverse[9], seen[12], camera[12];
    if (!Inverse(world, inverse))
        return;
    ToView(clip, seen);
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            camera[r * 3 + c] = inverse[r * 3] * seen[c] + inverse[r * 3 + 1] * seen[3 + c] + inverse[r * 3 + 2] * seen[6 + c];
    for (int c = 0; c < 3; c++)
        camera[9 + c] = seen[9 + c] - (world[9] * camera[c] + world[10] * camera[3 + c] + world[11] * camera[6 + c]);
    const uint32_t newest = g_newest.load(std::memory_order_acquire);
    // Far from the origin a small error in the axes moves the position a lot, so compare where the model itself lands.
    bool match[kAges] = {};
    float nearest = 1e9f;
    for (int a = 0; a < kAges; a++) {
        const float* v = g_views[(newest - uint32_t(a)) % 32].m;
        float turn = 0.0f, move = 0.0f;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++)
                turn += std::fabs(camera[r * 3 + c] - v[r * 4 + c]);
        for (int c = 0; c < 3; c++)
            move += std::fabs(world[9] * v[c] + world[10] * v[4 + c] + world[11] * v[8 + c] + v[12 + c] - seen[9 + c]);
        // Sums, because a broken number would drop out of a maximum.
        match[a] = turn < 0.01f && move < 4.0f;
        if (turn + move * 0.0025f < nearest)
            nearest = turn + move * 0.0025f;
    }
    // A real camera has square axes of length 1, which no wrong sum gives by chance.
    float skew = 0.0f;
    for (int r = 0; r < 3; r++)
        for (int q = 0; q < 3; q++) {
            float dot = 0.0f;
            for (int c = 0; c < 3; c++)
                dot += camera[r * 3 + c] * camera[q * 3 + c];
            skew += std::fabs(dot - (r == q ? 1.0f : 0.0f));
        }
    const bool square = skew < 0.02f;
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_lock);
    g_total++;
    g_square += square;
    g_nearest = std::min(g_nearest, nearest);
    if (square) {
        // Portraits in menus have a camera of their own; the one in use only moves in small steps.
        const uint32_t n = g_newestSolved.load(std::memory_order_relaxed);
        const float* last = g_solved[n % 32].m;
        float turn = 0.0f, move = 0.0f;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++)
                turn += std::fabs(camera[r * 3 + c] - last[r * 4 + c]);
        for (int c = 0; c < 3; c++)
            move += std::fabs(world[9] * last[c] + world[10] * last[4 + c] + world[11] * last[8 + c] + last[12 + c] - seen[9 + c]);
        if ((turn < 0.6f && move < 600.0f) || now - g_solvedAt > 150) {
            View& v = g_solved[(n + 1) % 32];
            for (int r = 0; r < 4; r++) {
                std::memcpy(v.m + r * 4, camera + r * 3, 12);
                v.m[r * 4 + 3] = r == 3 ? 1.0f : 0.0f;
            }
            g_newestSolved.store(n + 1, std::memory_order_release);
            g_solvedAt = now;
        }
    }
    for (int a = 0; a < kAges; a++)
        g_match[a] += match[a];
    if (now < g_next)
        return;
    g_next = now + 250;
    int best = 0;
    for (int a = 1; a < kAges; a++)
        if (g_match[a] > g_match[best])
            best = a;
    const float agreed = float(g_match[best]) / float(g_total);
    // A still camera fits every age, so an age in use stays until another one fits better.
    const int age = g_age.load(std::memory_order_relaxed);
    if (age >= 0 && age < kAges && g_match[age] == g_match[best])
        best = age;
    if (g_total >= 4) {
        const float fits = float(g_square) / float(g_total);
        const bool built = agreed >= 0.6f;
        g_agreed.store(built ? agreed : fits, std::memory_order_relaxed);
        g_off.store(g_nearest, std::memory_order_relaxed);
        if (built || fits >= 0.6f) {
            g_age.store(built ? best : kFromModels, std::memory_order_relaxed);
            g_proven = now;
        } else if (now - g_proven > 1000) {
            g_age.store(-1, std::memory_order_relaxed);
        }
    }
    std::fill(std::begin(g_match), std::end(g_match), 0u);
    g_total = g_square = 0;
    g_nearest = 1e9f;
}

bool Find(const float* clip, Spot& s)
{
    const int age = g_age.load(std::memory_order_relaxed);
    if (age < 0)
        return false;
    const float* v = age == kFromModels ? g_solved[g_newestSolved.load(std::memory_order_acquire) % 32].m
                                        : g_views[(g_newest.load(std::memory_order_acquire) - uint32_t(age)) % 32].m;
    for (int r = 0; r < 4; r++)
        std::memcpy(s.camera + r * 3, v + r * 4, 12);
    ToView(clip, s.seen);
    // The camera only turns and moves, so its axes undo it.
    for (int r = 0; r < 4; r++) {
        float p[3];
        for (int c = 0; c < 3; c++)
            p[c] = s.seen[r * 3 + c] - (r == 3 ? s.camera[9 + c] : 0.0f);
        for (int c = 0; c < 3; c++)
            s.world[r * 3 + c] = p[0] * s.camera[c * 3] + p[1] * s.camera[c * 3 + 1] + p[2] * s.camera[c * 3 + 2];
    }
    return true;
}

State Now() { return {g_age.load(std::memory_order_relaxed), g_agreed.load(std::memory_order_relaxed), g_off.load(std::memory_order_relaxed)}; }

} // namespace cg::place
