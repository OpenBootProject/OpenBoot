#version 450
// s2 S2-2: four targets, a different function per target (all constants are packflt codes: no uniforms): c0 = col.bgra, c1 = (uv, 0.75, 1), c2 = col.gbra, c3 = (0.25, 0.5, 0.75, 1)
layout(location = 0) in vec4 col;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec4 c0;
layout(location = 1) out vec4 c1;
layout(location = 2) out vec4 c2;
layout(location = 3) out vec4 c3;
void main() {
    c0 = col.bgra;
    c1 = vec4(uv, 0.75, 1.0);
    c2 = col.gbra;
    c3 = vec4(0.25, 0.5, 0.75, 1.0);
}
