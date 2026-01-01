#version 450
// s2 S2-3: a 2x2 matrix + translation applied to position.xy, read from the TAIL of the vertex buffer (storage buffer at binding 0 = the vertex buffer, U0/8): element 9 = (m00, m10, m01, m11) at byte 0x90,
// element 10 = (tx, ty, 0, 0) at byte 0xa0 (the three vertices of the scene take 9 x 16 bytes). Colour passes through (base code/c090d9489102e05c, 8 outputs).
// NOT a uniform-buffer binding: that has no capture (Q27.1).
layout(std430, binding = 0) readonly buffer VB { vec4 data[]; } vb;
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 vcol;
void main() {
    vec4 m = vb.data[9];
    vec4 t = vb.data[10];
    gl_Position = vec4(m.x * pos.x + m.z * pos.y + t.x, m.y * pos.x + m.w * pos.y + t.y, pos.z, pos.w);
    vcol = col;
}
