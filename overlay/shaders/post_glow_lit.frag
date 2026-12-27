#version 450
// Soft glow: the picture as it was, for the last pass to read while it draws over it.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

void main() { outColor = texelFetch(copy, ivec2(gl_FragCoord.xy), 0); }
