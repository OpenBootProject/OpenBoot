// OITCHAIN part B3: a dynamically indexed 32-float local array in a compute kernel (SortAndRenderCS's fDepth[32] shape)
RWBuffer<float> outb : register(u0);
RWBuffer<uint>  idxb : register(u1);
[numthreads(1,1,1)]
void main(uint3 g : SV_GroupID)
{
    float fDepth[32];
    uint n = idxb[g.x] & 31;
    for (uint i = 0; i < n; i++)
        fDepth[i] = outb[i] * 2.0f;
    float s = 0;
    for (uint j = 0; j < n; j++)
        s += fDepth[idxb[j] & 31];
    outb[g.x] = s;
}
