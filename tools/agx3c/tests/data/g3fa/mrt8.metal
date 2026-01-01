#include <metal_stdlib>
using namespace metal;
struct V { float4 pos [[position]]; };
vertex V vs(uint vid [[vertex_id]]) { V v; v.pos = float4(float(vid & 1), float(vid >> 1), 0.5, 1); return v; }
struct O {
  float4 c0 [[color(0)]];
  float4 c1 [[color(1)]];
  float4 c2 [[color(2)]];
  float4 c3 [[color(3)]];
  float4 c4 [[color(4)]];
  float4 c5 [[color(5)]];
  float4 c6 [[color(6)]];
  float4 c7 [[color(7)]];
};
fragment O fs(V in [[stage_in]], constant float4 &p0 [[buffer(0)]], constant float4 &p1 [[buffer(1)]], constant float4 &p2 [[buffer(2)]], constant float4 &p3 [[buffer(3)]], constant float4 &p4 [[buffer(4)]], constant float4 &p5 [[buffer(5)]], constant float4 &p6 [[buffer(6)]], constant float4 &p7 [[buffer(7)]]) {
  O o;
  o.c0 = p0;
  o.c1 = p1;
  o.c2 = p2;
  o.c3 = p3;
  o.c4 = p4;
  o.c5 = p5;
  o.c6 = p6;
  o.c7 = p7;
  return o;
}
