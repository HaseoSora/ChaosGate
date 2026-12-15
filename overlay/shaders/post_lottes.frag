#version 450
// CRT Lottes Fast, ported from libretro slang-shaders crt/shaders/crt-lottes-fast.slang (commit 5abc8374):
// [CRTS] PUBLIC DOMAIN CRT-STYLED SCALAR - 20180120b by Timothy Lottes, adapted for RetroArch by hunterk.
// Unlicense; see third_party/crt-lottes-fast. As the client runs it: MASK 1, TRINITRON_CURVE 0, CRT_GAMMA 2.4,
// 8 taps (as 4 paired fetches), warp and tone on, a bilinear input grid over the picture (post_grid.frag) and
// transparent black outside it.
#extension GL_GOOGLE_include_directive : require
#include "post_common.glsl"

const float MASK = 1.0;
const float CRT_GAMMA = 2.4;

float ToSrgb1(float c) { return (c < 0.0031308 ? c * 12.92 : 1.055 * pow(c, 0.41666) - 0.055); }
vec3 ToSrgb(vec3 c) { return vec3(ToSrgb1(c.r), ToSrgb1(c.g), ToSrgb1(c.b)); }

// Two neighbouring grid texels (texel centres x and x + 1 on row y) weighted wa and wb, in one bilinear fetch. The grid's
// sampler clamps to a transparent black border, as the client samples its resized input.
vec3 CrtsPair(float x, float y, float wa, float wb)
{
    float w = wa + wb;
    return textureLod(grid, vec2(x + wb / max(w, 1e-30), y) / pc.grid.xy, 0.0).rgb * w;
}

float CrtsMax3F1(float a, float b, float c) { return max(a, max(b, c)); }

vec3 CrtsMask(vec2 pos, float dark)
{
    if (MASK == 2.0) {
        vec3 m = vec3(dark, dark, dark);
        float x = fract(pos.x * (1.0 / 3.0));
        if (x < (1.0 / 3.0)) m.r = 1.0;
        else if (x < (2.0 / 3.0)) m.g = 1.0;
        else m.b = 1.0;
        return m;
    } else if (MASK == 1.0) {
        vec3 m = vec3(1.0, 1.0, 1.0);
        float x = fract(pos.x * (1.0 / 3.0));
        if (x < (1.0 / 3.0)) m.r = dark;
        else if (x < (2.0 / 3.0)) m.g = dark;
        else m.b = dark;
        return m;
    } else if (MASK == 3.0) {
        pos.x += pos.y * 2.9999;
        vec3 m = vec3(dark, dark, dark);
        float x = fract(pos.x * (1.0 / 6.0));
        if (x < (1.0 / 3.0)) m.r = 1.0;
        else if (x < (2.0 / 3.0)) m.g = 1.0;
        else m.b = 1.0;
        return m;
    } else {
        return vec3(1.0, 1.0, 1.0);
    }
}

vec3 CrtsFilter(vec2 ipos, vec2 inputSizeDivOutputSize, vec2 halfInputSize, vec2 rcpInputSize, vec2 rcpOutputSize,
                vec2 twoDivOutputSize, float inputHeight, vec2 warp, float thin, float blur, float mask, vec4 tone)
{
    vec2 pos;
    pos = ipos * twoDivOutputSize - vec2(1.0, 1.0);
    pos *= vec2(1.0 + (pos.y * pos.y) * warp.x, 1.0 + (pos.x * pos.x) * warp.y);
    float vin = (1.0 - ((1.0 - clamp(pos.x * pos.x, 0.0, 1.0)) * (1.0 - clamp(pos.y * pos.y, 0.0, 1.0)))) * (0.998 + (0.001 * pc.lottes.w));
    vin = clamp((-vin) * inputHeight + inputHeight, 0.0, 1.0);
    pos = pos * halfInputSize + halfInputSize;
    float y0 = floor(pos.y - 0.5) + 0.5;
    float x0 = floor(pos.x - 1.5) + 0.5;
    float off = pos.y - y0;
    float pi2 = 6.28318530717958;
    float hlf = 0.5;
    float scanA = cos(min(0.5, off * thin) * pi2) * hlf + hlf;
    float scanB = cos(min(0.5, (-off) * thin + thin) * pi2) * hlf + hlf;
    float off0 = pos.x - x0;
    float off1 = off0 - 1.0;
    float off2 = off0 - 2.0;
    float off3 = off0 - 3.0;
    float pix0 = exp2(blur * off0 * off0);
    float pix1 = exp2(blur * off1 * off1);
    float pix2 = exp2(blur * off2 * off2);
    float pix3 = exp2(blur * off3 * off3);
    float pixT = 1.0 / (pix0 + pix1 + pix2 + pix3);
    pixT *= vin;
    scanA *= pixT;
    scanB *= pixT;
    // The slang's eight taps colA0..3 and colB0..3, summed with weights pix0..3, as four pair fetches.
    vec3 rowA = CrtsPair(x0, y0, pix0, pix1) + CrtsPair(x0 + 2.0, y0, pix2, pix3);
    vec3 rowB = CrtsPair(x0, y0 + 1.0, pix0, pix1) + CrtsPair(x0 + 2.0, y0 + 1.0, pix2, pix3);
    vec3 color = rowA * scanA + rowB * scanB;
    color *= CrtsMask(ipos, mask);
    float peak = max(1.0 / (256.0 * 65536.0), CrtsMax3F1(color.r, color.g, color.b));
    vec3 ratio = color * (1.0 / peak);
    peak = peak * (1.0 / (peak * tone.y + tone.z));
    return ratio * peak;
}

void main()
{
    vec2 ipos = gl_FragCoord.xy - pc.picture.xy;
    vec2 source = pc.grid.xy;
    vec2 rcpOutput = 1.0 / pc.picture.zw;
    vec3 c = CrtsFilter(ipos, source * rcpOutput, source * vec2(0.5, 0.5), 1.0 / source, rcpOutput, 2.0 * rcpOutput, source.y,
                        pc.warp.xy, pc.lottes.x, pc.lottes.y, pc.lottes.z, pc.tone);
    // An sRGB frame buffer encodes on write, so ToSrgb and the decode in Write cancel out when nothing is applied between.
    if (pc.look.w > 0.5 && pc.look.y == 1.0 && pc.look.z == 1.0)
        outColor = vec4(clamp(c, 0.0, 1.0), 1.0);
    else
        Write(ToSrgb(c));
}
