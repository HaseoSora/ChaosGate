#version 450
// Preset output: the chain's image covers the picture rect one to one and holds stored values.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy - pc.picture.xy);
    if (any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, ivec2(pc.picture.zw))))
        discard;
    vec3 c = texelFetch(copy, p, 0).rgb;
    outColor = vec4(pc.look.w > 0.5 ? Decode(c) : c, 1.0);
}
