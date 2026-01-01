#version 450
// s2 S2-3: swapped varyings on the 10-output base (code/4e5e44df53aa4cdc): colour carries col.gbra, the uv varying carries (v, u)
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 2) in vec2 uv;
layout(location = 0) out vec4 vcol;
layout(location = 1) out vec2 vuv;
void main() { gl_Position = pos; vcol = col.gbra; vuv = uv.yx; }
