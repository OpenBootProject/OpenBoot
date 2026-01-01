// a constant buffer in a compute shader: one more buffer slot
cbuffer P : register(b3) { uint n; float k; };
StructuredBuffer<float> x : register(t5);
RWStructuredBuffer<float> y : register(u2);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x < n) y[id.x] = k * x[id.x];
}
