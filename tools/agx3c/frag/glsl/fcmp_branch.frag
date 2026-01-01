#version 450
// s2 S2-1: a float compare feeding a branch: the compare is the same op10605 select with the register constants 1 and 0, its result is tested by the integer flag compare of s1's `branch`
// (UNPROVEN as a combination: E21.6 / E23.4). Inputs equal on the compared pair are not required pixels.
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    if (col.x > col.y)
        c = vec4(1.0, col.z, 0.0, 1.0);
    else
        c = vec4(0.0, col.w, col.z, 1.0);
}
