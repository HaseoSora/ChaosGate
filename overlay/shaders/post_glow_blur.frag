#version 450
// Soft glow: one direction of a Gaussian blur, two texels a read. source: image size, direction; grid.x: sigma in texels.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

float Weight(float x) { return exp(-0.5 * x * x / (pc.grid.x * pc.grid.x)); }

void main()
{
    vec2 at = gl_FragCoord.xy;
    vec4 sum = textureLod(copy, at / pc.source.xy, 0.0);
    float all = 1.0;
    int pairs = int(ceil(pc.grid.x * 1.25));
    for (int i = 0; i < pairs; i++) {
        float x = float(i * 2 + 1), a = Weight(x), b = Weight(x + 1.0), w = a + b;
        vec2 off = pc.source.zw * (x + b / w);
        sum += w * (textureLod(copy, (at + off) / pc.source.xy, 0.0) + textureLod(copy, (at - off) / pc.source.xy, 0.0));
        all += 2.0 * w;
    }
    outColor = sum / all;
}
