#pragma once
#include <cstddef>
#include <cstdint>

// Cleaner shadow shapes on low-poly models: the light angle of a vertex is evened out over the ones around it, so the edge
// of the shadow is one line and not a row of patches.
namespace cg::shapes {

// mesh is the client's (positions +0x08, skin records +0x80, triangles +0x98), normal its posed normals, 3 floats a vertex.
// The first of every 4 floats of colour is the cosine to the light.
void Smooth(const uint8_t* mesh, const float* normal, float* colour, size_t count);

} // namespace cg::shapes
