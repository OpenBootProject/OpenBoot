#version 450
// s2 S2-4: own code after the sample: swizzle and a constant scale (rgb * 0.5, alpha kept)
layout(location = 0) in vec2 uv;
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 c;
void main() { vec4 t = texture(tex, uv); c = vec4(t.b * 0.5, t.g * 0.5, t.r * 0.5, t.a); }
