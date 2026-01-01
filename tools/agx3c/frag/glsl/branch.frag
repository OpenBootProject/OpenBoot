#version 450
// S1c rung 6: one `if` on a varying component (UNPROVEN in render: no captured fragment program branches, E21.6). The test is an integer compare on the bit pattern:
// float compares have no instruction form in the table (op10602 is RP only); for non-negative floats the bit-pattern order is the float order.
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    if (floatBitsToUint(col.x) > 0x3f000000u)   // col.x > 0.5 for col.x >= 0
        c = vec4(1.0, col.y, 0.0, 1.0);
    else
        c = vec4(0.0, col.z, col.w, 1.0);
}
