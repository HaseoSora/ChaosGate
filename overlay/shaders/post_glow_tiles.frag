#version 450
// Soft glow: what each square of 16 pixels needs. 1: light, 0.5: only its alpha set back to 1, 0: nothing.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

const int kSize = 2, kReads = kSize + 4, kPoints = 2 * kSize + 4;

// Bezier points of the last pass's spline from half a texel before the square to half a texel past it. The spline stays
// between them.
void Points(vec2 t[kReads], out vec2 p[kPoints])
{
    const int e = kReads - 1;
    p[0] = (t[0] + 23.0 * (t[1] + t[2]) + t[3]) / 48.0;
    p[1] = (9.0 * t[1] + 14.0 * t[2] + t[3]) / 24.0;
    p[2] = (3.0 * t[1] + 8.0 * t[2] + t[3]) / 12.0;
    p[3] = (t[e] + 23.0 * (t[e - 1] + t[e - 2]) + t[e - 3]) / 48.0;
    p[4] = (9.0 * t[e - 1] + 14.0 * t[e - 2] + t[e - 3]) / 24.0;
    p[5] = (3.0 * t[e - 1] + 8.0 * t[e - 2] + t[e - 3]) / 12.0;
    for (int i = 0; i < kSize - 1; i++) {
        p[6 + i * 2] = (2.0 * t[i + 2] + t[i + 3]) / 3.0;
        p[7 + i * 2] = (t[i + 2] + 2.0 * t[i + 3]) / 3.0;
    }
}

void main()
{
    ivec2 at = ivec2(gl_FragCoord.xy) * kSize, last = ivec2(pc.source.xy) - 1;
    // Light, and the scene's level below 0, so that the largest of both counts.
    vec2 across[kPoints][kReads];
    for (int y = 0; y < kReads; y++) {
        vec2 row[kReads], p[kPoints];
        for (int x = 0; x < kReads; x++) {
            vec4 g = texelFetch(copy, clamp(at + ivec2(x, y) - 2, ivec2(0), last), 0);
            row[x] = vec2(max(g.r, max(g.g, g.b)), -g.a);
        }
        Points(row, p);
        for (int i = 0; i < kPoints; i++)
            across[i][y] = p[i];
    }
    vec2 most = vec2(0.0, -1.0);
    for (int i = 0; i < kPoints; i++) {
        vec2 p[kPoints];
        Points(across[i], p);
        for (int j = 0; j < kPoints; j++)
            most = max(most, p[j]);
    }
    float marked = 0.0, hud = 1.0;
    for (int i = 0; i < kSize * kSize; i++) {
        float m = texelFetch(grid, min(at + ivec2(i % kSize, i / kSize), last), 0).r;
        marked = max(marked, m);
        hud = min(hud, m);
    }
    // The last pass leaves out light under 0.001. The margins cover the coarse weights of linear reads.
    bool lit = hud < 0.75 && 1.02 * most.x * pc.look.x * (1.0 - smoothstep(0.14, 0.42, -most.y - 0.001)) > 0.0009;
    outColor = vec4(lit ? 1.0 : marked > 0.25 ? 0.5 : 0.0);
}
