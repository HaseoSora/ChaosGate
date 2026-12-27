#pragma once
#include <cstdint>
#include <string_view>

// Drawn cast shadows. The client counts shadow volumes into a mask of the console's size and darkens the picture through
// it several times, slightly moved, for a soft look. Our shaders make the mask four times as fine, fade shadows with the fog and
// cut a clean edge. One unused shader number carries the settings. Off until a plugin calls CgToonShadow.
namespace cg::shadow {

// Called by toon::Install. Before the client makes its shaders; image is the client's base.
void Install(uint64_t image);

// The new shaders. A settings number of 0 gives the client's own result.
extern const std::string_view kCount, kQuad, kSelect, kDarken;

// One face of the client's shadow volumes. Points are x, y in the client's mask and the depth.
struct Polygon {
    uint64_t capacity;
    const float (*points)[3];
    uint64_t count;
    uint8_t away, rest[7];
};
static_assert(sizeof(Polygon) == 0x20);
// Moves faces outside a mask of this size to the end and returns how many are left; low and high grow around those.
uint64_t Keep(Polygon* polygons, uint64_t count, const float* size, float* low, float* high);
// The capture's top and bottom are 0 and 448. The fraction of each carries a corner of the box, 7 bits for x and for y, which
// is as much as stays exact when the client multiplies with the render scale.
constexpr float kHeight = 448.0f;
void Carry(const float* low, const float* high, const float* size, float* capture);

// The client's fog of a map part: 255 is clear air, line[0] * distance + line[1], never below line[2]. Null without fog.
void Fog(const float* line);
// Where fog starts and ends in 8 bits, 0 for none: end = 800 * 1.24^(low 4 bits), start = end * high 4 bits / 16.
uint8_t FogCode(float slope, float base);
// How clear the thickest fog still is, in 2 bits: 0, 0.12, 0.27 or 0.7.
uint32_t FogFloor(float least);

// Set by the plugin (CgToonShadow); all 0 to 1.
struct Style {
    uint32_t on;
    float dark, soft;
    float tint;  // how much colour the shadow has
};

bool On();

// The settings as one whole number a float holds exactly; 0 when off. The colour follows the hue of the area's ambient light,
// and stays blue without one.
float Pack(const Style& style, const float* ambient = nullptr, uint32_t floor = 0);

} // namespace cg::shadow
