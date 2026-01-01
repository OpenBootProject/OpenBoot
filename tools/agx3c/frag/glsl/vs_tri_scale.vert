#version 450
// s2 S2-3: the design's spike: position.xy scaled by position.z (the listing ./scratch/agxgen/s2/spike-offline/s2_vs_spike_own.vs.s)
layout(location = 0) in vec4 pos;
void main() { gl_Position = vec4(pos.xy * pos.z, pos.z, pos.w); }
