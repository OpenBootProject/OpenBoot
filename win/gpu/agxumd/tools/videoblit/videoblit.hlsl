// VIDGPU (AGX_GG_VIDGPU, S3a): the D3D11 video processor's NV12 -> RGB pass (agxumd_ddi_video11.c vid11_Blt, agxumd_d11dxgi.c agx_d11_video_blt).  One SV_VertexID triangle (agx_copyblit_vs) covers the
// viewport = the target rectangle; the pixel shader maps the pixel centre into the source rectangle, samples the luma plane (t0, R8_UNORM) and the chroma plane (t1, R8G8_UNORM, half size) with the
// bilinear clamp sampler s0, converts YCbCr -> RGB with the stream's matrix / range and the output's range, and writes the background colour (through the output range) outside the destination rectangle.
// The constants are computed by agx_vid_gpu_params (agxumd_video.c), which the host tests check against the CPU converter (agx_vid_convert):
//   b0 (root constants): map = (ax, ay, bx, by): uv = pos.xy * a + b (pos = SV_Position, the pixel centre; uv normalised over the plane, the same uv serves the half-size chroma plane);
//                        dst = destination rectangle in output pixels (x0, y0, x1, y1); uvr = (lo.x, lo.y, hi.x, hi.y), the half-texel inset of the source rectangle that uv is clamped to
//   b1 (root constants): bg = background (RGBA, in the output's RGB space); yc = (y offset, y scale, chroma scale, alpha opaque); m = (rv, gu, gv, bu); o = (out scale, out bias, 0, 0)
// Built with: dxc -T ps_6_0 -E ps_video (gen_videoblit.sh makes ../../agxumd_videoblit.h); the vertex shader is the copy pipeline's (agx_copyblit_vs).
Texture2D<float4> ty : register(t0);
Texture2D<float4> tc : register(t1);
SamplerState s0 : register(s0);
cbuffer G : register(b0) { float4 map; float4 dst; float4 uvr; };
cbuffer C : register(b1) { float4 bg; float4 yc; float4 m; float4 o; };

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float4 ps_video(VSOut i) : SV_Target
{
    float2 p = i.pos.xy;
    if (p.x < dst.x || p.y < dst.y || p.x >= dst.z || p.y >= dst.w)
        return float4(bg.xyz * o.x + o.y, yc.w > 0.5 ? 1.0 : bg.w);
    float2 uv = clamp(p * map.xy + map.zw, uvr.xy, uvr.zw);
    float y = (ty.SampleLevel(s0, uv, 0.0).x - yc.x) * yc.y;
    float2 c = (tc.SampleLevel(s0, uv, 0.0).xy - float2(0.50196078431, 0.50196078431)) * yc.z;
    float3 rgb = float3(y + m.x * c.y, y - m.y * c.x - m.z * c.y, y + m.w * c.x);
    rgb = saturate(rgb) * o.x + o.y;
    return float4(rgb, 1.0);
}
