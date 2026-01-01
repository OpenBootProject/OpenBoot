#version 450
// s2 S2-3: the captured vs_main with position + colour (code/c090d9489102e05c, 8 outputs): o.pos = v.pos; o.col = v.col. Attributes: pos = location 0 (offset 0), col = location 1 (offset 0x10); varying location 0 = col.
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 vcol;
void main() { gl_Position = pos; vcol = col; }
