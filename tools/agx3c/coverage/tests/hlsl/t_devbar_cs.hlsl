// GG5SPEC A.5: device memory barriers
RWStructuredBuffer<uint> b : register(u0);
groupshared uint s[64];
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint l : SV_GroupIndex)
{
    s[l] = id.x;
    b[id.x] = l;
    DeviceMemoryBarrierWithGroupSync();
    b[id.x + 1024] = b[id.x ^ 1];
    AllMemoryBarrierWithGroupSync();
    b[id.x + 2048] = s[l ^ 1] + b[id.x ^ 1];
}
