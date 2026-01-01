#version 450
// s2 S2-4: own texture coordinates (uv * 2): REFUSED (E23.1)
layout(location = 0) in vec2 uv;
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 c;
void main() { c = texture(tex, uv * 2.0); }
