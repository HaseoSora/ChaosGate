#include "spell.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <iterator>

#include "area.h"
#include "codewrite.h"
#include "inklog.h"
#include "log.h"
#include "memory.h"
#include "scenery.h"

namespace cg::spell {
namespace {

constexpr uint32_t kEventsRva = 0x22B150;
constexpr const char* kEventsSig = "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 98 05 00 00 48 8D AC 24 80 00 00 00 66 0F 7F BD 00 05 00 00";
constexpr size_t kMoved = 5, kEvent = 0x110;

struct Events {
    size_t capacity;
    const uint8_t* data;
    size_t size;
};
using Play = void* (*)(void*, void*, const Events*);
Play g_play;

// The client's numbers for its events, with the places of the position and the skill in each. Offsets are bytes.
enum : uint32_t { kCast = 0x26, kBless = 0x2C, kHeal = 0x2E, kCure = 0x30, kBlast = 0x35, kEruption = 0x36, kShards = 0x38, kEarthRing = 0x3A, kFireRing = 0x3C, kRing = 0x3E, kWaterRing = 0x40, kIce = 0x42, kDome = 0x47 };
// Each spell comes as a small one with an odd number and a large one with the next.
enum Size : uint8_t { kAny, kSmall, kLarge };
struct Look {
    uint32_t kind;
    uint8_t at, skill;
    float up, range, strength, delay, rise, hold, fade;  // seconds from the event, matched to what the effect draws
    Size size;
    uint16_t first, last;  // skills, 0 for all
};
constexpr Look kLooks[] = {
    {kBless, 0x30, 0x40, 80, 600, 0.55f, 0.5f, 0.3f, 1.6f, 0.9f},
    {kHeal, 0x28, 0x3A, 130, 650, 1.10f, 0.5f, 0.4f, 2.1f, 0.7f},
    {kCure, 0x20, 0x30, 140, 700, 1.00f, 1.8f, 0.3f, 4.2f, 0.8f},
    {kBlast, 0x08, 0x30, 110, 700, 1.00f, 0.2f, 0.2f, 1.5f, 0.8f},
    {kEruption, 0x08, 0x20, 120, 1400, 1.00f, 2.6f, 2.0f, 3.4f, 1.4f},
    {kShards, 0x08, 0x2C, 120, 900, 0.60f, 3.3f, 0.5f, 2.0f, 0.8f, kSmall},
    {kShards, 0x08, 0x2C, 120, 1200, 1.00f, 3.3f, 0.6f, 3.6f, 1.2f, kLarge},
    {kEarthRing, 0x18, 0x38, 120, 1400, 1.00f, 0.4f, 0.7f, 5.8f, 2.0f},
    {kFireRing, 0x18, 0x38, 120, 1400, 1.00f, 0.4f, 0.7f, 6.4f, 1.8f},
    {kRing, 0x20, 0x4C, 120, 1400, 1.00f, 0.4f, 0.7f, 6.4f, 1.8f},
    {kWaterRing, 0x18, 0x38, 120, 1400, 1.00f, 0.4f, 0.7f, 5.8f, 2.0f, kLarge},
    {kIce, 0x18, 0x38, 160, 1400, 1.20f, 2.0f, 0.2f, 0.4f, 1.6f, kLarge},
    {kDome, 0x08, 0x60, 120, 1200, 1.10f, 0.3f, 0.3f, 2.2f, 1.6f, kAny, 193, 256},
    {kDome, 0x08, 0x60, 120, 1400, 1.10f, 2.4f, 1.0f, 3.0f, 1.6f, kAny, 257, 272},
};
struct Colour {
    float c[3];
    area::Burn burn;
};
constexpr Colour kElements[] = {
    {{1.00f, 0.78f, 0.35f}, area::Burn::kEven},  // earth
    {{0.30f, 0.52f, 1.00f}, area::Burn::kRipple},  // water
    {{1.00f, 0.45f, 0.14f}, area::Burn::kFlame},  // fire
    {{0.40f, 1.00f, 0.40f}, area::Burn::kEven},  // wood
    {{0.92f, 1.00f, 0.42f}, area::Burn::kFlash},  // thunder
};
constexpr uint32_t kFirstElement = 193, kPerElement = 16;

const Colour* ColourOf(uint32_t kind, uint32_t skill)
{
    static constexpr Colour kWhite = {{0.85f, 0.92f, 1.00f}}, kBlue = {{0.25f, 0.50f, 1.00f}, area::Burn::kRipple}, kGreen = {{0.35f, 1.00f, 0.55f}};
    if (kind == kBless)
        return &kWhite;
    if (kind == kHeal)
        return &kBlue;
    if (kind == kCure)
        return &kGreen;
    // Of the dark spells only the ring gives light.
    static constexpr Colour kViolet = {{0.72f, 0.35f, 1.00f}, area::Burn::kFlame};
    if (kind == kRing && skill > 272)
        return &kViolet;
    const uint32_t element = (skill - kFirstElement) / kPerElement;
    return skill >= kFirstElement && element < std::size(kElements) ? &kElements[element] : nullptr;
}

void Light(const uint8_t* e)
{
    uint32_t kind;
    std::memcpy(&kind, e, 4);
    for (const Look& look : kLooks) {
        if (look.kind != kind)
            continue;
        uint16_t skill;
        std::memcpy(&skill, e + look.skill, 2);
        // A blast has four stages, only the third is seen. The large kinds send one event for each shot.
        if (kind == kBlast ? e[look.skill + 2] != 3 : kind > kEruption && e[look.skill + 2] != 0)
            return;
        if ((look.size != kAny && (skill % 2 == 0) != (look.size == kLarge)) || (look.last && (skill < look.first || skill > look.last)))
            continue;
        const Colour* colour = ColourOf(kind, skill);
        if (!colour)
            return;
        LARGE_INTEGER now, hz;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&hz);
        area::Glow glow{};
        std::memcpy(glow.at, e + look.at, sizeof glow.at);
        glow.at[2] += look.up;
        for (int c = 0; c < 3; c++)
            glow.colour[c] = colour->c[c] * look.strength;
        glow.range = look.range;
        glow.start = double(now.QuadPart) / double(hz.QuadPart) + look.delay;
        glow.rise = look.rise, glow.hold = look.hold, glow.fade = look.fade;
        glow.burn = colour->burn;
        area::Add(glow);
        if (inklog::On())
            inklog::Line("spell light: event %02X, skill %u, at %.0f %.0f %.0f", kind, skill, glow.at[0], glow.at[1], glow.at[2]);
        return;
    }
    if (!inklog::On() || kind == kCast || (kind == kDome || kind == kIce || kind == kWaterRing))
        return;
    char hex[0x50 * 2 + 0x50 / 4 + 1], *p = hex;
    for (int i = 4; i < 0x50; i++)
        p += snprintf(p, 4, i % 4 ? "%02x" : " %02x", e[i]);
    inklog::Line("spell event without a light: %02X%s", kind, hex);
}

void* Played(void* out, void* scene, const Events* events)
{
    if (scenery::On() && events)
        for (size_t i = 0; i < events->size; i++)
            Light(events->data + i * kEvent);
    return g_play(out, scene, events);
}

} // namespace

void Install(uint64_t image)
{
    const uint64_t at = memory::ResolveNear("cg.spell.events", kEventsSig, kEventsRva);
    if (!at) {
        Log("spell: off, the event code is not one it knows");
        return;
    }
    uint8_t jump[14] = {0xFF, 0x25, 0, 0, 0, 0}, start[kMoved + 5];
    const uint64_t target = uint64_t(&Played);
    std::memcpy(jump + 6, &target, 8);
    const auto cave = [](const char* key, const uint8_t* code, uint32_t size, uint64_t to) {
        return to && codewrite::CaveWrite(key, to, 16, code, size) == codewrite::kDone;
    };
    // A cave is the next free one only until another is written.
    const uint64_t to = codewrite::CaveAt("spell.events", 16, 0);
    bool done = cave("spell.events", jump, sizeof jump, to);
    const uint64_t moved = done ? codewrite::CaveAt("spell.events.start", 16, 0) : 0;
    std::memcpy(start, reinterpret_cast<const void*>(at), kMoved);
    start[kMoved] = 0xE9;
    const int32_t back = int32_t(int64_t(at - (moved + 5)));
    std::memcpy(start + kMoved + 1, &back, 4);
    if (!cave("spell.events.start", start, sizeof start, moved)) {
        Log("spell: off, no code cave");
        return;
    }
    g_play = reinterpret_cast<Play>(moved);
    uint8_t edit[kMoved] = {0xE9};
    const int32_t rel = int32_t(int64_t(to - (at + 5)));
    std::memcpy(edit + 1, &rel, 4);
    done = codewrite::Swap(at, kMoved, start, edit, 0) == codewrite::kDone;
    Log(done ? "spell: spell lights ready" : "spell: off, the event code could not be written");
}

} // namespace cg::spell
