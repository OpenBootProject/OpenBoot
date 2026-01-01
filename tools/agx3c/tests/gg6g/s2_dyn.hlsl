// GG6G synthetic 2: data-dependent Emit count (0..5 vertices of a line strip, from the input)
struct V { float4 pos : SV_Position; float4 c : COLOR; };
[maxvertexcount(5)]
void main(triangle V vin[3], uint pid : SV_PrimitiveID, inout LineStream<V> o)
{
    uint n = asuint(vin[0].c.x) % 6u;
    V v;
    for (uint i = 0; i < n; i++) {
        v.pos = vin[i % 3].pos;
        v.c = float4(vin[1].c.xy, (float)pid, (float)i);
        o.Append(v);
    }
}
