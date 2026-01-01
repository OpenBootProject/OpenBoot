#version 450
// Metal fs_pos `float4(p.x / 64, p.y / 64, .25, 1)` with p = [[position]] (code/b350b6bfe17f3b02)
layout(location = 0) out vec4 c;
void main() { c = vec4(gl_FragCoord.x / 64.0, gl_FragCoord.y / 64.0, 0.25, 1.0); }
