#version 450
// s2 S2-1: `==` REFUSED (E23.4)
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() { bool eq = col.r == col.g; c = vec4(mix(0.0, col.b, eq), mix(col.b, 1.0, eq), 0.5, 1.0); }
