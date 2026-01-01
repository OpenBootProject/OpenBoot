#version 450
// Metal fs_front `ff ? green : red` (code/4af078dad9100bc9)
layout(location = 0) out vec4 c;
void main() { c = gl_FrontFacing ? vec4(0.0, 1.0, 0.0, 1.0) : vec4(1.0, 0.0, 0.0, 1.0); }
