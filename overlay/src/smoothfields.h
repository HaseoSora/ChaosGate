#pragma once
#include <vector>

#include "shaderpatch.h"

// Replaces the Vulkan GS fragment shader so the small frame copies read the frame averaged over each copy texel.
// On with overlay.ini [smoothfields] enabled=1, read once at start.
namespace cg::smoothfields {

bool Enabled();

// After Fragment Ultrawide's patches: the replacement carries its scene remap itself.
void AddVkPatches(std::vector<shaderpatch::VkPatch>& list);

} // namespace cg::smoothfields
