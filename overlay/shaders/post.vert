#version 450
// Fullscreen triangle; viewport and scissor limit it to the picture.
void main()
{
    vec2 p = vec2(float((gl_VertexIndex & 1) * 4 - 1), float((gl_VertexIndex >> 1) * 4 - 1));
    gl_Position = vec4(p, 0.0, 1.0);
}
