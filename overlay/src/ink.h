#pragma once
#include <cstddef>
#include <string>
#include <string_view>

// Outlines from scene depth, as an edit of the present shader's WGSL text in the client's image, so it serves both renderers.
// effects.crt.w carries the settings; the client always sends 0 there.
namespace cg::ink {

// Edits the text in the loaded client. Call before the client makes its shaders; later calls do nothing.
void EditShader(bool vulkan = false);

// The present shader can leave 1 in the frame's alpha on the scene and 0 on the HUD.
bool Marks();

// Rewrites the present shader in place without changing its length. False leaves the text as it was.
bool Rewrite(char* text, size_t size, std::string& why, bool wide = false);

// Finds the present shader in a block of memory. Null when it is missing or its end is not found.
char* Find(char* data, size_t size, size_t& length);

// The same for the shader that puts the HUD into the picture.
bool RewriteHud(char* text, size_t size, std::string& why);
char* FindHud(char* data, size_t size, size_t& length);

// Drops // comments and leading blanks, which makes the room an edit needs. WGSL has no string literals.
std::string Compact(std::string_view text);

// Drops the blanks and line ends WGSL does not need and shortens its type names. For compacted text.
std::string Squeeze(std::string_view text);

// The client's .rdata, where its shader texts are.
bool ReadOnlyData(char*& data, size_t& size, char*& image);

// The only text find (one of the Find functions) sees in the block; null when there is a second one.
char* Once(char* (*find)(char*, size_t, size_t&), char* data, size_t size, size_t& length);

} // namespace cg::ink
