// GG6G synthetic 6: 4 streams (stream 0 rasterised), data-dependent counts per stream, SO of every stream
struct V { float4 pos : SV_Position; float4 c : COLOR; };
struct P { float4 pos : SV_Position; float4 c : COLOR; };
cbuffer cb : register(b0) { uint4 lim; };
[maxvertexcount(8)]
void main(point V vin[1], uint pid : SV_PrimitiveID, inout PointStream<P> o0, inout PointStream<P> o1, inout PointStream<P> o2, inout PointStream<P> o3)
{
    P v;
    v.pos = vin[0].pos;
    v.c = vin[0].c;
    if (pid < lim.x) o0.Append(v);
    v.c.y = 1;
    if (pid < lim.y) { o1.Append(v); o1.Append(v); }
    v.c.y = 2;
    if (pid < lim.z) o2.Append(v);
    v.c.y = 3;
    if (pid < lim.w) o3.Append(v);
}
