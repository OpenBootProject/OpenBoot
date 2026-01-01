// section 16: a pixel shader with local constant tables read with a dynamic index (the Lanczos / Bicubic PS shape: four float[16] tables, one index) plus one CBV (b0);
// the tables go into the constant-data buffer at the free pixel CBV slot b1 (U6/8). Interpreter check: capg/tests/test_pstab.py
cbuffer CB0 : register(b0) { float2 kScale; };
static const float4 W[16] = {
  float4(0.0, 1.0, 0.5, 0.25), float4(0.0625, 0.125, 0.1875, 0.25), float4(0.3125, 0.375, 0.4375, 0.5), float4(0.5625, 0.625, 0.6875, 0.75),
  float4(0.8125, 0.875, 0.9375, 1.0), float4(1.0, 0.0, 0.0, 1.0), float4(0.0, 1.0, 0.0, 1.0), float4(0.0, 0.0, 1.0, 1.0),
  float4(0.25, 0.5, 0.75, 1.0), float4(0.75, 0.5, 0.25, 0.0), float4(0.1, 0.2, 0.3, 0.4), float4(0.9, 0.8, 0.7, 0.6),
  float4(0.33, 0.66, 0.99, 0.5), float4(0.125, 0.25, 0.375, 0.5), float4(0.625, 0.75, 0.875, 1.0), float4(0.05, 0.15, 0.25, 0.35) };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
   uint i = (uint)(frac(uv.x * kScale.x) * 16.0);
   return W[i];
}
