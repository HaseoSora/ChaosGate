#version 450
// Soft glow, first pass: the bright parts of the picture at an eighth of its size, and how light the scene is around them.
// Alpha of the copy is 1 on the scene, 2/3 on what does not glow itself and 0 on the HUD (mark in ink.cpp).
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

void main()
{
    vec2 at = pc.picture.xy + floor(gl_FragCoord.xy) * 8.0;
    vec2 last = pc.picture.xy + pc.picture.zw - 1.0;
    vec3 light = vec3(0.0);
    float level = 0.0, scene = 0.0;
    for (int i = 0; i < 16; i++) {
        vec4 s = textureLod(copy, min(at + vec2(i & 3, i >> 2) * 2.0 + 1.0, last) * pc.grid.zw, 0.0);
        float in_scene = min(s.a * 1.5, 1.0);
        light += s.rgb * max(s.a * 3.0 - 2.0, 0.0) * smoothstep(0.6, 1.0, max(s.r, max(s.g, s.b)));
        level += dot(s.rgb, vec3(0.299, 0.587, 0.114)) * in_scene;
        scene += in_scene;
    }
    outColor = vec4(light / 16.0, scene > 0.5 ? level / scene : 0.28);
}
