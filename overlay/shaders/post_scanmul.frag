#version 450
// post_scanlines.frag as a multiplier for blending (dst * src), for frame buffers stored without sRGB encoding when gain
// and saturation are 1: the same result with no copy.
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
    if (k == 1.0)
        discard;
    outColor = vec4(k, k, k, 1.0);
}
