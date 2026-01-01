#version 450
// s2 S2-3: the captured vs_main of r_tri (code/8fa00e6ba853a9fe): `o.pos = v[vid].pos`. Attribute 0 = Vtx.pos (offset 0). Re-emits the captured record byte for byte.
layout(location = 0) in vec4 pos;
void main() { gl_Position = pos; }
