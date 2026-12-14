#version 450
// The client's Basic scanlines (present.wgsl): 224 lines over the picture, 40% darker across a line width of the
// thickness, in the frame buffer's gamma space.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

void main()
{
    vec2 uv = (gl_FragCoord.xy - pc.picture.xy) / pc.picture.zw;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
        discard;
    vec3 c = texelFetch(copy, ivec2(gl_FragCoord.xy), 0).rgb;
    float w = pc.look.x;
    if (w > 0.0) {
        float phase = abs(fract(uv.y * 224.0 + 0.25) - 0.5) * 2.0;
        float feather = min(224.0 / pc.picture.w, 0.25);
        c *= 1.0 - smoothstep(1.0 - w - feather, 1.0 - w + feather, phase) * 0.4;
    }
    Write(c);
}
