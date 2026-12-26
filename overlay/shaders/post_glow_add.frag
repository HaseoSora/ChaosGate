#version 450
// Soft glow, last pass: the blurred light over the scene. Bright surroundings hold it back. Alpha is 1 again everywhere.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

void main()
{
    vec4 c = texelFetch(copy, ivec2(gl_FragCoord.xy), 0);
    vec2 at = clamp((gl_FragCoord.xy - pc.picture.xy) / 8.0, vec2(0.5), pc.source.xy - 0.5);
    vec4 g = textureLod(grid, at / pc.source.xy, 0.0);
    vec3 light = min(g.rgb * pc.look.x * (1.0 - smoothstep(0.14, 0.42, g.a)), vec3(1.0));
    // A dark scene shows the steps of an 8-bit gradient.
    float lit = c.a < 0.5 || max(light.r, max(light.g, light.b)) < 0.001 ? 0.0 : 1.0;
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;
    vec3 o = clamp(c.rgb + lit * ((1.0 - c.rgb) * light + noise / 255.0), 0.0, 1.0);
    outColor = vec4(pc.look.w > 0.5 ? Decode(o) : o, 1.0);
}
