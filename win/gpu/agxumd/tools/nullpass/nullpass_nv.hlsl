// The internal pipeline of a multisample Load / Resolve pass (MSFOLD, agxumd_front.c null_pso with sample count > 1): the 4x Load templates (g3_ms4_ls / g3_ms4_lr) carry no CF table item, so the
// pipeline must have no varyings (msaadec202: with the 1x null pair the derivation refused "the pixel program has varyings, the pack has no CF table item").
float4 vs_null_nv(uint vid : SV_VertexID) : SV_Position { return float4(0.0, 0.0, 0.5, 1.0); }
float4 ps_null_nv() : SV_Target { return float4(0.0, 0.0, 0.0, 0.0); }
