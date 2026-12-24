#pragma once
#include <cstddef>
#include <cstdint>

#include "inklog.h"
#include "toon.h"

// One calm light per model. The strength of a flame, lamp or spell jumps between frames, so the shading must not follow
// whichever light is strongest: the area's main light gives the direction, and without one the lights are blended. The result
// glides, and flicker is softened.
namespace cg::steady {

// Lights gets its direction in slot 0 and a mark in that direction's lowest bits. matrix is the model's, seconds any clock.
void Apply(toon::Lights& block, const inklog::SceneLight* lights, size_t count, const float* matrix, double seconds);

enum Kind { kNone, kMain, kBlend };
Kind KindOf(const toon::Lights& block);

// A light adds kFill + kKey * share of its colour to a model. The main light has share 1 and the lights beside it 0.
constexpr float kFill = 0.15f, kKey = 0.35f, kBlendShare = 0.6f;

} // namespace cg::steady
