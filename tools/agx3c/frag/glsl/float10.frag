#version 450
// S1c rung 7: about ten float operations on the varying: add mul mix fma min max abs
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() {
    float s = col.x + col.y;                 // add
    float p = col.z * col.w;                 // mul
    float m = mix(col.x, col.z, 0.25);       // mix (flrp lowered by NIR)
    float f = fma(col.y, col.w, col.x);      // fma
    float lo = min(s, p);                    // min
    float hi = max(m, f);                    // max
    float a = abs(col.x - col.w);            // sub + abs
    c = vec4(lo * 0.5, hi * 0.25, a, s * 0.5 + p * 0.25);
}
