#version 450
// Soft glow: alpha 1 where no light falls. Only alpha is written.
layout(location = 0) out vec4 outColor;

void main() { outColor = vec4(1.0); }
