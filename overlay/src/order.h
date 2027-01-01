#pragma once
#include <cstddef>
#include <cstdint>

// The client draws the rings of the Chaos Gate before the clouds of Dun Loireag. The solid cloud floor (scenery::Part) would hide them.
namespace cg::order {

enum class Cloud : uint8_t { kNone, kUpper, kFloor };

void Install();
// The client made this cloud layer with so many indices.
void Made(Cloud layer, size_t indices);

} // namespace cg::order
