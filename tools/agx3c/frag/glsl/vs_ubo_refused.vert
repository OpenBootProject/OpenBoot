#version 450
// s2 S2-3: a real uniform-buffer binding: REFUSED (Q27.1: no capture of the ESL of a vertex `constant` buffer binding)
layout(binding = 1) uniform U { vec4 scale; } u;
layout(location = 0) in vec4 pos;
void main() { gl_Position = pos * u.scale; }
