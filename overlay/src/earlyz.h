#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

// The scene shader writes its depth, rounded down to whole PS2 units, so the card has to run it for hidden points as well.
// The promise that this depth is never larger than the point's own lets the card skip them, with the same picture.
// With a dxcompiler.dll on the PATH the client makes DXIL on DX12, which stays as it is; else it uses Windows' fxc.
namespace cg::earlyz {

// Takes the edited text of the scene shader. Does nothing when it writes the depth in another way or twice.
void Arm(std::string_view text);
bool Armed();

// Whether a finished shader is that one.
bool Match(const uint32_t* words, size_t count);

// False leaves it as it was. The caller renews the checksum of a DXBC.
bool Apply(std::vector<uint32_t>& spirv);
bool Apply(std::vector<unsigned char>& dxbc);

void Report(bool accepted);

} // namespace cg::earlyz
