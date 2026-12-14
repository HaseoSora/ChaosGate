#pragma once
#include <cstdint>
#include <vector>

#include "imgui.h"

namespace cg::hudlayer {

// Plugin windows flagged HUD are drawn into an offscreen layer and composited through the game's CRT look, under the
// sharp windows, while the game's filter is on. Nothing changes for a frame without HUD windows or with the filter off.

struct Rect {
    int x0, y0, x1, y1;
};

// What the backend draws this frame. Owned by hudlayer; valid from AfterRender until the next BeginFrame.
struct Plan {
    bool active = false;
    ImDrawData hud, sharp;
    // Disjoint, in framebuffer pixels: the only places the layer is cleared and composited.
    std::vector<Rect> rects;
    uint8_t kind = 0;
    bool srgb = false;
    float pictureY = 0, pictureH = 1;
    float thickness = 0, gain = 1, saturation = 1;
};

// After ImGui::NewFrame, before plugins draw.
void BeginFrame();
// api.cpp: flags the current window's root window, and so all its child windows, for this frame.
void SetWindowLayer(int32_t layer);
// api.cpp: target of draw layer 2, and of layer 1 inside a HUD window; nullptr when not drawing into the HUD foreground.
ImDrawList* Foreground(int32_t layer);

struct FrameFacts {
    bool vulkan;
    bool srgb;
    uint32_t images;
};
// After ImGui::Render. Splits dd when the layer applies, else puts the HUD foreground into dd as a plain list.
void AfterRender(ImDrawData* dd, const FrameFacts& f);
const Plan& Current();
// Backend could not draw the layer; the layer stays off for the session.
void BackendFailed(const char* why);
// Diagnostics.
void Describe(char* out, unsigned size);

} // namespace cg::hudlayer
