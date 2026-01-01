#version 450
// s2 S2-3: swapped varyings on the 8-output base (code/c090d9489102e05c): the colour varying carries col.bgra (red and blue swapped); the fragment side reads location 0 unchanged
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 vcol;
void main() { gl_Position = pos; vcol = col.bgra; }
