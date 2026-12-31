#pragma once
#include <cstddef>
#include <cstdint>

// Light of flames and spells for every point of the picture, with shadows. Drawn through the client's own renderer right after
// its ground shadows, so the HUD is not lit. Off until a plugin calls CgToonLight.
namespace cg::light {

// Set by the plugin (CgToonLight).
struct Style {
    uint32_t on, shadows;
    float air;  // how much the air around a light glows, 0 to 1
};

// Called by shadow::Install; image is the client's base.
void Install(uint64_t image);
bool On();
// True while the light is drawn here, so the scenery needs none in its colours.
bool Drawing();
// The camera of this frame's map parts, 12 floats, and the matrix from one of them to the screen.
void Camera(const float* camera, const float* clip);

// A part of a character with its points on the screen, 4 floats each: it throws a shadow.
void Body(const void* mesh, const float* clip, const float* screen, size_t count);
// A part drawn again as it was.
void Still(const float* clip);

// What the client hands to its shadow pass.
struct Frame {
    void* const* device;
    void* const* queue;
    void* encoder;
    void* const* colour;  // views; the first word is the counted object
    void* const* depth;
    uint32_t width, height, scale;
    float stretch;
};
void Draw(const Frame& frame);
// Releases the client's objects, else its device outlives the window. Render thread.
void End();

} // namespace cg::light
