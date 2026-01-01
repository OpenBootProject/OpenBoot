#version 450
// s2 S2-2: two targets: REFUSED, no capture has a two-target program (E23.5)
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c0;
layout(location = 1) out vec4 c1;
void main() { c0 = col; c1 = col.gbra; }
