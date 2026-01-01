#version 450
// s2 S2-1: a float `<` selects between two values (op10605 cc 3 per component: the select form of fmin). Inputs equal on the compared pair are not required pixels (E23.4: strictness unknown).
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    bool lt = col.r < col.g;
    c = vec4(mix(col.b, 1.0, lt), mix(0.0, col.b, lt), mix(1.0, 0.0, lt), 1.0);
}
