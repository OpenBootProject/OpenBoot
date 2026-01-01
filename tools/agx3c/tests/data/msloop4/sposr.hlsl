RWByteAddressBuffer u;
float4 main() : SV_Target { float2 p = GetRenderTargetSamplePosition(0); u.InterlockedAdd(0, 1); u.InterlockedAdd(4, p.x + p.y); return float4(0.0f, 1.0f, 0.0f, 1.0f); }
