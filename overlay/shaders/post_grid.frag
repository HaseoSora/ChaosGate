#version 450
// Lottes input grid: one bilinear tap of the stored picture per grid texel, as the client resizes its input, decoded
// once here instead of once per tap (CrtsFetch in crt-lottes-fast).
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

const float CRT_GAMMA = 2.4;

float FromSrgb1(float c)
{
    return (c <= 0.04045) ? c * (1.0 / 12.92) : pow(abs(c) * (1.0 / 1.055) + (0.055 / 1.055), CRT_GAMMA);
}

float ToStored1(float c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }

// The stored value of a texel; warp.z says the source view decodes sRGB on read (the swapchain image itself).
vec3 Stored(ivec2 p)
{
    vec3 c = texelFetch(copy, p, 0).rgb;
    return pc.warp.z > 0.5 ? vec3(ToStored1(c.r), ToStored1(c.g), ToStored1(c.b)) : c;
}

void main()
{
    if (pc.grid.x == pc.source.z && pc.grid.y == pc.source.w) {
        // Full resolution: each grid texel is one whole picture pixel.
        vec3 c = texelFetch(copy, ivec2(pc.source.xy + gl_FragCoord.xy), 0).rgb;
        outColor = vec4(pc.warp.z > 0.5 ? c : vec3(FromSrgb1(c.r), FromSrgb1(c.g), FromSrgb1(c.b)), 1.0);
        return;
    }
    // One bilinear tap on the stored values with clamp-to-edge, taken by hand so a decoding view filters the same way.
    vec2 s = pc.source.xy + gl_FragCoord.xy / pc.grid.xy * pc.source.zw - 0.5;
    vec2 i = floor(s);
    vec2 f = s - i;
    ivec2 hi = ivec2(1.0 / pc.grid.zw + 0.5) - 1;
    ivec2 p0 = clamp(ivec2(i), ivec2(0), hi);
    ivec2 p1 = clamp(ivec2(i) + 1, ivec2(0), hi);
    vec3 c = mix(mix(Stored(p0), Stored(ivec2(p1.x, p0.y)), f.x), mix(Stored(ivec2(p0.x, p1.y)), Stored(p1), f.x), f.y);
    outColor = vec4(FromSrgb1(c.r), FromSrgb1(c.g), FromSrgb1(c.b), 1.0);
}
