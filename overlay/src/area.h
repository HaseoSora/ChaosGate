#pragma once
#include <cstddef>
#include <cstdint>

#include "inklog.h"

// The lights of the area as the client gives them to its characters: one main light, and lamps, flames and spells.
namespace cg::area {

// A set the client lights a model with.
void Seen(const inklog::SceneLight* lights, size_t count, const float* ambient, double seconds);

struct Light {
    float dir[3];  // toward the main light, in the world
    float ambient[3], colour[3];
};
// False when the area has no main light or it is not known yet.
bool Main(Light& light);

struct Lamp {
    float at[3], colour[3], nearest, range;  // colour times strength; full light up to nearest
};
struct Lamps {
    int count;
    Lamp lamp[8];
};
// Flames and spells. The lamps of a map are painted into its colours already and are left out.
Lamps Flames(double seconds);
// Where the camera looks: the own character.
void Player(const float* at);

// A light that comes and goes by itself: from start on it rises, holds and fades, in seconds.
enum class Burn : uint8_t { kEven, kFlame, kFlash, kRipple };
struct Glow {
    float at[3], colour[3], range;
    double start;
    float rise, hold, fade;
    Burn burn;
};
void Add(const Glow& glow);
// The glows burning now as lights for a character. Returns how many.
int Glows(double seconds, float strength, inklog::SceneLight* out, int most);

} // namespace cg::area
