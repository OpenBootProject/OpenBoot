#version 450
// S1b1: the varying times a proven constant (0.5), alpha kept
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() { c = vec4(col.rgb * 0.5, col.a); }
