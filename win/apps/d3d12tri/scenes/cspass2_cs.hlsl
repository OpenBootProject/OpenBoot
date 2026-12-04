// compute test 2 (second pass of a 2-pass dispatch): out[tid] = in[tid] + add; in = the UAV the first pass wrote
cbuffer C : register(b0) { uint add; uint scale; };
StructuredBuffer<uint> i : register(t0);
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    o[id.x] = i[id.x] + add;
}
