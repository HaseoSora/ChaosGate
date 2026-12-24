#pragma once
#include <cstddef>
#include <cstdint>

// Sunlight and coloured shade for models the client does not light: scenery, whose light is stored in its vertex colours.
namespace cg::scenery {

// Set by the plugin (CgToonScenery); 0 to 1.
struct Style {
    uint32_t on;
    float shade;  // how blue the shaded side is
    float lift;   // how much brighter dark places are
    float warm;   // how warm the lit side is
    float sun;    // how much the direction of a surface counts
};

constexpr uint8_t kNoSun = 72;
// Where the light of a known map piece comes from in steps of 5 degrees, kNoSun indoors, -1 for an unknown piece.
// normals are the piece's own, 3 signed bytes each.
int SunOf(const uint8_t* normals, size_t count);

// normals 3 floats each, colour 4 (0 to 255, 128 = full light). Only multiplies: black stays black.
void Light(const Style& style, uint8_t sun, const float* normals, float* colour, size_t count);

// Called for every unlit model part while the client lights it; mesh is the client's.
void Part(const uint8_t* mesh, const float* normals, float* colour, size_t count, uint32_t params);
void SetReady();

} // namespace cg::scenery
