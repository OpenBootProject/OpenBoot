#version 450
/* GG6G2: the general-vertex-mode twin of agx3c_compile_passthrough_vs(3) for a pixel program that reads location 1 (x, y) and location 2 (z): cell 2 = location 1, location 2 has no cell (0) */
layout(location = 0) in vec4 c0;
layout(location = 1) in vec4 c1;
layout(location = 2) in vec4 c2;
layout(location = 0) out vec4 o1;
layout(location = 1) out vec4 o2;
layout(location = 2) out vec4 o3;
void main() { gl_Position = c0; o1 = c1; o2 = c2; o3 = vec4(0.0); }
