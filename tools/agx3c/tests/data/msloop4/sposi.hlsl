RWByteAddressBuffer u;
float4 main(uint id : SV_SampleIndex) : SV_Target { float2 p = GetRenderTargetSamplePosition(id); u.InterlockedAdd(0, 1); u.InterlockedAdd(4, p.x + p.y); return float4(0.0f, 1.0f, 0.0f, 1.0f); }
