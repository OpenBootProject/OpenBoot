#version 450
// s2 S2-6: the vertex half of the both-ours pair: the spike body (position.xy scaled by position.z) on the 8-output base (code/c090d9489102e05c, scene r_vary), colour passes through.
// Pair partner: the s1 fragment product vary_swizzle (reads varying location 0, components x y z w = slots 1..4; set 359 passed on hardware).
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 vcol;
void main() { gl_Position = vec4(pos.xy * pos.z, pos.z, pos.w); vcol = col; }
