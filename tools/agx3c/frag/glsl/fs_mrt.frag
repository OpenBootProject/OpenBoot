#version 450
// Metal fs_mrt (code/1bc338a786cde5ef, scene r_mrt4): c0 = in.col; c1 = in.col.gbra; c2 = float4(in.uv, 0.25, 1); c3 = float4(0.1, 0.2, 0.3, 0.4); four rgba8 targets.
// c3's constants are not packflt codes: compile with --consts uniform (U0..U3, ascending by value: the capture's shape)
layout(location = 0) in vec4 col;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec4 c0;
layout(location = 1) out vec4 c1;
layout(location = 2) out vec4 c2;
layout(location = 3) out vec4 c3;
void main() {
    c0 = col;
    c1 = col.gbra;
    c2 = vec4(uv, 0.25, 1.0);
    c3 = vec4(0.1, 0.2, 0.3, 0.4);
}
