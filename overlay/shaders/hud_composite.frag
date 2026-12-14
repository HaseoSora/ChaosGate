#version 450
// The game's Basic scanlines on the premultiplied HUD layer: 224 lines over the picture, 40% darker across a line
// width of the thickness, then saturation and gain, in the frame buffer's gamma space.
layout(set = 0, binding = 0) uniform sampler2D hud;
layout(push_constant) uniform Look {
    vec4 picture; // y, height, srgb, unused
    vec4 look;    // thickness, gain, saturation, unused
} pc;
layout(location = 0) out vec4 outColor;

vec3 Encode(vec3 c)
{
    return mix(1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, c * 12.92, lessThanEqual(c, vec3(0.0031308)));
}

vec3 Decode(vec3 c)
{
    return mix(pow((c + 0.055) / 1.055, vec3(2.4)), c / 12.92, lessThanEqual(c, vec3(0.04045)));
}

void main()
{
    vec4 p = texelFetch(hud, ivec2(gl_FragCoord.xy), 0);
    if (p.a <= 0.0)
        discard;
    vec3 c = clamp(p.rgb / p.a, 0.0, 1.0);
    bool srgb = pc.picture.z > 0.5;
    if (srgb)
        c = Encode(c);
    float w = pc.look.x;
    if (w > 0.0) {
        float y = (gl_FragCoord.y - pc.picture.x) / pc.picture.y * 224.0;
        float phase = abs(fract(y + 0.25) - 0.5) * 2.0;
        float feather = min(224.0 / pc.picture.y, 0.25);
        c *= 1.0 - smoothstep(1.0 - w - feather, 1.0 - w + feather, phase) * 0.4;
    }
    float luma = dot(c, vec3(0.299, 0.587, 0.114));
    c = clamp(mix(vec3(luma), c, pc.look.z) * pc.look.y, 0.0, 1.0);
    if (srgb)
        c = Decode(c);
    outColor = vec4(c * p.a, p.a);
}
