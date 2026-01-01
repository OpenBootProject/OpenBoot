cbuffer CB : register(b0) { uint a; uint b; uint c; uint d; };
RWStructuredBuffer<uint> o : register(u0);
[numthreads(256, 1, 1)] void main(uint3 t : SV_DispatchThreadID) { o[t.x] = c; }
