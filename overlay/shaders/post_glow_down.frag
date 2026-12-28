#version 450
// Soft glow, first pass: the bright parts at an eighth of the size, and how light the scene is around them.
// Alpha: 254/255 scene, 2/3 does not glow itself, 0 HUD (mark in ink.cpp), more than look.y the client's own windows.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"
// 0 where all is scene or window, 1 where all is HUD, else 0.5.
layout(location = 1) out float marked;

void main()
{
    vec2 at = pc.picture.xy + floor(gl_FragCoord.xy) * 8.0;
    vec2 last = pc.picture.xy + pc.picture.zw - 1.0;
    vec3 light = vec3(0.0);
    float level = 0.0, scene = 0.0, least = 1.0, most = 0.0;
    for (int i = 0; i < 16; i++) {
        vec4 s = textureLod(copy, min(at + vec2(i & 3, i >> 2) * 2.0 + 1.0, last) * pc.grid.zw, 0.0);
        least = min(least, s.a);
        most = max(most, s.a);
        float in_scene = s.a > pc.look.y ? 0.0 : min(s.a * 1.5, 1.0);
        light += s.rgb * in_scene * clamp((s.a - 2.0 / 3.0) * 3.04, 0.0, 1.0) * smoothstep(0.6, 1.0, max(s.r, max(s.g, s.b)));
        level += dot(s.rgb, vec3(0.299, 0.587, 0.114)) * in_scene;
        scene += in_scene;
    }
    outColor = vec4(light / 16.0, scene > 0.5 ? level / scene : 0.28);
    marked = least > 0.995 ? 0.0 : most < 0.1 ? 1.0 : 0.5;
}
