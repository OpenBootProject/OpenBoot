#version 450
// s2 S2-4: the captured fs_tex `t.sample(s, in.uv)` (code/a5be49b55f4dc6b1, 27 scenes: every format of r_tex_* / r_texf_* / r3_tex_*: the code is the same, the descriptors differ): the staging
// (interpolation of uv, f32mul into U0 / U1) and the sample are a captured template; our code only packs the result. Re-emits the captured record byte for byte.
layout(location = 0) in vec2 uv;
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 c;
void main() { c = texture(tex, uv); }
