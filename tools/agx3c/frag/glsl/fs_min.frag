#version 450
// the captured Metal source fs_min / fs_const: `return float4(1.0f, 0.5f, 0.25f, 1.0f);` (code/691bc61bec028d0a)
layout(location = 0) out vec4 c;
void main() { c = vec4(1.0, 0.5, 0.25, 1.0); }
