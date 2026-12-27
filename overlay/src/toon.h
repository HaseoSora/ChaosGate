#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Cel shading for models. The client lights each vertex on the CPU and sends only the colour; the caves here send the light
// and view angles instead, and an edit of the client's scene shader draws the bands per pixel. Off until a plugin calls
// CgToonStyle.
namespace cg::toon {

// Edits the scene shader and hooks the model converter. Call before the client makes its shaders; later calls do nothing.
void Install(bool vulkan = false);

// Rewrites the scene shader in place without changing its length. False leaves the text as it was.
bool Rewrite(char* text, size_t size, std::string& why, bool wide = false);

// Finds the scene shader in a block of memory. Null when it is missing or its end is not found.
char* Find(char* data, size_t size, size_t& length);

struct Lights {
    float dir[3][3], colour[3][3], ambient[3];
};
static_assert(sizeof(Lights) == 0x54);

// Set by the plugin (CgToonStyle); all 0 to 1 unless said otherwise.
struct Style {
    uint32_t cel, line;  // the line needs cel on
    float shadow;    // how much darker the shadow side is
    float deep;      // how much darker again the side turned fully away is
    float soft;      // width of the edge between them
    float rich;      // shadows take more of the texture's own colour
    float edge;      // -1 to 1: where the shadow starts
    float highlight;
    float rim;
    float width;     // line width in pixels, scaled up above 1080 lines
    float tint;      // 0 black lines, 1 lines in the texture's colour
    float thin;      // width left on far models
    float side;      // how far the light comes down to the side, 1 = almost level
    float face;      // lighter, smaller shadows on heads
    float material;  // skin, metal, light and dark cloth each take a shadow of their own
    float place;     // shadows take the colour of the area's own light
};

// What the shader needs per draw.
struct Draw {
    float shade, shine;
    uint32_t lit, line;
    float focal;  // clip units a unit of height takes at distance 1
    float tint;   // the colour of the shadow, packed; -4 and below
};
Draw Describe(const Lights& lights, const float* matrix, const Style& style);

// Whether a mesh on one bone is a character's head.
bool IsHead(size_t vertices, uint32_t bone);
Style HeadStyle(Style style);

// colour is 4 floats a vertex, of which the first three are replaced; normal is 3 floats a vertex.
void Angles(const Lights& lights, const float* matrix, const float* normal, float* colour, size_t count, float side = 0.0f);

// Marks finished vertices (0x44 bytes each) as cel shaded. body: they do not glow by themselves.
void Mark(const Draw& draw, uint8_t* vertex, size_t count, bool body = true);

// While the soft glow is on, bodies are marked for it without cel shading too.
void Glowing(bool on);

// Builds the outline of a marked mesh: its triangles near and behind the silhouette, pushed out by the line width and
// back in depth. The new indices follow the mesh's own vertices.
void Shell(const Draw& draw, const Style& style, const uint8_t* vertex, size_t count, const uint32_t* index, size_t indices,
           float screenWidth, float screenHeight, std::vector<uint8_t>& outVertex, std::vector<uint32_t>& outIndex);

} // namespace cg::toon
