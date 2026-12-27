#pragma once
#include <cstdint>

// The client draws spells without lighting anything with them. Their events pass one function; each one becomes a light.
namespace cg::spell {

void Install(uint64_t image);

} // namespace cg::spell
