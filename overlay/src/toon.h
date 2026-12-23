#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

// Cel shading for models. The client lights each vertex on the CPU and sends only the colour; the caves here send the light
// and view angles instead, and an edit of the client's scene shader draws the bands per pixel. Off until a plugin calls
// CgToonSet.
namespace cg::toon {

// Edits the scene shader and hooks the model converter. Call before the client makes its shaders; later calls do nothing.
void Install();

// Rewrites the scene shader in place without changing its length. False leaves the text as it was.
bool Rewrite(char* text, size_t size, std::string& why);

// Finds the scene shader in a block of memory. Null when it is missing or its end is not found.
char* Find(char* data, size_t size, size_t& length);

struct Lights {
    float dir[3][3], colour[3][3], ambient[3];
};
static_assert(sizeof(Lights) == 0x54);

// What the shader needs per draw.
struct Draw {
    float key[3];
    float shadow, rim;
    uint32_t lit;
};
Draw Describe(const Lights& lights, float shadow, float rim);

// colour is 4 floats a vertex, of which the first three are replaced; normal is 3 floats a vertex.
void Angles(const Lights& lights, const float* matrix, const float* normal, float* colour, size_t count);

// Marks finished vertices (0x44 bytes each) as cel shaded.
void Mark(const Draw& draw, uint8_t* vertex, size_t count);

} // namespace cg::toon
