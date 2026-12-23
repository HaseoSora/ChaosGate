#pragma once
#include <cstdint>
#include <string_view>

// Drawn cast shadows. The client counts shadow volumes into a mask of the console's size and darkens the picture through
// it several times, slightly moved, for a soft look. The darken shader is replaced by one that can cut the mask to a clean
// edge instead, and one unused shader number carries the settings. Off until a plugin calls CgToonShadow.
namespace cg::shadow {

// Called by toon::Install. Before the client makes its shaders; image is the client's base.
void Install(uint64_t image);

// The new darken shader. A settings number of 0 gives the client's own result.
extern const std::string_view kDarken;

// Set by the plugin (CgToonShadow); all 0 to 1.
struct Style {
    uint32_t on;
    float dark, soft;
    float tint;  // how blue the shadow is
};

// The settings as one whole number a float holds exactly; 0 when off.
float Pack(const Style& style);

} // namespace cg::shadow
