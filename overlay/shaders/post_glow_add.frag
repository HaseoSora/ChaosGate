#version 450
// Soft glow, last pass: the blurred light over the scene, not over HUD and windows (post_glow_down.frag). Bright
// surroundings hold it back. Alpha is 1 again.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

// Cubic B-spline in four linear reads: straight steps between the small image's texels show as creases on dark walls.
vec4 Light(vec2 at)
{
    vec2 i = floor(at - 0.5), f = at - 0.5 - i, g = 1.0 - f;
    vec2 a = g * g * g / 6.0, b = 2.0 / 3.0 - 0.5 * f * f * (2.0 - f), d = f * f * f / 6.0, c = 1.0 - a - b - d;
    vec2 near = a + b, far = c + d;
    vec2 lo = clamp(i - 0.5 + b / near, vec2(0.5), pc.source.xy - 0.5) / pc.source.xy;
    vec2 hi = clamp(i + 1.5 + d / far, vec2(0.5), pc.source.xy - 0.5) / pc.source.xy;
    return near.y * (near.x * textureLod(grid, lo, 0.0) + far.x * textureLod(grid, vec2(hi.x, lo.y), 0.0)) +
           far.y * (near.x * textureLod(grid, vec2(lo.x, hi.y), 0.0) + far.x * textureLod(grid, hi, 0.0));
}

void main()
{
    vec4 c = texelFetch(copy, ivec2(gl_FragCoord.xy), 0);
    vec4 g = Light((gl_FragCoord.xy - pc.picture.xy) / 8.0);
    vec3 light = g.rgb * (1.0 - smoothstep(0.14, 0.42, g.a));
    // A lamp fills little of the blur. Lava fills much of it and would hide its dark crust.
    float wide = max(light.r, max(light.g, light.b)) * 20.0;
    light = min(light * pc.look.x / (1.0 + wide * wide * wide), vec3(1.0));
    float lit = c.a < 0.5 || c.a > pc.look.y || max(light.r, max(light.g, light.b)) < 0.001 ? 0.0 : 1.0;
    // A dark scene shows the steps of an 8-bit gradient.
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;
    vec3 o = clamp(c.rgb + lit * ((1.0 - c.rgb) * light + noise / 255.0), 0.0, 1.0);
    outColor = vec4(pc.look.w > 0.5 ? Decode(o) : o, 1.0);
}
