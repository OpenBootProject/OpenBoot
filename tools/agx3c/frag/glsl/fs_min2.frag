#version 450
// Metal fs_min2 `return float4(0.25f, 0.5f, 1.0f, 1.0f);` (code/6126c706587cdf67)
layout(location = 0) out vec4 c;
void main() { c = vec4(0.25, 0.5, 1.0, 1.0); }
