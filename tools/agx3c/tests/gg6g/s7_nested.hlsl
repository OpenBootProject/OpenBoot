// GG6G2 synthetic 7: Emit inside nested application ifs with merges between them (the state lives in locals: phis at every merge; GG6G's lost writes)
struct V { float4 pos : SV_Position; float4 c : COLOR; };
cbuffer cb : register(b0) { uint4 lim; };
[maxvertexcount(8)]
void main(point V vin[1], uint pid : SV_PrimitiveID, inout PointStream<V> o0)
{
    V v = vin[0];
    if (pid < lim.x) {
        o0.Append(v);
        if (pid < lim.y) { v.c.y = 1; o0.Append(v); }
        else { v.c.y = 4; }
        o0.Append(v);
    }
    v.c.z = 2;
    if (pid < lim.z) o0.Append(v);
}
