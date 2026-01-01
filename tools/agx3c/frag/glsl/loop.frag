#version 450
// S1c rung 6: a small constant-trip loop (UNPROVEN in render, E21.6): four Horner steps
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    float a = col.w;
    for (int i = 0; i < 4; i++)
        a = a * col.x + col.y;
    c = vec4(a, col.z, col.x, 1.0);
}
