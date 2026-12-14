#include "crt.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "log.h"
#include "memory.h"

namespace cg::crt {
namespace {

// Client 0.1.758a. The mirror copies the saved settings into App; the presentation reads them renderer-relative.
constexpr const char* kMirrorSig =
    "83 BE ?? ?? ?? ?? FE 0F 84 ?? ?? ?? ?? 0F 28 44 24 ?? 0F 28 4C 24 ?? 0F 28 94 24 ?? ?? ?? ?? 0F 28 9C 24 ?? ?? ?? ?? "
    "0F 11 9E ?? ?? ?? ?? 0F 11 96 ?? ?? ?? ?? 0F 11 8E ?? ?? ?? ?? 0F 11 86 ?? ?? ?? ?? 89 9E ?? ?? ?? ?? 89 AE ?? ?? ?? ?? "
    "F3 0F 11 B6 ?? ?? ?? ?? F3 44 0F 11 96 ?? ?? ?? ?? 44 0F 13 86 ?? ?? ?? ?? F3 0F 11 BE ?? ?? ?? ?? "
    "F3 44 0F 11 8E ?? ?? ?? ?? 44 88 AE ?? ?? ?? ?? 44 88 BE ?? ?? ?? ?? 44 88 A6 ?? ?? ?? ?? 40 88 BE ?? ?? ?? ?? "
    "44 89 B6 ?? ?? ?? ??";
constexpr const char* kPresentReadsSig =
    "F3 41 0F 10 B8 ?? ?? ?? ?? 4D 8B A8 ?? ?? ?? ?? F2 45 0F 10 90 ?? ?? ?? ?? F3 41 0F 10 80 ?? ?? ?? ?? "
    "F3 0F 11 85 ?? ?? ?? ?? 66 45 0F 6E 88 ?? ?? ?? ?? 41 0F B6 80 ?? ?? ?? ?? 88 85 ?? ?? ?? ?? "
    "41 0F B6 B8 ?? ?? ?? ?? 41 0F B7 80 ?? ?? ?? ?? 89 85 ?? ?? ?? ?? 45 0F B6 B0 ?? ?? ?? ?? 41 0F B7 80 ?? ?? ?? ??";
// lea r15,[rsi+R] in the dispatcher, right before the presentation call.
constexpr const char* kRbaseSig = "4C 8D BE ?? ?? ?? ?? 48 89 85 ?? ?? ?? ?? F3 0F 5E 05 ?? ?? ?? ?? 0F B6 8E ?? ?? ?? ??";

constexpr uint32_t kAppProbe = 0x2400;
constexpr uint32_t kNoRenderer = 0xFFFFFFFE;
// Renderer-relative ShaderControls; the 14 controls start 8 bytes in.
constexpr uint32_t kControlsInRenderer = 0x298;
constexpr uint32_t kControlsSkip = 8;
constexpr uint32_t kMaxSpan = 0x100;

struct Offsets {
    uint32_t renderer, controls, gainSat, thickness, flags;
    uint32_t lo, span;
};

enum : uint8_t { kIdle, kReady, kGone };

SRWLOCK g_lock = SRWLOCK_INIT;
State g_state{};
uint8_t g_phase = kIdle;
Offsets g_off{};
bool g_loggedValues = false, g_loggedFirst = false, g_loggedFilter = false;
// Settings last logged and when; changes are logged at most once a second, the latest one once the second has passed.
uint8_t g_logged[4] = {};
ULONGLONG g_loggedAt = 0;
char g_why[96] = "not read yet";

#ifdef CG_TEST
// CHAOSGATE_TEST_CRT="kind thickness gain saturation aspect" stands in for the client.
bool g_forced = false;
State g_forcedState{};

void ReadForced()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    char v[96] = "";
    if (!GetEnvironmentVariableA("CHAOSGATE_TEST_CRT", v, sizeof(v)))
        return;
    unsigned kind = 1, aspect = 1;
    float t = 0.35f, g = 1.0f, s = 1.0f;
    sscanf(v, "%u %f %f %f %u", &kind, &t, &g, &s, &aspect);
    State& f = g_forcedState;
    f.available = 1;
    f.kind = (uint8_t)(kind <= 3 ? kind : 1);
    f.aspect = (uint8_t)(aspect <= 2 ? aspect : 1);
    f.thickness = t;
    f.gain = g;
    f.saturation = s;
    const float defaults[kControls] = {1, 0.3f, 0.075f, 3, 0.5f, 0.5f, 0.02f, 0, 0, 1.5f, 2, 0, 2.5f, 3};
    memcpy(f.controls, defaults, sizeof(defaults));
    g_forced = true;
    Log("crt: test state kind %u thickness %.3f gain %.3f saturation %.3f aspect %u", f.kind, t, g, s, f.aspect);
}
#endif

uint32_t Disp(uint64_t match, uint32_t at)
{
    uint32_t v = 0;
    return match && memory::Read(match + at, &v, sizeof(v)) == sizeof(v) ? v : 0;
}

void Publish(const State& s)
{
    AcquireSRWLockExclusive(&g_lock);
    g_state = s;
    ReleaseSRWLockExclusive(&g_lock);
}

void Fail(const char* why)
{
    g_phase = kGone;
    snprintf(g_why, sizeof(g_why), "%s", why);
    Publish(State{});
    Log("crt: %s; the game's CRT filter state is unavailable", why);
}

// All three sites must agree on one renderer base and on the field layout around it.
bool Locate()
{
    const uint64_t mirror = memory::Resolve("cg.crt.mirror", kMirrorSig);
    const uint64_t present = memory::Resolve("cg.crt.present.reads", kPresentReadsSig);
    const uint64_t rbase = memory::Resolve("cg.crt.rbase", kRbaseSig);
    if (!mirror || !present || !rbase) {
        Fail("client code not found");
        return false;
    }
    Offsets o{};
    o.renderer = Disp(rbase, 0x03);
    const uint32_t mRenderer = Disp(mirror, 0x02);
    o.controls = Disp(mirror, 0x3F);
    o.gainSat = Disp(mirror, 0x64);
    o.thickness = Disp(mirror, 0x75);
    o.flags = Disp(mirror, 0x98);
    const uint32_t pBloom = Disp(present, 0x05), pThickness = Disp(present, 0x2F), pHdr = Disp(present, 0x4D),
                   pAspect = Disp(present, 0x5B), pPreset = Disp(present, 0x63);
    const bool agree = o.renderer && o.renderer == mRenderer && o.renderer + pThickness == o.thickness &&
                       o.renderer + pHdr + 1 == o.flags && o.renderer + kControlsInRenderer == o.controls &&
                       o.renderer + pBloom + 8 == o.gainSat && o.renderer + pAspect == o.flags + 1 &&
                       o.renderer + pPreset == o.flags + 2;
    const uint32_t lo = std::min(std::min(o.controls, o.gainSat), std::min(o.thickness, o.flags));
    const uint32_t hi = std::max(std::max(o.controls + 0x40, o.gainSat + 8), std::max(o.thickness + 4, o.flags + 4));
    if (!agree || o.renderer + 4 > kAppProbe || hi > kAppProbe || hi - lo > kMaxSpan) {
        Log("crt: offsets disagree (renderer 0x%X/0x%X controls 0x%X gain 0x%X thickness 0x%X flags 0x%X; "
            "present 0x%X 0x%X 0x%X 0x%X 0x%X)",
            o.renderer, mRenderer, o.controls, o.gainSat, o.thickness, o.flags, pBloom, pThickness, pHdr, pAspect, pPreset);
        Fail("client layout changed");
        return false;
    }
    o.lo = lo;
    o.span = hi - lo;
    g_off = o;
    Log("crt: settings at App+0x%X (renderer 0x%X, flags 0x%X)", o.lo, o.renderer, o.flags);
    return true;
}

template <class T> T At(const uint8_t* buf, uint32_t off)
{
    T v;
    memcpy(&v, buf + (off - g_off.lo), sizeof(v));
    return v;
}

void ReadFrame(uint64_t app)
{
    State s{};
    uint32_t renderer = kNoRenderer;
    uint8_t buf[kMaxSpan];
    if (memory::Read(app + g_off.renderer, &renderer, 4) != 4 || renderer == kNoRenderer ||
        memory::Read(app + g_off.lo, buf, g_off.span) != g_off.span) {
        Publish(s);
        return;
    }
    const uint8_t crtOn = At<uint8_t>(buf, g_off.flags), aspect = At<uint8_t>(buf, g_off.flags + 1),
                  preset = At<uint8_t>(buf, g_off.flags + 2), filter = At<uint8_t>(buf, g_off.flags + 3);
    s.thickness = At<float>(buf, g_off.thickness);
    s.gain = At<float>(buf, g_off.gainSat);
    s.saturation = At<float>(buf, g_off.gainSat + 4);
    bool finite = std::isfinite(s.thickness) && std::isfinite(s.gain) && std::isfinite(s.saturation);
    for (int i = 0; i < kControls; i++) {
        s.controls[i] = At<float>(buf, g_off.controls + kControlsSkip + 4 * i);
        finite = finite && std::isfinite(s.controls[i]);
    }
    if (crtOn > 1 || preset > 2 || filter > 3 || aspect > 2 || !finite) {
        if (!g_loggedValues) {
            g_loggedValues = true;
            Log("crt: unexpected values (crt %u, preset %u, filter %u, aspect %u%s); state off while they last", crtOn, preset,
                filter, aspect, finite ? "" : ", a setting is not a number");
        }
        Publish(State{});
        return;
    }
    s.available = 1;
    s.kind = preset == 1 ? kRoyale : preset == 2 ? kLottes : crtOn ? kBasic : kOff;
    s.aspect = aspect;
    s.imageFilter = filter;
    if (filter != 0 && filter != 3 && !g_loggedFilter) {
        g_loggedFilter = true;
        Log("crt: image_filter %u", filter);
    }
    const float res = s.controls[7];
    s.crtResolution = res >= 2.0f ? 2u : res >= 1.0f ? 1u : 0u;
    const uint8_t seen[4] = {crtOn, preset, filter, aspect};
    if (!g_loggedFirst) {
        g_loggedFirst = true;
        memcpy(g_logged, seen, sizeof(seen));
        g_loggedAt = GetTickCount64();
        Log("crt: first read: kind %u thickness %.3f gain %.3f saturation %.3f aspect %u", s.kind, s.thickness, s.gain,
            s.saturation, s.aspect);
    } else if (memcmp(g_logged, seen, sizeof(seen)) != 0 && GetTickCount64() - g_loggedAt >= 1000) {
        memcpy(g_logged, seen, sizeof(seen));
        g_loggedAt = GetTickCount64();
        Log("crt: changed: kind %u (crt %u, shader_preset %u), image_filter %u, aspect %u, thickness %.3f", s.kind, crtOn, preset,
            filter, aspect, s.thickness);
    }
    Publish(s);
}

} // namespace

void Tick(uint64_t app)
{
#ifdef CG_TEST
    ReadForced();
    if (g_forced) {
        Publish(g_forcedState);
        return;
    }
#endif
    if (g_phase == kGone || !app)
        return;
    if (g_phase == kIdle) {
        if (!Locate())
            return;
        g_phase = kReady;
    }
    ReadFrame(app);
}

void ClientUnavailable(const char* why)
{
#ifdef CG_TEST
    ReadForced();
    if (g_forced) {
        Publish(g_forcedState);
        return;
    }
#endif
    if (g_phase != kGone)
        Fail(why);
}

State Get()
{
    AcquireSRWLockShared(&g_lock);
    const State s = g_state;
    ReleaseSRWLockShared(&g_lock);
    return s;
}

void Picture(uint8_t aspect, float w, float h, float* x, float* y, float* pw, float* ph)
{
    *x = 0;
    *y = 0;
    *pw = w;
    *ph = h;
    if (aspect > 1 || w <= 0 || h <= 0)
        return;
    const float ar = aspect == 0 ? 4.0f / 3.0f : 16.0f / 9.0f;
    if (w > h * ar) {
        *pw = h * ar;
        *x = (w - *pw) * 0.5f;
    } else {
        *ph = w / ar;
        *y = (h - *ph) * 0.5f;
    }
}

void Describe(char* out, unsigned size)
{
    static const char* const kKinds[] = {"off", "Basic scanlines", "CRT Royale", "CRT Lottes Fast"};
    const State s = Get();
    if (!s.available) {
        snprintf(out, size, "unavailable (%s)", g_phase == kGone ? g_why : g_loggedValues ? "unexpected values" : "not read yet");
        return;
    }
    snprintf(out, size, "%s, thickness %.2f, gain %.2f, saturation %.2f, aspect %s%s", kKinds[s.kind < 4 ? s.kind : 0], s.thickness,
             s.gain, s.saturation, s.aspect == 0 ? "4:3" : s.aspect == 1 ? "16:9" : "stretch", s.imageFilter == 3 ? ", FXAA" : "");
}

} // namespace cg::crt
