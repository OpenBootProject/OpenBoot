#version 450
// s2 S2-4: a second varying next to the texture coordinate: REFUSED (the template overwrites the perspective state and owns slots 1 and 2)
layout(location = 0) in vec2 uv;
layout(location = 1) in vec4 col;
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 c;
void main() { c = texture(tex, uv) * col; }
