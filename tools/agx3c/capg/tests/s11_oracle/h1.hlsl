StructuredBuffer<float2> i : register(t0); RWStructuredBuffer<uint> o : register(u0);
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) { float2 v = i[id.x]; o[id.x] = f32tof16(v.x) | (f32tof16(v.y) << 16); }
