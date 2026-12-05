// GENMIPS (AGX_GG_GENMIPS, bit 48): D3D11 GenerateMips as one box-filter dispatch per (slice, level).  t0 = level k-1 (the whole-chain read state, levels k-1..k-1), u0 = level k (the write state,
// levels_m1 n-1, level field k), b0 = {src w, src h, dst w, dst h}.  One linear-sampler tap at (x + 0.5) / dst w on a clamp sampler, done as four Loads and the bilinear weights: for a source of
// twice the size (the power-of-two chain) the weights are exactly 1/2 and the result is the 2 x 2 box; an odd source (npot) takes Apple's linear tap.
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
cbuffer C : register(b0) { uint4 p; };
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= p.zw))
        return;
    float2 pos = (float2(id.xy) + 0.5) * float2(p.xy) / float2(p.zw) - 0.5;
    float2 fl = floor(pos);
    float2 fr = pos - fl;
    int2 hi = int2(p.xy) - 1;
    int2 a = clamp(int2(fl), int2(0, 0), hi);
    int2 b = clamp(int2(fl) + 1, int2(0, 0), hi);
    float4 r0 = lerp(src.Load(int3(a.x, a.y, 0)), src.Load(int3(b.x, a.y, 0)), fr.x);
    float4 r1 = lerp(src.Load(int3(a.x, b.y, 0)), src.Load(int3(b.x, b.y, 0)), fr.x);
    dst[id.xy] = lerp(r0, r1, fr.y);
}
