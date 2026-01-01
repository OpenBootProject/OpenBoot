// GG6G synthetic 5: [instance(2)] point -> 2 points per instance
struct V { float4 pos : SV_Position; float4 c : COLOR; };
[instance(2)]
[maxvertexcount(2)]
void main(point V vin[1], uint gi : SV_GSInstanceID, uint pid : SV_PrimitiveID, inout PointStream<V> o)
{
    V v;
    for (uint i = 0; i < 2; i++) {
        v.pos = vin[0].pos + float4(gi, i, 0, 0);
        v.c = float4(vin[0].c.x, (float)gi, (float)pid, (float)i);
        o.Append(v);
    }
}
