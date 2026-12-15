#version 450
// Preset input: the picture resized to the grid, one bilinear tap of the stored values per texel, written as stored
// (RetroArch shaders read gamma-encoded input).
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

float ToStored1(float c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }

// warp.z: the source view decodes sRGB on read (the swapchain image itself).
vec3 Stored(ivec2 p)
{
    vec3 c = texelFetch(copy, p, 0).rgb;
    return pc.warp.z > 0.5 ? vec3(ToStored1(c.r), ToStored1(c.g), ToStored1(c.b)) : c;
}

void main()
{
    if (pc.grid.x == pc.source.z && pc.grid.y == pc.source.w) {
        outColor = vec4(Stored(ivec2(pc.source.xy + gl_FragCoord.xy)), 1.0);
        return;
    }
    vec2 s = pc.source.xy + gl_FragCoord.xy / pc.grid.xy * pc.source.zw - 0.5;
    vec2 i = floor(s);
    vec2 f = s - i;
    ivec2 hi = ivec2(1.0 / pc.grid.zw + 0.5) - 1;
    ivec2 p0 = clamp(ivec2(i), ivec2(0), hi);
    ivec2 p1 = clamp(ivec2(i) + 1, ivec2(0), hi);
    outColor = vec4(mix(mix(Stored(p0), Stored(ivec2(p1.x, p0.y)), f.x), mix(Stored(ivec2(p0.x, p1.y)), Stored(p1), f.x), f.y), 1.0);
}
