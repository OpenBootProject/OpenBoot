#version 450
// s2 S2-5: own bit test: `& 8u` instead of `& 4u` (the shift immediate of the captured block's op17195 changes from #0x2 to #0x3: the design's r4 hypothesis)
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    if ((((uint(gl_FragCoord.x)) ^ (uint(gl_FragCoord.y))) & 8u) != 0u) discard;
    c = col;
}
