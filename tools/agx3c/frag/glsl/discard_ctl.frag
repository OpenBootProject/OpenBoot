#version 450
// s2 S2-5: the captured Metal fs_discard (code/5a951114944f4f8a, scene r_discard): `if ((((uint)in.pos.x ^ (uint)in.pos.y) & 4u) != 0u) discard_fragment(); return in.col;`
// The coverage block (copy into U0 with a token, pixwait, cmsk, pixrel) is the capture's; the colour is ours. Re-emits the captured record byte for byte.
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    if ((((uint(gl_FragCoord.x)) ^ (uint(gl_FragCoord.y))) & 4u) != 0u) discard;
    c = col;
}
