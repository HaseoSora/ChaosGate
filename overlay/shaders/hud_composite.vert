#version 450
// Fullscreen triangle; the scissor limits it to one HUD rect.
void main()
{
    vec2 p = vec2(float((gl_VertexIndex & 1) * 4 - 1), float((gl_VertexIndex >> 1) * 4 - 1));
    gl_Position = vec4(p, 0.0, 1.0);
}
