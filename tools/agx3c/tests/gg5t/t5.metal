#include <metal_stdlib>
using namespace metal;
kernel void k_img1d_v(texture1d<float, access::write> t [[texture(0)]], uint tid [[thread_position_in_grid]])
{ t.write(float4(1.0, 2.0, 3.0, 4.0), tid); }
kernel void k_img1d_u(texture1d<uint, access::write> t [[texture(0)]], uint tid [[thread_position_in_grid]])
{ t.write(uint4(1, 2, 3, 4), tid); }
kernel void k_img2da_v(texture2d_array<float, access::write> t [[texture(0)]], uint3 tid [[thread_position_in_grid]])
{ t.write(float4(1.0, 2.0, 3.0, 4.0), tid.xy, tid.z); }
kernel void k_img3d_v(texture3d<float, access::write> t [[texture(0)]], uint3 tid [[thread_position_in_grid]])
{ t.write(float4(1.0, 2.0, 3.0, 4.0), tid); }
kernel void k_img3d_w(texture3d<uint, access::write> t [[texture(0)]], uint3 tid [[thread_position_in_grid]])
{ t.write(uint4(5, 6, 7, 8), tid); }
