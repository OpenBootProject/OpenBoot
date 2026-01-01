RWTexture2D<float4> t : register(u0);
RWByteAddressBuffer r : register(u1);
RWBuffer<uint> b : register(u2);
[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID)
{
   uint w, h, n, m;
   t.GetDimensions(w, h);
   r.GetDimensions(n);
   b.GetDimensions(m);
   t[uint2(0, 0)] = float4(w, h, n, m);
}
