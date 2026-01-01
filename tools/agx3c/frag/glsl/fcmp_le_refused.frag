#version 450
// s2 S2-1: `<=` REFUSED (the code of the float <= compare is unknown: E23.4)
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() { bool le = col.r <= col.g; c = vec4(mix(0.0, col.b, le), mix(col.b, 1.0, le), 0.5, 1.0); }
