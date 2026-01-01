RWByteAddressBuffer u;
float4 main(uint id : SV_SampleIndex) : SV_Target { u.InterlockedAdd(0, 1); return float4(0.0f, 1.0f, 0.0f, 1.0f); }
