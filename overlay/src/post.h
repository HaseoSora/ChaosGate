#pragma once
#include <cstdint>

namespace cg::post {

// Full-frame filter over the finished frame (game picture and all overlay UI), drawn after the overlay's own pass.
// It never runs while the game's own CRT filter is on. Render thread only.

enum : uint32_t { kOff = 0, kScanlines = 1, kLottes = 2 };
enum : uint8_t {
    kStatusOff = 0, kStatusRunning = 1, kStatusGameFilter = 2, kStatusUnsupported = 3, kStatusFailed = 4,
    kStatusGameUnknown = 5, // the game's CRT setting has not been readable this session
};

// Mirrors api::PostFilterParams.
struct Params {
    uint32_t kind;
    uint32_t resolution; // Lottes input grid: 0 512x448, 1 1024x896, 2 the picture's own size
    float thickness;     // Scanlines
    float scanline, mask, curvature, sharpness, corners; // Lottes
    float gain, saturation;
};

// Clamps and stores the request; kind kOff turns the filter off.
void Set(const Params& p);
Params Requested();
uint8_t Status();

struct Plan {
    bool active = false;
    uint32_t kind = kOff;
    bool srgb = false;
    // Framebuffer pixels. p* is where the filter writes (the game's fitted picture, whole pixels for Lottes); s* is the
    // picture it reads.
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

// Lottes tone constants (CrtsTone with contrast 1, saturation 0) for the backends.
void LottesTone(float thin, float mask, float out[4]);

} // namespace cg::post
