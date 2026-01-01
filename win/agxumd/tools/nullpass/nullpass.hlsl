// The internal pipeline of a clear-only render pass (agxumd_front.c null_draw_passes): one degenerate triangle (all three vertices at one point, zero area, rasterises nothing) with the shape of the
// gpubench vs_tri / ps_col pair that is proven on the hardware.  A pass that only clears and stores gets this one draw, so it is built by the generator's draw class (loadAction = Clear, store).
// Built with: dxc -T vs_6_0 -E vs_null / dxc -T ps_6_0 -E ps_null (tools/nullpass/gen_nullpass.py makes the header).
struct VSOut {
    float4 pos : SV_Position;
    float4 col : TEXCOORD0;
    float2 uv  : TEXCOORD1;
    nointerpolation uint inst : TEXCOORD2;
};

VSOut vs_null(uint vid : SV_VertexID) {
    VSOut o;
    o.pos = float4(0.0, 0.0, 0.5, 1.0);
    o.col = float4(0.0, 0.0, 0.0, 0.0);
    o.uv = float2(0.0, 0.0);
    o.inst = 0;
    return o;
}

float4 ps_null(VSOut i) : SV_Target { return i.col; }
