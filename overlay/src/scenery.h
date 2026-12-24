#pragma once
#include <cstddef>
#include <cstdint>

// Coloured shade for models the client does not light: scenery, whose light is stored in its vertex colours.
namespace cg::scenery {

// Set by the plugin (CgToonScenery); 0 to 1.
struct Style {
    uint32_t on;
    float shade;  // how blue dark places are
    float lift;   // how much brighter dark places are
    float warm;   // how warm lit places are
};

// What a vertex colour is multiplied by, by its brightest channel (0 to 255).
struct Table {
    float rgb[256][3];
};
void Fill(const Style& style, Table& table);

// vertex is 0x44 bytes each. Only multiplies: black stays black, so glows drawn on black keep their edges.
void Shade(const Table& table, uint8_t* vertex, size_t count);

// Called for every finished unlit model part.
void Part(uint8_t* vertex, size_t count, uint32_t params);
void SetReady();

} // namespace cg::scenery
