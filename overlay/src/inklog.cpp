#include "inklog.h"
#include "place.h"

#include <windows.h>
#include <share.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "log.h"

namespace cg::inklog {

std::atomic<bool> g_on{false};

namespace {

constexpr long long kMost = 20LL * 1024 * 1024;
constexpr size_t kKeep = 5;

std::mutex g_file, g_state;
FILE* g_log = nullptr;
long long g_bytes = 0;
uint64_t g_flushed = 0;

void Prune(const std::wstring& dir)
{
    std::vector<std::pair<uint64_t, std::wstring>> logs;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW((dir + L"\\inkwell-*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do
        logs.emplace_back(uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32 | fd.ftLastWriteTime.dwLowDateTime, fd.cFileName);
    while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(logs.rbegin(), logs.rend());
    for (size_t i = kKeep - 1; i < logs.size(); i++)
        DeleteFileW((dir + L"\\" + logs[i].second).c_str());
}

bool Open()
{
    if (g_log)
        return true;
    const std::wstring dir = HomeDir() + L"\\logs";
    CreateDirectoryW(dir.c_str(), nullptr);
    Prune(dir);
    g_log = _wfsopen((dir + L"\\inkwell-" + std::to_wstring(GetCurrentProcessId()) + L".log").c_str(), L"a", _SH_DENYNO);
    return g_log != nullptr;
}

struct Built_ {
    uint8_t block[0x54];
    SceneLight lights[6];
    size_t count;
    float at[3], dir[3];
};
Built_ g_built[512];
size_t g_next = 0;

// What the nearest character went through since the last line.
struct Window {
    uint64_t start = 0;
    Head head{};
    Built_ built{};
    float low[3], high[3], turned = 0;
    int frames = 0, swaps = 0;
} g_window;
Built_ g_last{};
int g_brightest = 0;
size_t g_vertices = 0;
int g_sun = -999;
uint64_t g_sceneryAt = 0, g_shadowAt = 0;

uint64_t g_quiet = 0;

// Ten lines a second while something moves, one while nothing does.
void Close(const Window& w)
{
    const Head& h = w.head;
    bool moved = w.turned > 2.0f || w.swaps > 0;
    for (int i = 0; i < 3; i++)
        moved |= w.high[i] - w.low[i] > 0.05f;
    if (!moved && w.start - g_quiet < 1000)
        return;
    g_quiet = w.start;
    if (w.turned > 10.0f)
        Line("JUMP: the shading turned %.0f degrees in one frame", w.turned);
    Line("character %.0f away, mesh %p (%zu points), %d frames: light from %s (%.2f %.2f %.2f), turned %.0f deg, brightest swapped %d times, "
         "slots %.2f-%.2f %.2f-%.2f %.2f-%.2f, ambient %.2f %.2f %.2f, lit %06X",
         h.distance, h.mesh, h.vertices, w.frames, h.sun ? "main light" : "blend", w.built.dir[0], w.built.dir[1], w.built.dir[2], w.turned, w.swaps,
         w.low[0], w.high[0], w.low[1], w.high[1], w.low[2], w.high[2], h.ambient[0], h.ambient[1], h.ambient[2],
         (h.lit & 0xFF) << 16 | (h.lit & 0xFF00) | (h.lit >> 16 & 0xFF));
    const Built_& b = w.built;
    for (size_t i = 0; i < std::min(b.count, std::size(b.lights)); i++) {
        const SceneLight& l = b.lights[i];
        const float d[3] = {l.at[0] - b.at[0], l.at[1] - b.at[1], l.at[2] - b.at[2]};
        Line("  light %zu of %zu: kind %u, priority %d, strength %.3f, colour %.2f %.2f %.2f, direction %.2f %.2f %.2f, %.0f away, "
                 "reach %.0f to %.0f, near %.0f, range %.0f", i + 1, b.count, l.kind, l.priority, l.intensity, l.colour[0], l.colour[1],
                 l.colour[2], l.dir[0], l.dir[1], l.dir[2], std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), l.inner, l.outer,
                 l.nearest, l.range);
    }
}

} // namespace

void Line(const char* fmt, ...)
{
    if (!On())
        return;
    char text[640];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard<std::mutex> lk(g_file);
    if (g_bytes >= kMost || !Open())
        return;
    const int n = fprintf(g_log, "%02u:%02u:%02u.%03u %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, text);
    g_bytes += std::max(n, 0);
    const uint64_t now = GetTickCount64();
    if (now - g_flushed > 500 || g_bytes >= kMost) {
        fflush(g_log);
        g_flushed = now;
    }
}

void Built(const void* block, const SceneLight* lights, size_t count, const float* m)
{
    std::lock_guard<std::mutex> lk(g_state);
    Built_& b = g_built[g_next++ % std::size(g_built)];
    std::memcpy(b.block, block, sizeof b.block);
    b.count = count;
    std::memcpy(b.lights, lights, std::min(count, std::size(b.lights)) * sizeof(SceneLight));
    std::memcpy(b.at, m + 12, sizeof b.at);
    float dir[3];
    std::memcpy(dir, block, sizeof dir);
    float length = 0.0f;
    for (int c = 0; c < 3; c++) {
        b.dir[c] = m[c] * dir[0] + m[4 + c] * dir[1] + m[8 + c] * dir[2];
        length += b.dir[c] * b.dir[c];
    }
    length = std::max(std::sqrt(length), 1e-6f);
    for (float& c : b.dir)
        c /= length;
}

void Shaded(const Head& h, const void* block)
{
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_state);
    Window& w = g_window;
    if (w.frames && now - w.start >= 100) {
        Close(w);
        w.frames = 0;
    }
    const Built_* found = nullptr;
    for (size_t i = 1; i <= std::size(g_built) && !found; i++) {
        const Built_& b = g_built[(g_next - i) % std::size(g_built)];
        if (b.count && std::memcmp(b.block, block, sizeof b.block) == 0)
            found = &b;
    }
    if (!found)
        return;
    // Characters can share a mesh, so the place tells them apart.
    const auto same = [&](const Built_& o) {
        float d = 0.0f;
        for (int c = 0; c < 3; c++)
            d += (o.at[c] - found->at[c]) * (o.at[c] - found->at[c]);
        return d < 80.0f * 80.0f;
    };
    // A nearer character takes over the line.
    if (w.frames && !same(w.built) && h.distance >= w.head.distance)
        return;
    if (!w.frames || !same(w.built)) {
        w = {};
        w.start = now;
        for (int i = 0; i < 3; i++)
            w.low[i] = w.high[i] = h.slots[i];
    }
    if (g_last.count && same(g_last)) {
        const float c = g_last.dir[0] * found->dir[0] + g_last.dir[1] * found->dir[1] + g_last.dir[2] * found->dir[2];
        w.turned = std::max(w.turned, std::acos(std::clamp(c, -1.0f, 1.0f)) * 57.29578f);
        w.swaps += g_brightest != h.brightest;
    }
    for (int i = 0; i < 3; i++) {
        w.low[i] = std::min(w.low[i], h.slots[i]);
        w.high[i] = std::max(w.high[i], h.slots[i]);
    }
    w.frames++;
    w.head = h;
    w.built = g_last = *found;
    g_brightest = h.brightest;
}

void Scenery(const MapPart& p)
{
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_state);
    static size_t parts, lit;
    g_vertices += p.vertices;
    parts++;
    lit += p.reached > 0;
    const int state = p.sun * 8 + p.field * 4 + p.indoors * 2 + p.placed;
    if (state == g_sun ? now - g_sceneryAt < 2000 : now - g_sceneryAt < 200)
        return;
    char camera[24];
    if (p.camera == place::kFromModels)
        std::snprintf(camera, sizeof camera, "from the models");
    else
        std::snprintf(camera, sizeof camera, p.camera < 0 ? "not known" : "%d back", p.camera);
    Line("scenery: %s, sun from %d degrees (%s), %d flames, %zu of %zu parts lit by them, %zu points, camera %s, %.0f%% of models agree, nearest off by %.4f",
         p.field ? "field" : p.indoors ? "dungeon" : "outside", p.sun, p.sun < 0 ? "none" : p.placed ? "the area's light" : "painted light", p.burning, lit, parts,
         g_vertices, camera, p.agreed * 100.0f, p.off);
    g_sun = state;
    g_sceneryAt = now;
    g_vertices = parts = lit = 0;
}

void Shadow(size_t groups, uint32_t opacity, uint32_t fog, uint32_t width, uint32_t height)
{
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_state);
    static uint32_t passes = 0;
    passes++;
    if (now - g_shadowAt < 1000)
        return;
    Line("ground shadows: %zu groups, opacity %u, fog %03X, mask %ux%u, %u passes in %llu ms", groups, opacity, fog, width, height, passes,
         (unsigned long long)(now - g_shadowAt));
    passes = 0;
    g_shadowAt = now;
}

} // namespace cg::inklog

// 0 off, 1 on, 2 writes a mark into the log.
extern "C" int CgInkLog(int command)
{
    using namespace cg::inklog;
    if (command == 2) {
        Line("---------------- MARK ----------------");
        return On();
    }
    if (g_on.exchange(command == 1) != (command == 1) && command == 1)
        Line("log on");
    return 1;
}
