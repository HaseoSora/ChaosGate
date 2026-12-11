#pragma once

namespace cg::renderer {

enum Kind : int { None = 0, Vulkan = 1, Dx12 = 2 };

// The first path to claim the process keeps it for the process lifetime, also against a second copy of this DLL
// loaded from another folder. True when k holds the claim.
bool Claim(Kind k);
Kind Active();

} // namespace cg::renderer
