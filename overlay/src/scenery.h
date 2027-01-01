#pragma once
#include <cstddef>
#include <cstdint>

#include "order.h"

// Sunlight and coloured shade for models the client does not light: scenery, whose light is stored in its vertex colours.
namespace cg::scenery {

// Set by the plugin (CgToonScenery); 0 to 1.
struct Style {
    uint32_t on;
    float shade;  // how blue the shaded side is
    float lift;   // how much brighter dark places are
    float warm;   // how warm the lit side is
    float direction;  // how much the direction of a surface counts
    float flames;     // light of flames and spells
};

constexpr uint8_t kNoSun = 72, kField = 73;
// Where the light of a known map piece comes from in steps of 5 degrees, kNoSun indoors, kField for a field, -1 for an unknown piece.
// normals are the piece's own, 3 signed bytes each.
int SunOf(const uint8_t* normals, size_t count);

// Called for every unlit model part while the client lights it; mesh is the client's. normals are 3 floats a vertex, colour 4
// (0 to 255, 128 = full light), screen 4 (null when not at hand), clip the matrix from the space of the normals to the screen.
void Part(const uint8_t* mesh, const float* normals, const float* screen, const float* clip, float* colour, size_t count, uint32_t params);
// The client lights the pieces of a new field.
void FieldLoaded();
bool On();
// The cloud layer Part was last called for on this thread, once.
order::Cloud TakeCloud();
// The strength set for flames and spells, 0 to 1.
float Flames();
void SetReady();

// The client keeps a finished part while nothing about it changes, and our light would stand still with it. True when the part
// drawn with this matrix has to be made again: a flame burns near it, or the settings, the sun or the camera in use changed.
bool Stale(const float* clip);
void Redo();

} // namespace cg::scenery
