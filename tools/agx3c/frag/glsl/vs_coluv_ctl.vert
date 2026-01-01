#version 450
// s2 S2-3: the captured vs_main with position + colour + uv (code/4e5e44df53aa4cdc, 10 outputs, scene r_mrt4): o.pos = v.pos; o.col = v.col; o.uv = v.uv.
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 2) in vec2 uv;
layout(location = 0) out vec4 vcol;
layout(location = 1) out vec2 vuv;
void main() { gl_Position = pos; vcol = col; vuv = uv; }
