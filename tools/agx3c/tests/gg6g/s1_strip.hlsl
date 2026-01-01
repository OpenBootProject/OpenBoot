// GG6G synthetic 1: static strip (point -> 4-vertex triangle strip), two outputs
struct V { float4 pos : SV_Position; float4 c : COLOR; };
[maxvertexcount(4)]
void main(point V vin[1], inout TriangleStream<V> o)
{
    V v;
    v.c = vin[0].c;
    for (int i = 0; i < 4; i++) {
        v.pos = vin[0].pos + float4(i & 1, i >> 1, 0, 0);
        v.c.w = (float)i;
        o.Append(v);
    }
}
