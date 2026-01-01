// d3d12scenes discard_alpha (INTEGRATION.md 015): data-dependent discard, Apple's alpha-test frame (oracle CutoutDepthPS / DepthViewerPS): pixels whose interpolated alpha is below 0.5 are discarded, the rest return the colour
float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target0
{
    if (col.a < 0.5)
        discard;
    return col;
}
