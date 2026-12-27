#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

// The scene shader writes the depth itself, rounded down as on the PS2. That makes the card run it for hidden points too.
// Told that the written depth is never larger than the point's own, the card leaves them out and the picture stays the same.
// Only for the scene shader with Inkwell's cel shading in it. On DX12 the client takes DXC when it finds a dxcompiler.dll, else
// Windows' own fxc; DXC's shaders are left as they are.
namespace cg::earlyz {

// Takes the edited text of the scene shader. Does nothing when it writes the depth in another way.
void Arm(std::string_view text);
bool Armed();

// Whether a finished shader is that one.
bool Match(const uint32_t* words, size_t count);

// False leaves it as it was. The caller renews the checksum of a DXBC.
bool Apply(std::vector<uint32_t>& spirv);
bool Apply(std::vector<unsigned char>& dxbc);

void Report(bool accepted);

} // namespace cg::earlyz
