#pragma once
#include <cstdint>

namespace cg::post {

// Full-frame filter over the game's frame, drawn before the overlay's windows or, on request, after them over both.
// It never runs while the game's own CRT filter is on. Render thread only.

// kPreset: a RetroArch .slangp preset through librashader (post_preset.h).
enum : uint32_t { kOff = 0, kScanlines = 1, kLottes = 2, kPreset = 3 };
enum : uint8_t {
    kStatusOff = 0, kStatusRunning = 1, kStatusGameFilter = 2, kStatusUnsupported = 3, kStatusFailed = 4,
    kStatusGameUnknown = 5, // the game's CRT setting has not been readable this session
    kStatusPreparing = 6,   // the preset is being compiled
};

// Mirrors api::PostFilterParams.
struct Params {
    uint32_t kind;
    uint32_t resolution; // Lottes and preset input grid: 0 512x448, 1 1024x896, 2 the picture's own size
    float thickness;     // Scanlines
    float scanline, mask, curvature, sharpness, corners; // Lottes
    float gain, saturation;
    uint32_t area;    // preset output: 0 the picture, 1 the whole window
    uint32_t overlay; // 0 before the overlay's windows, 1 after them
};

// Clamps and stores the request; kind kOff turns the filter off. preset, library and params (UTF-8) only count for
// kPreset; params are "name=value" pairs separated by ';'.
void Set(const Params& p, const char* preset = nullptr, const char* library = nullptr, const char* params = nullptr);
Params Requested();
uint8_t Status();
// The preset's state (post_preset.h) and its status line.
uint8_t PresetMessage(char* out, uint32_t size);

struct Plan {
    bool active = false;
    uint32_t kind = kOff;
    bool srgb = false;
    // Framebuffer pixels. p* is where the filter writes (the game's fitted picture, whole pixels for Lottes and presets,
    // or the whole frame for a preset over the window); s* is the picture it reads.
    float px = 0, py = 0, pw = 0, ph = 0;
    float sx = 0, sy = 0, sw = 0, sh = 0;
    uint32_t gridW = 0, gridH = 0;
    // Scanlines on a frame buffer stored without sRGB encoding, gain and saturation 1: blend a multiplier, no copy.
    bool multiply = false;
    Params p{};
};

struct FrameFacts {
    bool dx12;
    bool srgb;
    uint32_t width, height;
};
// The soft glow, under the filter and the overlay's windows. strength 0 (off) to 1.
void SetGlow(float strength);
struct GlowPlan {
    bool active = false;
    bool srgb = false;
    // The picture in whole framebuffer pixels, the size of the two small images, and the squares of 16 pixels over the picture.
    float px = 0, py = 0, pw = 0, ph = 0;
    uint32_t w = 0, h = 0, tilesW = 0, tilesH = 0;
    float strength = 0;
    // The part CopyPicture copies.
    Plan Picture() const;
};
const GlowPlan& Glow();

// After ImGui::Render, with the game's CRT state of this frame already read.
void Build(const FrameFacts& f);
const Plan& Current();
// The renderer could not run the filter; off until a new backend object or the next off-to-on request.
void BackendFailed(const char* why);
// The renderer's format or swapchain cannot carry the filter; same lifetime as BackendFailed.
void BackendUnsupported(const char* why);
// A new swapchain or device: a failed backend may try again. Any thread.
void BackendReset();
// Changes when a failed backend may try again.
uint32_t Generation();
void Describe(char* out, unsigned size);

// Shader constants (post_common.glsl), for a frame buffer of width x height.
struct Constants {
    float picture[4], source[4], grid[4], lottes[4], tone[4], look[4], warp[4];
};
void Fill(Constants& c, const Plan& plan, uint32_t width, uint32_t height);

// More alpha than this is a window the client drew over the scene (ink.cpp). Two bits of alpha have no room for that.
constexpr float WindowAlpha(bool twoBits) { return twoBits ? 2.0f : 0.998f; }
// The glow's passes: a blur along (dx, dy), else dx = dy = 0.
void Fill(Constants& c, const GlowPlan& plan, uint32_t width, uint32_t height, float window, float dx, float dy);
// Draws the glow's squares of one class (post_glow_tile.vert), six vertices each.
enum : uint32_t { kGlowAlpha = 0, kGlowLight = 1 };
void FillTiles(Constants& c, const GlowPlan& plan, uint32_t what);

// Lottes tone constants (CrtsTone with contrast 1, saturation 0) for the backends.
void LottesTone(float thin, float mask, float out[4]);

} // namespace cg::post
