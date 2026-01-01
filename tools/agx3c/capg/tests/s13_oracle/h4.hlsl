// section 13: GetDimensions of a 2-D texture and of a 2-D array (are the sizes the same hidden words?)
Texture2D<float4> t : register(t0);
Texture2DArray<float4> u : register(t1);
RWStructuredBuffer<uint4> o : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) { uint w, h, w2, h2, n; t.GetDimensions(w, h); u.GetDimensions(w2, h2, n); o[id.x] = uint4(w, h, w2 * 65536 + h2, n); }
