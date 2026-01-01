// d3d12scenes psloop (INTEGRATION.md 020): a pixel shader with a loop whose trip count is a root CBV value (tint.x = 8), the control-flow shape of gpubench ps_alu
// (guard if, loop push, break, back edge) without sin / cos and at 64x64: the small hardware test of a pixel program with control flow before alu_1080p.
cbuffer C : register(b0) { float4 tint; };
float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target0
{
    float v = col.r, w = col.g;
    int n = (int)tint.x;
    for (int k = 0; k < n; k++) {
        v = v * 0.75 + w * 0.25;
        w = w * 0.5 + 0.125;
    }
    return float4(v, w, col.b, 1.0);
}
