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
    float k = 1.0;
    float w = pc.look.x;
    if (w > 0.0) {
        float phase = abs(fract(uv.y * 224.0 + 0.25) - 0.5) * 2.0;
        float feather = min(224.0 / pc.picture.w, 0.25);
        k = 1.0 - smoothstep(1.0 - w - feather, 1.0 - w + feather, phase) * 0.4;
    }
    // Rows the lines leave alone keep the frame as it is when gain and saturation are 1.
    if (k == 1.0 && pc.look.y == 1.0 && pc.look.z == 1.0)
        discard;
    Write(texelFetch(copy, ivec2(gl_FragCoord.xy), 0).rgb * k);
}
