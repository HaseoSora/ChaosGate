#pragma once
#include <cstddef>
#include <cstdint>

#include "inklog.h"

// The lights of the area as the client gives them to its characters: one main light, and lamps, flames and spells.
namespace cg::area {

// A set the client lights a model with.
void Seen(const inklog::SceneLight* lights, size_t count, double seconds);

// Toward the main light, in the world. False when the area has none or it is not known yet.
bool Sun(float* dir);

struct Lamp {
    float at[3], colour[3], range;  // colour times strength
};
struct Lamps {
    int count;
    Lamp lamp[8];
};
// Flames and spells. The lamps of a map are painted into its colours already and are left out.
Lamps Flames(double seconds);

} // namespace cg::area
