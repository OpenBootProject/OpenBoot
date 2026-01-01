// GG6G synthetic 4: adjacency input (triangle with adjacency -> one triangle, the adjacent vertices in an output)
struct V { float4 pos : SV_Position; float4 c : COLOR; };
struct O { float4 pos : SV_Position; float4 c : COLOR; float4 adj : TEXCOORD0; };
[maxvertexcount(3)]
void main(triangleadj V vin[6], uint pid : SV_PrimitiveID, inout TriangleStream<O> o)
{
    O v;
    for (int i = 0; i < 3; i++) {
        v.pos = vin[2 * i].pos;
        v.c = vin[2 * i].c;
        v.adj = float4(vin[2 * i + 1].pos.xy, vin[2 * i + 1].c.x, (float)pid);
        o.Append(v);
    }
}
