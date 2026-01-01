// The internal pipeline of a copy into a compressed (rendered) texture (agxumd_front.c blit_copy, DWMCOPY.md): one triangle from SV_VertexID that covers the viewport, and a pixel shader that
// samples t0 at the interpolated coordinate with s0 (point, clamp).  The front sets the viewport to the whole source placed at the copy's offset (x = dst_x - box.left, w = source width), so the
// pixel at destination (X, Y) samples source texel (X - x, Y - y); the scissor is the destination box.
// Built with: dxc -T vs_6_0 -E vs_copy / dxc -T ps_6_0 -E ps_copy (gen_copyblit.py makes agxumd_copyblit.h).
Texture2D<float4> t0 : register(t0);
SamplerState s0 : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs_copy(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);      // (0,0) (2,0) (0,2): the triangle covers [0,1]^2 of the viewport
    o.uv = p;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    return o;
}

float4 ps_copy(VSOut i) : SV_Target { return t0.SampleLevel(s0, i.uv, 0.0); }
