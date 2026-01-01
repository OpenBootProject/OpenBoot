RWBuffer<float> f : register(u0);
RWBuffer<uint4> q : register(u1);
Buffer<uint> s : register(t0);
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID)
{
   f[id.x] = f[id.x] + 1.0f;
   q[id.x] = uint4(id.x, s[id.x], 3, 4);
}
