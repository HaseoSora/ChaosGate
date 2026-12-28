#pragma once
#include <cstddef>
#include <cstdint>

#include "inklog.h"
#include "toon.h"

// One calm light per model, as flames and spells change strength every frame.
// The area's main light gives the direction; without one the lights are blended.
namespace cg::steady {

// Lights gets its direction in slot 0 and a mark in that direction's lowest bits. matrix is the model's, seconds any clock.
void Apply(toon::Lights& block, const inklog::SceneLight* lights, size_t count, const float* matrix, double seconds);

enum Kind { kNone, kMain, kBlend };
Kind KindOf(const toon::Lights& block);

// A light adds kFill + kKey * share of its colour. Share is 1 for the main light, 0 for the others.
constexpr float kFill = 0.15f, kKey = 0.35f, kBlendShare = 0.6f;

} // namespace cg::steady
