#include "post.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "crt.h"
#include "ink.h"
#include "log.h"
#include "post_preset.h"
#include "toon.h"
#include "ultrawide.h"

namespace cg::post {
namespace {

Params g_req{};
Plan g_plan;
uint8_t g_status = kStatusOff;
bool g_failed = false, g_unsupported = false;
uint32_t g_generation = 1;
std::atomic<bool> g_resetPending{false};
// The game's CRT filter as last read. Reads have gaps (no renderer yet, values mid-change); the last state holds across them.
bool g_gameRead = false, g_gameOn = false;
// Picture shape to use while the game's state cannot be read: the last one read, else the whole frame.
uint8_t g_aspect = 2;
uint8_t g_loggedStatus = 0xFF;
uint32_t g_loggedKind = 0xFFFFFFFF;
uint32_t g_loggedOverlay = 0;
ULONGLONG g_loggedAt = 0;
char g_why[96] = "";
std::atomic<float> g_glowStrength{0.0f};
GlowPlan g_glow;

float Clamp(float v, float lo, float hi, float def) { return std::isfinite(v) ? std::clamp(v, lo, hi) : def; }

const char* KindName(uint32_t k)
{
    return k == kScanlines ? "scanlines" : k == kLottes ? "CRT Lottes Fast" : k == kPreset ? "preset" : "off";
}

// One line per change of what the filter does, at most one a second; a later change is logged once the second has passed.
void LogStatus()
{
    if (g_status == g_loggedStatus && g_req.kind == g_loggedKind && g_req.overlay == g_loggedOverlay)
        return;
    const ULONGLONG now = GetTickCount64();
    if (g_loggedAt && now - g_loggedAt < 1000)
        return;
    g_loggedAt = now;
    g_loggedStatus = g_status;
    g_loggedKind = g_req.kind;
    g_loggedOverlay = g_req.overlay;
    switch (g_status) {
    case kStatusOff: Log("post filter: off"); break;
    case kStatusRunning:
        Log("post filter: %s on, %s", KindName(g_req.kind), g_req.overlay ? "over the overlay's windows" : "under the overlay's windows");
        break;
    case kStatusGameFilter: Log("post filter: %s waits, the game's CRT filter is on", KindName(g_req.kind)); break;
    case kStatusUnsupported: Log("post filter: %s requested, not available on this renderer (%s)", KindName(g_req.kind), g_why); break;
    case kStatusGameUnknown: Log("post filter: %s waits, the game's CRT setting cannot be read", KindName(g_req.kind)); break;
    case kStatusPreparing: Log("post filter: preset %s is being prepared", preset::Current().path.c_str()); break;
    default:
        if (g_req.kind == kPreset && !g_failed)
            Log("post filter: preset off until another preset is chosen");
        else
            Log("post filter: %s requested, off after a renderer error (%s)", KindName(g_req.kind), g_why);
        break;
    }
}

#ifdef CG_TEST
// CHAOSGATE_TEST_POST_STEPS="sec resolution aspect|..." (or ;) switches the Lottes grid and the picture shape during a run.
void TestSteps()
{
    struct Step { float at; unsigned res, aspect; };
    static Step steps[16];
    static int count = -1, current = -1;
    static ULONGLONG start = 0;
    if (count < 0) {
        count = 0;
        start = GetTickCount64();
        char v[256] = "";
        if (!GetEnvironmentVariableA("CHAOSGATE_TEST_POST_STEPS", v, sizeof(v)))
            return;
        for (char* p = v; *p && count < 16;) {
            Step s{};
            if (sscanf(p, "%f %u %u", &s.at, &s.res, &s.aspect) == 3)
                steps[count++] = s;
            char* semi = strpbrk(p, ";|");
            if (!semi)
                break;
            p = semi + 1;
        }
    }
    int at = -1;
    for (int i = 0; i < count; i++)
        if ((GetTickCount64() - start) / 1000.0f >= steps[i].at)
            at = i;
    if (at < 0)
        return;
    g_req.resolution = steps[at].res <= 2 ? steps[at].res : 0;
    g_aspect = (uint8_t)(steps[at].aspect <= 2 ? steps[at].aspect : 1);
    if (at != current) {
        current = at;
        Log("post: test: step %d resolution %u aspect %u", at, g_req.resolution, g_aspect);
    }
}
#endif

// Only the client's own present shader marks the HUD, so the game's CRT filter turns the glow off.
void BuildGlow(const FrameFacts& f)
{
    g_glow.active = false;
    const float strength = g_glowStrength.load(std::memory_order_relaxed);
    if (strength <= 0.0f || !ink::Marks() || !g_gameRead || g_gameOn || g_failed || g_unsupported || f.width == 0 || f.height == 0)
        return;
    float x, y, w, h, k = 1;
    double hudOffset = 0;
    const bool wide = ultrawide::HudGeometry(f.dx12 ? ultrawide::Dx : ultrawide::Vk, k, hudOffset);
    crt::Picture(wide ? 2 : g_aspect, (float)f.width, (float)f.height, &x, &y, &w, &h);
    g_glow.px = std::clamp(std::round(x), 0.0f, (float)f.width);
    g_glow.py = std::clamp(std::round(y), 0.0f, (float)f.height);
    g_glow.pw = std::min(std::round(x + w), (float)f.width) - g_glow.px;
    g_glow.ph = std::min(std::round(y + h), (float)f.height) - g_glow.py;
    if (g_glow.pw < 64.0f || g_glow.ph < 64.0f)
        return;
    g_glow.w = ((uint32_t)g_glow.pw + 7) / 8;
    g_glow.h = ((uint32_t)g_glow.ph + 7) / 8;
    g_glow.tilesW = (g_glow.w + 1) / 2;
    g_glow.tilesH = (g_glow.h + 1) / 2;
    g_glow.srgb = f.srgb;
    g_glow.strength = strength;
    g_glow.active = true;
}

} // namespace

void SetGlow(float strength) { g_glowStrength = Clamp(strength, 0.0f, 1.0f, 0.0f); }

const GlowPlan& Glow() { return g_glow; }

Plan GlowPlan::Picture() const
{
    Plan p;
    p.px = p.sx = px;
    p.py = p.sy = py;
    p.pw = p.sw = pw;
    p.ph = p.sh = ph;
    return p;
}

void Set(const Params& in, const char* presetPath, const char* library, const char* params)
{
    Params p{};
    p.kind = in.kind <= kPreset ? in.kind : kOff;
    p.resolution = in.resolution <= 2 ? in.resolution : 0;
    p.area = in.area <= 1 ? in.area : 0;
    p.overlay = in.overlay ? 1 : 0;
    p.thickness = Clamp(in.thickness, 0.0f, 1.0f, 0.35f);
    p.scanline = Clamp(in.scanline, 0.0f, 1.0f, 0.5f);
    p.mask = Clamp(in.mask, 0.0f, 1.0f, 0.5f);
    p.curvature = Clamp(in.curvature, 0.0f, 0.25f, 0.02f);
    p.sharpness = Clamp(in.sharpness, 1.0f, 3.0f, 2.5f);
    p.corners = Clamp(in.corners, 0.0f, 11.0f, 3.0f);
    p.gain = Clamp(in.gain, 0.5f, 2.0f, 1.0f);
    p.saturation = Clamp(in.saturation, 0.0f, 2.0f, 1.0f);
    if (g_req.kind == kOff && p.kind != kOff && (g_failed || g_unsupported)) {
        g_failed = g_unsupported = false;
        g_generation++;
    }
    if (p.kind == kPreset)
        preset::SetRequest(presetPath, library, params, g_req.kind != kPreset);
    g_req = p;
}

Params Requested() { return g_req; }

uint8_t Status() { return g_status; }

uint8_t PresetMessage(char* out, uint32_t size) { return preset::Message(out, size); }

void Build(const FrameFacts& f)
{
    g_plan.active = false;
    if (g_resetPending.exchange(false) && (g_failed || g_unsupported)) {
        g_failed = g_unsupported = false;
        g_generation++;
    }
    const crt::State c = crt::Get();
    if (c.available) {
        g_aspect = c.aspect;
        g_gameRead = true;
        g_gameOn = c.kind != crt::kOff;
    }
#ifdef CG_TEST
    TestSteps();
#endif
    BuildGlow(f);
    // Never both filters at once: the overlay's filter stays off until the game's setting has been read.
    if (g_req.kind == kOff)
        g_status = kStatusOff;
    else if (!g_gameRead)
        g_status = kStatusGameUnknown;
    else if (g_gameOn)
        g_status = kStatusGameFilter;
    else if (g_unsupported)
        g_status = kStatusUnsupported;
    else if (g_failed)
        g_status = kStatusFailed;
    else if (g_req.kind == kPreset && preset::State() == preset::kFailed)
        g_status = kStatusFailed;
    else if (g_req.kind == kPreset && preset::State() != preset::kReady)
        g_status = kStatusPreparing;
    else
        g_status = kStatusRunning;
    LogStatus();
    // While a preset is prepared the backend runs to build it, and leaves the frame alone.
    if ((g_status != kStatusRunning && g_status != kStatusPreparing) || f.width == 0 || f.height == 0)
        return;
    // Fragment Ultrawide fills the window and shows 1 / k times the canvas width.
    float x, y, w, h, k = 1;
    double hudOffset = 0;
    const bool wide = ultrawide::HudGeometry(f.dx12 ? ultrawide::Dx : ultrawide::Vk, k, hudOffset);
    crt::Picture(wide ? 2 : g_aspect, (float)f.width, (float)f.height, &x, &y, &w, &h);
    if (w < 8.0f || h < 8.0f)
        return;
    g_plan.sx = x;
    g_plan.sy = y;
    g_plan.sw = w;
    g_plan.sh = h;
    g_plan.kind = g_req.kind;
    g_plan.srgb = f.srgb;
    g_plan.p = g_req;
    if (g_req.kind == kLottes || g_req.kind == kPreset) {
        // The CRT passes draw into a whole-pixel picture, like the client's fitted output.
        const float x0 = std::round(x), y0 = std::round(y);
        w = std::max(1.0f, std::round(x + w) - x0);
        h = std::max(1.0f, std::round(y + h) - y0);
        x = x0;
        y = y0;
        if (g_req.resolution == 0) {
            g_plan.gridW = (uint32_t)std::lround(512 / k);
            g_plan.gridH = 448;
        } else if (g_req.resolution == 1) {
            g_plan.gridW = (uint32_t)std::lround(1024 / k);
            g_plan.gridH = 896;
        } else {
            g_plan.gridW = (uint32_t)w;
            g_plan.gridH = (uint32_t)h;
            g_plan.sx = x;
            g_plan.sy = y;
            g_plan.sw = w;
            g_plan.sh = h;
        }
    }
    if (g_req.kind == kPreset && g_req.area == 1) {
        x = y = 0;
        w = (float)f.width;
        h = (float)f.height;
    }
    g_plan.px = x;
    g_plan.py = y;
    g_plan.pw = w;
    g_plan.ph = h;
    g_plan.multiply = g_req.kind == kScanlines && !f.srgb && g_req.gain == 1.0f && g_req.saturation == 1.0f;
    g_plan.active = true;
}

const Plan& Current() { return g_plan; }

void Fill(Constants& p, const Plan& plan, uint32_t width, uint32_t height)
{
    p = {};
    p.picture[0] = plan.px;
    p.picture[1] = plan.py;
    p.picture[2] = plan.pw;
    p.picture[3] = plan.ph;
    p.source[0] = plan.sx;
    p.source[1] = plan.sy;
    p.source[2] = plan.sw;
    p.source[3] = plan.sh;
    p.grid[0] = (float)plan.gridW;
    p.grid[1] = (float)plan.gridH;
    p.grid[2] = 1.0f / (float)width;
    p.grid[3] = 1.0f / (float)height;
    const Params& q = plan.p;
    // INPUT_THIN, INPUT_BLUR and INPUT_MASK as the slang defines them.
    p.lottes[0] = 0.5f + 0.5f * q.scanline;
    p.lottes[1] = -1.0f * q.sharpness;
    p.lottes[2] = 1.0f - q.mask;
    p.lottes[3] = q.corners;
    LottesTone(p.lottes[0], p.lottes[2], p.tone);
    p.look[0] = q.thickness;
    p.look[1] = q.gain;
    p.look[2] = q.saturation;
    p.look[3] = plan.srgb ? 1.0f : 0.0f;
    // The slang assumes a 4:3 picture: y warps 3/4 as much as x.
    p.warp[0] = q.curvature;
    p.warp[1] = 0.75f * q.curvature;
}

void Fill(Constants& p, const GlowPlan& plan, uint32_t width, uint32_t height, float window, float dx, float dy)
{
    p = {};
    p.picture[0] = plan.px;
    p.picture[1] = plan.py;
    p.picture[2] = plan.pw;
    p.picture[3] = plan.ph;
    p.source[0] = (float)plan.w;
    p.source[1] = (float)plan.h;
    p.source[2] = dx;
    p.source[3] = dy;
    p.grid[0] = std::clamp(0.026f * (float)plan.h, 0.5f, 16.0f);
    p.grid[2] = 1.0f / (float)width;
    p.grid[3] = 1.0f / (float)height;
    p.look[0] = 14.0f * plan.strength;
    p.look[1] = window;
    p.look[3] = plan.srgb ? 1.0f : 0.0f;
}

void FillTiles(Constants& p, const GlowPlan& plan, uint32_t what)
{
    p.grid[0] = (float)plan.tilesW;
    p.grid[1] = what == kGlowLight ? 1.0f : 0.5f;
}

void BackendFailed(const char* why)
{
    g_plan.active = g_glow.active = false;
    if (g_failed || g_unsupported)
        return;
    g_failed = true;
    snprintf(g_why, sizeof(g_why), "%s", why);
    Log("post filter: %s; off until it is turned on again or the swapchain is remade", why);
}

void BackendUnsupported(const char* why)
{
    g_plan.active = g_glow.active = false;
    if (g_failed || g_unsupported)
        return;
    g_unsupported = true;
    snprintf(g_why, sizeof(g_why), "%s", why);
}

void BackendReset() { g_resetPending = true; }

uint32_t Generation() { return g_generation; }

void Describe(char* out, unsigned size)
{
    switch (g_status) {
    case kStatusOff: snprintf(out, size, "off"); break;
    case kStatusRunning:
    case kStatusPreparing:
        if (g_plan.kind == kPreset) {
            const std::string& path = preset::Current().path;
            const size_t slash = path.find_last_of("\\/");
            snprintf(out, size, "preset %s%s, %ux%u input, output %.0fx%.0f", path.c_str() + (slash == std::string::npos ? 0 : slash + 1),
                     g_status == kStatusPreparing ? " (preparing)" : "", g_plan.gridW, g_plan.gridH, g_plan.pw, g_plan.ph);
        } else if (g_plan.kind == kLottes)
            snprintf(out, size, "%s, %ux%u grid, picture %.0fx%.0f", KindName(g_plan.kind), g_plan.gridW, g_plan.gridH, g_plan.pw, g_plan.ph);
        else
            snprintf(out, size, "%s, picture %.0fx%.0f", KindName(g_plan.kind), g_plan.pw, g_plan.ph);
        if (g_plan.p.overlay) {
            const size_t n = strlen(out);
            if (n < size)
                snprintf(out + n, size - n, ", over the overlay");
        }
        break;
    case kStatusGameFilter: snprintf(out, size, "waiting (the game's CRT filter is on)"); break;
    case kStatusUnsupported: snprintf(out, size, "not available on this renderer (%s)", g_why); break;
    case kStatusGameUnknown: snprintf(out, size, "off (the game's CRT setting cannot be read)"); break;
    default:
        if (g_req.kind == kPreset && !g_failed) {
            char line[256];
            preset::Message(line, sizeof(line));
            snprintf(out, size, "off (%s)", line);
        } else
            snprintf(out, size, "off (%s)", g_why);
        break;
    }
}

void LottesTone(float thin, float mask, float out[4])
{
    // CrtsTone(contrast 1, saturation 0, thin, mask) with MASK 1.
    mask = 0.5f + mask * 0.5f;
    const float contrast = 1.0f;
    const float midOut = 0.18f / ((1.5f - thin) * (0.5f * mask + 0.5f));
    const float pMidIn = std::pow(0.18f, contrast);
    out[0] = contrast;
    out[1] = ((-pMidIn) + midOut) / ((1.0f - pMidIn) * midOut);
    out[2] = ((-pMidIn) * midOut + pMidIn) / (midOut * (-pMidIn) + midOut);
    out[3] = contrast + 0.0f;
}

} // namespace cg::post

// Inkwell's soft glow in percent. Returns 0 when the present shader does not mark the HUD this session.
extern "C" __declspec(dllexport) int CgGlow(int percent)
{
    if (!cg::ink::Marks())
        return 0;
    cg::post::SetGlow((float)percent / 100.0f);
    cg::toon::Glowing(percent > 0);
    return 1;
}
