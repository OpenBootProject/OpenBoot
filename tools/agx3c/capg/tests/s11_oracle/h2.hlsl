StructuredBuffer<uint> i : register(t0); RWStructuredBuffer<float2> o : register(u0);
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) { uint v = i[id.x]; o[id.x] = float2(f16tof32(v), f16tof32(v >> 16)); }
