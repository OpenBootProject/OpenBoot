#version 450
/* GG6F: the general-vertex-mode twin of agx3c_compile_passthrough_vs(3): three float4 cells, cell 0 = position */
layout(location = 0) in vec4 c0;
layout(location = 1) in vec4 c1;
layout(location = 2) in vec4 c2;
layout(location = 0) out vec4 o1;
layout(location = 1) out vec4 o2;
out gl_PerVertex { vec4 gl_Position; };      /* only the position: the point size member would be copied out undefined and then zeroed (DYNIDX is unconditional) */
void main() { gl_Position = c0; o1 = c1; o2 = c2; }
