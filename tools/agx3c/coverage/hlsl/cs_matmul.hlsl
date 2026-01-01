// own: tiled 16x16 matrix multiply
StructuredBuffer<float> A : register(t0);
StructuredBuffer<float> B : register(t1);
RWStructuredBuffer<float> C : register(u0);
cbuffer P : register(b0) { uint N; };
groupshared float ta[16][16];
groupshared float tb[16][16];
[numthreads(16, 16, 1)]
void CSMain(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    uint row = gid.y * 16 + tid.y, col = gid.x * 16 + tid.x;
    float acc = 0;
    for (uint t = 0; t < N / 16; t++) {
        ta[tid.y][tid.x] = A[row * N + t * 16 + tid.x];
        tb[tid.y][tid.x] = B[(t * 16 + tid.y) * N + col];
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint k = 0; k < 16; k++) acc += ta[tid.y][k] * tb[k][tid.x];
        GroupMemoryBarrierWithGroupSync();
    }
    C[row * N + col] = acc;
}
