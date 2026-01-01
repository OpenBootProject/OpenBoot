// Wine's draw_color_quad pixel shader (d3d11.c ps_color_code): the colour from a constant buffer
cbuffer cb : register(b0) { float4 color; };
float4 main() : SV_TARGET { return color; }
