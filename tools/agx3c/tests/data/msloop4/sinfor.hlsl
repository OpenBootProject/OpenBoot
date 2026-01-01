RWByteAddressBuffer u;
float4 main() : SV_Target { uint n = GetRenderTargetSampleCount(); u.InterlockedAdd(0, 1); u.InterlockedAdd(4, n); return float4(0.0f, 1.0f, 0.0f, 1.0f); }
