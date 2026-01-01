#version 450
// s2 S2-5: an arbitrary discard condition (colour dependent): REFUSED (E23.6)
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    if (col.r > 0.5) discard;
    c = col;
}
