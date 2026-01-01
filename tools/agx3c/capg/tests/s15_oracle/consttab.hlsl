// section 15: a local constant table read with a dynamic index (the Bicubic / Lanczos weight shape: 16 x float4, index from the data) plus a short table that stays a select chain;
// for the interpreter check capg/tests/test_consttab.py (the table goes into the constant-data buffer, binding class 6)
RWByteAddressBuffer i : register(u0);
RWByteAddressBuffer o : register(u1);
static const float4 W[16] = {
  float4(0.0, 1.0, 2.0, 3.0), float4(0.5, 1.5, 2.5, 3.5), float4(-1.0, -2.0, -3.0, -4.0), float4(0.25, 0.125, 0.0625, 0.03125),
  float4(10.0, 20.0, 30.0, 40.0), float4(11.0, 21.0, 31.0, 41.0), float4(12.0, 22.0, 32.0, 42.0), float4(13.0, 23.0, 33.0, 43.0),
  float4(14.0, 24.0, 34.0, 44.0), float4(15.0, 25.0, 35.0, 45.0), float4(16.0, 26.0, 36.0, 46.0), float4(17.0, 27.0, 37.0, 47.0),
  float4(18.0, 28.0, 38.0, 48.0), float4(19.0, 29.0, 39.0, 49.0), float4(100.0, 200.0, 300.0, 400.0), float4(-0.5, -0.25, 7.0, 9.0) };
static const uint S[3] = { 7, 11, 13 };
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint u = i.Load(id.x * 4);
   float4 w = W[u & 15];
   uint b = id.x * 20;
   o.Store4(b, asuint(w));
   o.Store(b + 16, S[u % 3]);
}
