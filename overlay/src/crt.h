#pragma once
#include <cstdint>

namespace cg::crt {

// The game's CRT filter settings, read from the client's App object (read only, no game calls).
enum : uint8_t { kOff = 0, kBasic = 1, kRoyale = 2, kLottes = 3 };
constexpr int kControls = 14;

struct State {
    uint8_t available;
    uint8_t kind;
    uint8_t aspect;      // 0 4:3, 1 16:9, 2 stretch
    uint8_t imageFilter; // image_filter as stored: 0 off, 3 read as FXAA
    uint32_t crtResolution;
    float thickness, gain, saturation;
    float controls[kControls]; // settings.xml order of shader_controls
};

// Render thread, once per frame; app is the captured App or 0.
void Tick(uint64_t app);
// The client will not be found in this session.
void ClientUnavailable(const char* why);
State Get();

// Picture rect of the game's fitted output in a w x h target.
void Picture(uint8_t aspect, float w, float h, float* x, float* y, float* pw, float* ph);

// One line for the diagnostics window.
void Describe(char* out, unsigned size);

} // namespace cg::crt
