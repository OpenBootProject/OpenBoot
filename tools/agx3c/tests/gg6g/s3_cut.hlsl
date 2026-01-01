// GG6G synthetic 3: a cut in the middle (two 3-vertex triangle strips per input line)
struct V { float4 pos : SV_Position; float4 c : COLOR; };
[maxvertexcount(6)]
void main(line V vin[2], inout TriangleStream<V> o)
{
    V v;
    for (int s = 0; s < 2; s++) {
        for (int i = 0; i < 3; i++) {
            v.pos = vin[s].pos + float4(i, s, 0, 0);
            v.c = vin[1 - s].c + float4(0, 0, 0, i);
            o.Append(v);
        }
        o.RestartStrip();
    }
}
