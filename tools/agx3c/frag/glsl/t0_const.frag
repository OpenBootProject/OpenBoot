#version 450
// s1 rung 1: the colour of the hand-written spike s1_t0_const_own (0.0, 0.75, 1.0, 1.0) -> rgba8 00 bf ff ff
layout(location = 0) out vec4 c;
void main() { c = vec4(0.0, 0.75, 1.0, 1.0); }
