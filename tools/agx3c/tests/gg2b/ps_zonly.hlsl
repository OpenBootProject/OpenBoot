// ZONLYPIPE: SV_Position.z alone (oracle zo.metal: op2559 R0, #0x60, #0x0)
float4 main(float4 pos : SV_Position) : SV_Target { return float4(pos.z, 0, 0, 1); }
