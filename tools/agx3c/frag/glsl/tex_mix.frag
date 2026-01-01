#version 450
// s2 S2-4: own code after the sample: mix with a constant colour (a quarter of the texel plus three quarters of (1, 0.5, 0))
layout(location = 0) in vec2 uv;
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 c;
void main() { vec4 t = texture(tex, uv); c = vec4(t.rgb * 0.25 + vec3(0.75, 0.375, 0.0), 1.0); }
