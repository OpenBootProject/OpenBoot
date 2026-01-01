// INTEGRATION 020: the shape of gpubench ps_alu (the first compiled pixel program with control flow that ran on the M5, and it hung the GPU: M2-PREP 63):
// a loop with a CBV trip count around sin / cos. Apple's pixwait #1 #0x200 comes before the guard if; ours came after the loop.
cbuffer Globals : register(b0) { float4 tint; float4 xf0, xf1, xf2, xf3; float4 params; };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD1) : SV_Target {
    float v = uv.x, w = uv.y;
    int n = (int)params.x;
    for (int k = 0; k < n; k++) {
        v = v * 0.97 + sin(w + k * 0.05) * 0.03;
        w = w * 0.97 + cos(v + k * 0.07) * 0.03;
    }
    return float4(saturate(v * 2.0), saturate(w * 2.0), 0.5, 1.0);
}
