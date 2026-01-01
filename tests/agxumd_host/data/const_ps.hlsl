// compiler test (tools/agx3c/tests/test_blend.py): a pixel shader that returns a constant colour (the blend arithmetic then has constant sources: the VK_CONST paths of the blend epilogue)
float4 main(float4 pos : SV_Position) : SV_Target0 { return float4(0.5f, 0.25f, 0.75f, 0.5f); }
