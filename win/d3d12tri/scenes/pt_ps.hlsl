// d3d12scenes: scene pstab (CAPTURE-G-COMPILER.md section 16): a local constant table with a dynamic index in a PIXEL shader that also reads root CBV b0: the compiler puts the table into the
// constant-data buffer at the free pixel CBV slot b1 (U6/8; the generator places the words in the constants pool). Vertical bands of 4 pixels, colour = W[band % 16] * tint.
cbuffer C : register(b0) { float4 tint; };
static const float4 W[16] = {
  float4(0.0, 1.0, 0.5, 1.0), float4(0.0625, 0.125, 0.1875, 1.0), float4(0.3125, 0.375, 0.4375, 1.0), float4(0.5625, 0.625, 0.6875, 1.0),
  float4(0.8125, 0.875, 0.9375, 1.0), float4(1.0, 0.0, 0.0, 1.0), float4(0.0, 1.0, 0.0, 1.0), float4(0.0, 0.0, 1.0, 1.0),
  float4(0.25, 0.5, 0.75, 1.0), float4(0.75, 0.5, 0.25, 1.0), float4(0.1, 0.2, 0.3, 1.0), float4(0.9, 0.8, 0.7, 1.0),
  float4(0.33, 0.66, 0.99, 1.0), float4(0.125, 0.25, 0.375, 1.0), float4(0.625, 0.75, 0.875, 1.0), float4(0.05, 0.15, 0.25, 1.0) };
float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target0 { return W[((uint)pos.x >> 2) & 15] * tint * col; }
