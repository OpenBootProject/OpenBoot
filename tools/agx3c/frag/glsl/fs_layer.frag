#version 450
// Metal fs_layer `float4(.2, .9, .4, 1)` (code/6a06918f9959eaaf): constants that are not packflt codes, read from uniforms U0..U2 (compile with --consts uniform)
layout(location = 0) out vec4 c;
void main() { c = vec4(0.2, 0.9, 0.4, 1.0); }
