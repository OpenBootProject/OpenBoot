// INTEGRATION.md 015 (gpubench vs_draw, M2-PREP 58): umod / udiv of a component of a constant-buffer vector, by a constant and by another component
cbuffer P : register(b0) { uint4 drawIndex; };
float4 main(uint vid : SV_VertexID) : SV_Position
{
    uint cx = drawIndex.x % 100u, cy = drawIndex.x / 100u, cz = drawIndex.x % drawIndex.y;
    return float4(cx * 0.01, cy * 0.01, cz * 0.01, 1.0) + vid;
}
