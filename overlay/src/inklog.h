#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

// Inkwell's own log (logs\inkwell-<pid>.log): lights, shading, scenery and shadows with their values. Off until the plugin
// asks for it (CgInkLog).
namespace cg::inklog {

extern std::atomic<bool> g_on;
inline bool On() { return g_on.load(std::memory_order_relaxed); }

void Line(const char* fmt, ...);

// The client's scene light, 0x3C bytes. kind 1 shines from one direction, 2 is a spot, 4 a point.
struct SceneLight {
    float inner, outer, at[3], dir[3], colour[3], intensity, nearest, range;
    uint16_t kind;
    int8_t priority;
};
static_assert(sizeof(SceneLight) == 0x3C);

// The lights a model was given: block is the 0x54 bytes the converter gets.
void Built(const void* block, const SceneLight* lights, size_t count, const float* matrix);

// A character's head was shaded. brightest: which light slot is the brightest now.
struct Head {
    const void* mesh;
    size_t vertices;
    float distance, slots[3], ambient[3];
    int brightest;
    bool sun;
    uint32_t lit;
};
void Shaded(const Head& head, const void* block);

// One map part: where its sun comes from in degrees, -1 for none; the lights burning in the area and on this part; and how many
// cameras back the one in use is, with the share of the models that agree and how far off the nearest camera was.
struct MapPart {
    size_t vertices;
    int sun;
    bool field, indoors, placed;
    int burning, reached, camera;
    float agreed, off;
};
void Scenery(const MapPart& part);
void Shadow(size_t groups, uint32_t opacity, uint32_t fog, uint32_t width, uint32_t height);

} // namespace cg::inklog
