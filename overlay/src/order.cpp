#include "order.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

#include "codewrite.h"
#include "log.h"
#include "memory.h"
#include "safemem.h"
#include "scenery.h"

namespace cg::order {
namespace {

constexpr uint32_t kDrawsRva = 0xB0DCD0;
constexpr const char* kDrawsSig = "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 78 0A 00 00 48 8D AC 24 80 00 00 00 66 0F 29 BD E0 09 00 00";
constexpr uint32_t kMoved = 5;

// One draw of the client. A part with soft edges has two in a row, with the same indices.
struct Entry {
    uint8_t texture[0x30];
    uint32_t first, count;
    uint8_t vertex[4], topology, colourOnly, depthWrite, blend[5], depthTest, rest[3];
};
static_assert(sizeof(Entry) == 0x48 && offsetof(Entry, first) == 0x30 && offsetof(Entry, depthWrite) == 0x3E);
constexpr uint8_t kAdd = 2;
constexpr size_t kMostAhead = 2048;

// The lists of a frame lie one after another in memory. clear is 1 for the first.
using Draws = void (*)(void*, void*, void*, uint64_t, const Entry*, size_t, const int*, uint64_t);
Draws g_draws;
std::atomic<uint32_t> g_upper{0}, g_floor{0};

bool Light(const Entry& e) { return !e.depthWrite && e.blend[1] == kAdd; }

// The layers of the clouds follow each other.
struct Clouds {
    uint32_t upper = g_upper.load(std::memory_order_relaxed), floor = g_floor.load(std::memory_order_relaxed);
    uint32_t last[4] = {};

    size_t Size() const { return upper ? 4 : 2; }
    // Takes the entries one by one. True at the last one of the clouds.
    bool End(const Entry& e)
    {
        std::memmove(last, last + 1, sizeof last - sizeof *last);
        last[3] = e.count;
        const auto two = [&](int at, uint32_t count) { return last[at] == count && last[at + 1] == count; };
        return upper ? (two(0, upper) && two(2, floor)) || (two(0, floor) && two(2, upper)) : two(2, floor);
    }
};

// The clouds in a later list of this frame, or null. Indices run on from list to list.
const Entry* Ahead(const Entry* from)
{
    Clouds clouds;
    Entry last = from[-1], e;
    for (size_t i = 0; i < kMostAhead; i++, last = e) {
        if (!safemem::Copy(&e, from + i, sizeof e) || (e.first != last.first + last.count && (e.first != last.first || e.count != last.count)))
            return nullptr;
        if (clouds.End(e))
            return i + 1 >= clouds.Size() ? from + i + 1 - clouds.Size() : nullptr;
    }
    return nullptr;
}

// Draws the clouds before the first light that comes before them.
void Drawn(void* renderer, void* encoder, void* targets, uint64_t scale, const Entry* entries, size_t count, const int* clear, uint64_t depth)
{
    thread_local std::vector<Entry> list;
    thread_local const Entry *early, *next;
    const bool map = clear && *clear == 1;
    if (map || entries != next)
        early = nullptr;
    const Entry* const end = next = entries + count;
    const auto draw = [&](const Entry* e, size_t n) { g_draws(renderer, encoder, targets, scale, e, n, clear, depth); };
    if (!g_floor.load(std::memory_order_relaxed) || !scenery::On())
        return draw(entries, count);
    Clouds clouds;
    const size_t size = clouds.Size();
    const auto add = [&](const Entry* from, const Entry* to) { list.insert(list.end(), from, to); };
    list.clear();
    if (early) {
        if (early < entries || early + size > end)
            return draw(entries, count);
        add(entries, early);
        add(early + size, end);
        early = nullptr;
        return draw(list.data(), list.size());
    }
    const Entry* light = std::find_if(entries, end, Light);
    if (light == end)
        return draw(entries, count);
    const Entry* at = nullptr;
    for (const Entry* e = entries; e != end && !at; e++)
        if (clouds.End(*e))
            at = e + 1 - size;
    const bool here = at != nullptr;
    // Rocks of the map stand in the clouds and have to be drawn before them.
    if (map)
        for (light = here ? at : end; light != entries && Light(light[-1]);)
            light--;
    if (light == end || (here && light >= at) || (!here && !(at = Ahead(end))))
        return draw(entries, count);
    add(entries, light);
    add(at, at + size);
    add(light, here ? at : end);
    if (here)
        add(at + size, end);
    else
        early = at;
    draw(list.data(), list.size());
}

} // namespace

void Made(Cloud layer, size_t indices)
{
    (layer == Cloud::kFloor ? g_floor : g_upper).store(uint32_t(indices), std::memory_order_relaxed);
}

void Install()
{
    const uint64_t at = memory::ResolveNear("cg.order.draws", kDrawsSig, kDrawsRva);
    if (!at) {
        Log("order: off, the draw code is not one it knows");
        return;
    }
    uint8_t jump[14] = {0xFF, 0x25, 0, 0, 0, 0}, start[kMoved + 5];
    const uint64_t target = uint64_t(&Drawn);
    std::memcpy(jump + 6, &target, 8);
    const auto cave = [](const char* key, const uint8_t* code, uint32_t size, uint64_t to) {
        return to && codewrite::CaveWrite(key, to, 16, code, size) == codewrite::kDone;
    };
    // A cave is the next free one only until another is written.
    const uint64_t to = codewrite::CaveAt("order.draws", 16, 0);
    bool done = cave("order.draws", jump, sizeof jump, to);
    const uint64_t moved = done ? codewrite::CaveAt("order.draws.start", 16, 0) : 0;
    std::memcpy(start, reinterpret_cast<const void*>(at), kMoved);
    start[kMoved] = 0xE9;
    const int32_t back = int32_t(int64_t(at - (moved + 5)));
    std::memcpy(start + kMoved + 1, &back, 4);
    if (!cave("order.draws.start", start, sizeof start, moved)) {
        Log("order: off, no code cave");
        return;
    }
    g_draws = reinterpret_cast<Draws>(moved);
    uint8_t edit[kMoved] = {0xE9};
    const int32_t rel = int32_t(int64_t(to - (at + 5)));
    std::memcpy(edit + 1, &rel, 4);
    done = codewrite::Swap(at, kMoved, start, edit, 0) == codewrite::kDone;
    Log(done ? "order: draw order ready" : "order: off, the draw code could not be written");
}

} // namespace cg::order
