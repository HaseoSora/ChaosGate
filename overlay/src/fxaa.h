#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// The client's FXAA pass writes alpha 1, which drops the marks of scene_mark (toon.cpp) that outlines and glow need. Its
// shader is in a zlib packed preset, so a copy that hands the picture's alpha on takes the preset's place in the client.
namespace cg::fxaa {

// Call before the client's first frame. False leaves the client as it was.
bool Edit(std::string& why);

// Reads a zlib stream. False when it is damaged or longer than most bytes.
bool Unpack(const uint8_t* data, size_t size, size_t most, std::string& out);

// A zlib stream of stored blocks.
std::string Pack(std::string_view text);

bool Rewrite(std::string& preset, std::string& why);

} // namespace cg::fxaa
