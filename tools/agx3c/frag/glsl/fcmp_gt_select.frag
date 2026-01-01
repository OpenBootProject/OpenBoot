#version 450
// s2 S2-1: a float `>` selects between two values (op10605 cc 7 per component: the select form of fmax). Inputs equal on the compared pair are not required pixels (E23.4).
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    bool gt = col.r > col.g;
    c = vec4(mix(0.0, col.b, gt), mix(col.b, 1.0, gt), mix(1.0, 0.0, gt), 1.0);
}
