// Shared by the post filter shaders. The copy holds the frame buffer's values as stored (sRGB-encoded); look.w says
// whether the frame buffer encodes on write, so the result is decoded before it is written.
layout(set = 0, binding = 0) uniform sampler2D copy;
// Lottes input grid, linear (post_grid.frag).
layout(set = 0, binding = 1) uniform sampler2D grid;
layout(push_constant) uniform Post {
    vec4 picture; // output rect: x, y, w, h in frame buffer pixels
    vec4 source;  // picture rect read from the copy
    vec4 grid;    // input grid w, h; 1 / copy w, 1 / copy h
    vec4 lottes;  // INPUT_THIN, INPUT_BLUR, INPUT_MASK, CORNER
    vec4 tone;    // CrtsTone
    vec4 look;    // thickness, gain, saturation, srgb
    vec4 warp;    // warp x, warp y; z: the source view decodes sRGB (post_grid.frag)
} pc;
layout(location = 0) out vec4 outColor;

vec3 Decode(vec3 c)
{
    return mix(pow((c + 0.055) / 1.055, vec3(2.4)), c / 12.92, lessThanEqual(c, vec3(0.04045)));
}

void Write(vec3 c)
{
    float luma = dot(c, vec3(0.299, 0.587, 0.114));
    c = clamp(mix(vec3(luma), c, pc.look.z) * pc.look.y, 0.0, 1.0);
    if (pc.look.w > 0.5)
        c = Decode(c);
    outColor = vec4(c, 1.0);
}
