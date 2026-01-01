// test_high_resource_count (Wine d3d11.c) in miniature: separate typed SRV buffers at registers the PSTBUF pixel lowering must leave alone (UAVCS regression 2026-11-30:
// t >= 16 was refused "pixel typed buffer N: no register", and t64..t71 collide with the UAV binding numbers AGX3_PS_UAV_BIND0 + u).
Texture2D<float> tex0 : register(t0);
Texture2D<float> tex1 : register(t49);
Buffer<float> buf0 : register(t50);
Buffer<float> buf1 : register(t66);
Buffer<float> buf2 : register(t99);
SamplerState point_sampler : register(s0);
SamplerState linear_sampler : register(s1);
float4 main() : SV_Target
{
    float4 r = 0;
    r.x = tex0.Sample(point_sampler, 0.5) + tex1.Sample(point_sampler, 0.5);
    r.y = tex0.Sample(linear_sampler, 0.5);
    r.z = buf0.Load(0) + buf1.Load(0) + buf2.Load(0);
    return r;
}
