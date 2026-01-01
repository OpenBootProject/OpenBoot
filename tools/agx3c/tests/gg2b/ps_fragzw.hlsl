// GG2B B.4: gl_FragCoord.z / .w (probes/tex fs_pos): z = op2559 #1, w = op2559 #0 (1 / w_clip; D3D's SV_Position.w is its reciprocal)
float4 main(float4 pos : SV_Position) : SV_Target { return float4(pos.z, 1.0 / pos.w, 0, 1); }
