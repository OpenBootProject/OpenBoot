RWByteAddressBuffer u;
float4 main(sample float4 position : SV_Position) : SV_Target { u.InterlockedAdd(0, 1); u.InterlockedAdd(4, position.x); return float4(0.0f, 1.0f, 0.0f, 1.0f); }
