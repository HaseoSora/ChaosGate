#version 450
// Soft glow: squares of 16 pixels over the picture, only those of one class (post_glow_tiles.frag).
layout(set = 0, binding = 2) uniform sampler2D tiles;
// Post in post_common.glsl. grid.x: squares in a row, grid.y: the class to draw.
layout(push_constant) uniform Post {
    vec4 picture;
    layout(offset = 32) vec4 grid;
} pc;

void main()
{
    int corner = gl_VertexIndex % 6, at = gl_VertexIndex / 6, wide = int(pc.grid.x);
    ivec2 tile = ivec2(at % wide, at / wide);
    vec2 p = vec2(tile + ivec2(corner == 1 || corner == 2 || corner == 4, corner == 2 || corner > 3)) * 16.0;
    bool drawn = abs(texelFetch(tiles, tile, 0).r - pc.grid.y) < 0.25;
    gl_Position = vec4(drawn ? min(p / pc.picture.zw, 1.0) * 2.0 - 1.0 : vec2(0.0), 0.0, 1.0);
}
