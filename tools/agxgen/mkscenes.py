#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""mkscenes.py: writes tools/agxgen/scenes/<scene>.json, one scene description per render scene of capture corpus 3.

This is a hand transcription of the Metal capture program (gpu-cap3 worktree, tools/agxcap/obcap_render.h,
obcap_render2.h, obcap_render3.h), NOT a C parser.  The scene tables are mirrored as Python data (R_ROWS, build_r2(),
build_r3()) and each run function (run_render, run_render2, run_tess, run_mesh, run_r3_geom, run_r3_tess,
run_r3_mesh, run_r3_rtfrag) is mirrored by a scene_* function that turns a table row into the Metal calls' content.
MSL sources are embedded verbatim (MSL_SOURCES); `--verify-source DIR` compares them with the .h files.

Usage:  python3 mkscenes.py            regenerate scenes/*.json (deterministic)
        python3 mkscenes.py --check    exit 1 if the files on disk differ from what would be generated
        python3 mkscenes.py --verify-source <repo>   check embedded MSL against the .h files

Python 3 standard library only.
"""
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
try:
    from . import scenedesc
except ImportError:                        # run as a script from tools/agxgen
    import scenedesc

OUT_DIR = os.path.join(HERE, "scenes")
SRC_R1 = "tools/agxcap/obcap_render.h"
SRC_R2 = "tools/agxcap/obcap_render2.h"
SRC_R3 = "tools/agxcap/obcap_render3.h"
MSL_SOURCES = {
    'vs_main': r'''vertex VOut vs_main(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]]) { VOut o; o.pos = v[vid].pos; o.col = v[vid].col; o.uv = v[vid].uv; return o; }''',
    'vs_inst': r'''vertex VOut vs_inst(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]], uint iid [[instance_id]]) {
    VOut o; o.pos = v[vid].pos; o.pos.xy = o.pos.xy * 0.4f + float2((float(iid) - 1.0f) * 0.6f, 0.0f); o.col = v[vid].col * float4(1.0f - 0.4f * float(iid), 0.4f * float(iid), 0.5f, 1.0f); o.uv = v[vid].uv; return o; }''',
    'vs_point': r'''vertex VOutP vs_point(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]]) { VOutP o; o.pos = v[vid].pos; o.col = v[vid].col; o.uv = v[vid].uv; o.psize = 6.0f; return o; }''',
    'vs_proc': r'''vertex VBig vs_proc(uint vid [[vertex_id]]) {
    uint tri = vid / 3u, corner = vid % 3u; uint h = tri * 2654435761u; h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
    float cx = float(h & 0xffffu) / 32768.0f - 1.0f, cy = float((h >> 16) & 0xffffu) / 32768.0f - 1.0f;
    float2 off = corner == 0u ? float2(-0.03f, -0.03f) : (corner == 1u ? float2(0.03f, -0.03f) : float2(0.0f, 0.03f));
    VBig o; o.pos = float4(cx + off.x, cy + off.y, 0.5f, 1.0f); float f = float(corner);
    o.a = float4(f, 0.0f, 0.0f, 1.0f); o.b = float4(0.0f, f, 0.0f, 1.0f); o.c = float4(0.0f, 0.0f, f, 1.0f); o.d = float4(cx, cy, 0.0f, 1.0f);
    o.e = float4(cy, cx, 1.0f, 1.0f); o.f = float4(f, f, cx, 1.0f); o.g = float4(1.0f, f, cy, 1.0f); o.h = float4(0.1f * f, 0.2f, 0.3f, 1.0f); return o; }''',
    'fs_big': r'''fragment float4 fs_big(VBig in [[stage_in]]) { return (in.a + in.b + in.c + in.d + in.e + in.f + in.g + in.h) * 0.125f; }''',
    'fs_const': r'''fragment float4 fs_const(VOut in [[stage_in]]) { return float4(1.0f, 0.5f, 0.25f, 1.0f); }''',
    'fs_vary': r'''fragment float4 fs_vary(VOut in [[stage_in]]) { return in.col; }''',
    'fs_tex': r'''fragment float4 fs_tex(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv); }''',
    'fs_texlod': r'''fragment float4 fs_texlod(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv, level(2.0f)); }''',
    'fs_tex_arr': r'''fragment float4 fs_tex_arr(VOut in [[stage_in]], texture2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv, 2u); }''',
    'fs_tex_cube': r'''fragment float4 fs_tex_cube(VOut in [[stage_in]], texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, float3(in.uv * 2.0f - 1.0f, 1.0f)); }''',
    'fs_tex_3d': r'''fragment float4 fs_tex_3d(VOut in [[stage_in]], texture3d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, float3(in.uv, 0.5f)); }''',
    'fs_mrt': r'''struct FM { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
    fragment FM fs_mrt(VOut in [[stage_in]]) { FM o; o.c0 = in.col; o.c1 = in.col.gbra; o.c2 = float4(in.uv, 0.25f, 1.0f); o.c3 = float4(0.1f, 0.2f, 0.3f, 0.4f); return o; }''',
    'fs_dual': r'''struct FD { float4 a [[color(0), index(0)]]; float4 b [[color(0), index(1)]]; };
    fragment FD fs_dual(VOut in [[stage_in]]) { FD o; o.a = in.col; o.b = float4(0.25f, 0.5f, 0.75f, 0.5f); return o; }''',
    'fs_sample': r'''fragment float4 fs_sample(VOut in [[stage_in]], uint sid [[sample_id]]) { return float4(float(sid) * 0.25f, 1.0f - float(sid) * 0.25f, 0.5f, 1.0f); }''',
    'fs_depthout': r'''struct FO { float4 c [[color(0)]]; float d [[depth(any)]]; }; fragment FO fs_depthout(VOut in [[stage_in]]) { FO o; o.c = in.col; o.d = 0.4f; return o; }''',
    'fs_discard': r'''fragment float4 fs_discard(VOut in [[stage_in]]) { if ((((uint)in.pos.x ^ (uint)in.pos.y) & 4u) != 0u) discard_fragment(); return in.col; }''',
    'vs_tess': r'''struct CP { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };
    [[patch(triangle, 3)]] vertex VOut vs_tess(patch_control_point<CP> cp [[stage_in]], float3 l [[position_in_patch]]) {
      VOut o; o.pos = cp[0].pos * l.x + cp[1].pos * l.y + cp[2].pos * l.z; o.col = float4(l, 1.0f); o.uv = l.xy; return o; }''',
    'fs_mesh': r'''struct MV { float4 pos [[position]]; float4 col; }; fragment float4 fs_mesh(MV in [[stage_in]]) { return in.col; }''',
    'MESH_ms_tri': r'''
  struct MV { float4 pos [[position]]; float4 col; };
  using TM = metal::mesh<MV, void, 3, 1, metal::topology::triangle>;
  [[mesh]] void ms_tri(TM m, uint t [[thread_index_in_threadgroup]]) {
    if (t < 3u) { MV v; float2 p[3] = { float2(-0.8f, -0.8f), float2(0.8f, -0.8f), float2(0.0f, 0.8f) }; v.pos = float4(p[t], 0.5f, 1.0f); v.col = float4(t == 0u, t == 1u, t == 2u, 1.0f); m.set_vertex(t, v); m.set_index(t, t); }
    if (t == 0u) m.set_primitive_count(1u); }
''',
    'vs_min': r'''vertex float4 vs_min(uint v [[vertex_id]]) {
    const float2 p[6] = { float2(-0.8f, -0.8f), float2(0.8f, -0.8f), float2(0.0f, 0.8f), float2(-0.8f, 0.1f), float2(0.8f, 0.1f), float2(0.0f, 0.9f) }; return float4(p[v], 0.5f, 1.0f); }''',
    'vs_min2': r'''vertex float4 vs_min2(uint v [[vertex_id]]) {   // same first triangle as vs_min, different code
    float x = (v == 1u) ? 0.8f : ((v == 2u) ? 0.0f : -0.8f); float y = (v == 2u) ? 0.8f : -0.8f; return float4(x, y, 0.5f, 1.0f); }''',
    'vs_buf': r'''vertex float4 vs_buf(uint v [[vertex_id]], const device float4 *pos [[buffer(0)]]) { return pos[v]; }''',
    'vs_full': r'''vertex float4 vs_full(uint v [[vertex_id]]) { const float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) }; return float4(p[v], 0.5f, 1.0f); }''',
    'vs_tilt': r'''vertex float4 vs_tilt(uint v [[vertex_id]]) {   // depth differs per vertex so slope scaled bias has an effect
    const float2 p[3] = { float2(-0.8f, -0.8f), float2(0.8f, -0.8f), float2(0.0f, 0.8f) }; return float4(p[v], 0.3f + 0.2f * float(v), 1.0f); }''',
    'vs_geo': r'''vertex float4 vs_geo(uint vid [[vertex_id]], constant float &sz [[buffer(0)]]) {
    uint tri = vid / 3u, corner = vid % 3u; uint h = tri * 2654435761u; h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
    float cx = float(h & 0xffffu) / 32768.0f - 1.0f, cy = float((h >> 16) & 0xffffu) / 32768.0f - 1.0f; float2 off = corner == 0u ? float2(-sz, -sz) : (corner == 1u ? float2(sz, -sz) : float2(0.0f, sz));
    return float4(cx + off.x, cy + off.y, float((h >> 5) & 0xfffu) / 4096.0f * 0.9f + 0.05f, 1.0f); }''',
    'vs_layer': r'''struct VL { float4 pos [[position]]; uint layer [[render_target_array_index]]; };
    vertex VL vs_layer(uint v [[vertex_id]], uint i [[instance_id]]) { const float2 p[3] = { float2(-0.8f, -0.8f), float2(0.8f, -0.8f), float2(0.0f, 0.8f) }; VL o; o.pos = float4(p[v] * (0.4f + 0.2f * float(i)), 0.5f, 1.0f); o.layer = i; return o; }''',
    'fs_min': r'''fragment float4 fs_min() { return float4(1.0f, 0.5f, 0.25f, 1.0f); }''',
    'fs_min2': r'''fragment float4 fs_min2() { return float4(0.25f, 0.5f, 1.0f, 1.0f); }''',
    'fs_pos': r'''fragment float4 fs_pos(float4 p [[position]]) { return float4(p.x / 64.0f, p.y / 64.0f, 0.25f, 1.0f); }''',
    'fs_layer': r'''fragment float4 fs_layer() { return float4(0.2f, 0.9f, 0.4f, 1.0f); }''',
    'fs_dfdx': r'''fragment float4 fs_dfdx(VOut in [[stage_in]]) { return float4(abs(dfdx(in.uv)) * 32.0f, 0.5f, 1.0f); }''',
    'fs_dfdy': r'''fragment float4 fs_dfdy(VOut in [[stage_in]]) { return float4(abs(dfdy(in.uv)) * 32.0f, 0.5f, 1.0f); }''',
    'fs_fwidth': r'''fragment float4 fs_fwidth(VOut in [[stage_in]]) { return float4(fwidth(in.col.xyz) * 8.0f, 1.0f); }''',
    'fs_quad': r'''fragment float4 fs_quad(VOut in [[stage_in]]) { float s = quad_sum(in.col.x + in.col.y); float m = quad_max(in.col.z); return float4(s * 0.25f, m, quad_broadcast(in.col.x, 1u), 1.0f); }''',
    'fs_half': r'''fragment float4 fs_half(VOut in [[stage_in]]) { half4 c = half4(in.col) * 0.5h + half4(in.uv.xyxy); c = c * c + half4(0.1h); return float4(sqrt(c) * 0.5h); }''',
    'fs_smask': r'''struct FSM { float4 c [[color(0)]]; uint m [[sample_mask]]; }; fragment FSM fs_smask(VOut in [[stage_in]]) { FSM o; o.c = in.col; o.m = 0x5u; return o; }''',
    'fs_fbf': r'''fragment float4 fs_fbf(VOut in [[stage_in]], float4 prev [[color(0)]]) { return float4(in.col.rgb * 0.5f + prev.rgb * 0.5f, 1.0f); }''',
    'fs_pc': r'''fragment float4 fs_pc(VOut in [[stage_in]], float2 pc [[point_coord]]) { return float4(pc, 0.5f, 1.0f); }''',
    'fs_front': r'''fragment float4 fs_front(VOut in [[stage_in]], bool ff [[front_facing]]) { return ff ? float4(0.0f, 1.0f, 0.0f, 1.0f) : float4(1.0f, 0.0f, 0.0f, 1.0f); }''',
    'fs_bary': r'''fragment float4 fs_bary(VOut in [[stage_in]], float3 b [[barycentric_coord]]) { return float4(b, 1.0f); }''',
    'TILE_tile_k': r'''struct FragData { half4 color [[color(0)]]; };
      kernel void tile_k(imageblock<FragData, imageblock_layout_implicit> ib, ushort2 tid [[thread_position_in_threadgroup]]) { FragData d = ib.read(tid); d.color = d.color * 0.5h + 0.25h; ib.write(d, tid); }''',
    'fs_a2c': r'''fragment float4 fs_a2c(VOut in [[stage_in]]) { return float4(1.0f, 0.5f, 0.25f, in.uv.x); }''',
    'vs_zout': r'''vertex VOut vs_zout(uint vid [[vertex_id]]) { const float3 p[3] = { float3(-0.8f, -0.8f, -0.5f), float3(0.8f, -0.8f, 1.5f), float3(0.0f, 0.8f, 0.5f) };
    VOut o; o.pos = float4(p[vid], 1.0f); o.col = float4(1.0f, 0.5f, 0.25f, 1.0f); o.uv = float2(0.0f); return o; }''',
    'vs_vparr': r'''struct VV { float4 pos [[position]]; float4 col; float2 uv; uint vp [[viewport_array_index]]; };
    vertex VV vs_vparr(uint vid [[vertex_id]], uint iid [[instance_id]]) { const float2 p[3] = { float2(-0.9f, -0.9f), float2(0.9f, -0.9f), float2(0.0f, 0.9f) };
      VV o; o.pos = float4(p[vid], 0.5f, 1.0f); o.col = iid == 0u ? float4(1.0f, 0.0f, 0.0f, 1.0f) : float4(0.0f, 1.0f, 0.0f, 1.0f); o.uv = float2(0.0f); o.vp = iid; return o; }''',
    'vs_binst': r'''vertex VOut vs_binst(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]], uint iid [[instance_id]], uint bi [[base_instance]]) {
    VOut o; o.pos = v[vid].pos; o.pos.xy = o.pos.xy * 0.4f + float2((float(iid - bi) - 0.5f) * 0.8f, 0.0f); o.col = float4(float(iid) * 0.25f, 1.0f - float(iid) * 0.25f, 0.5f, 1.0f); o.uv = v[vid].uv; return o; }''',
    'vs_attr16': r'''struct A16 { float a0 [[attribute(0)]]; float2 a1 [[attribute(1)]]; float3 a2 [[attribute(2)]]; float4 a3 [[attribute(3)]]; half2 a4 [[attribute(4)]]; half4 a5 [[attribute(5)]];
      float4 a6 [[attribute(6)]]; float4 a7 [[attribute(7)]]; float2 a8 [[attribute(8)]]; short2 a9 [[attribute(9)]]; int a10 [[attribute(10)]]; uint a11 [[attribute(11)]]; float4 a12 [[attribute(12)]];
      uchar4 a13 [[attribute(13)]]; float4 a14 [[attribute(14)]]; float2 a15 [[attribute(15)]]; };
    vertex VOut vs_attr16(A16 in [[stage_in]]) { VOut o; o.pos = in.a3;
      float r = in.a0 + in.a1.x + in.a2.x + float(in.a4.x) + float(in.a5.x) + in.a6.x + in.a7.x + in.a8.x + float(in.a9.x) * 0.001f + float(in.a10) * 0.01f + float(in.a11) * 0.01f + in.a12.x + float(in.a13.x) * 0.01f + in.a14.x + in.a15.x;
      float g = in.a1.y + in.a2.y + float(in.a4.y) + float(in.a5.y) + in.a6.y + in.a7.y + in.a8.y + float(in.a9.y) * 0.001f + in.a12.y + float(in.a13.y) * 0.01f + in.a14.y + in.a15.y;
      float b = in.a2.z + float(in.a5.z) + in.a6.z + in.a7.z + in.a12.z + float(in.a13.z) * 0.01f + in.a14.z + float(in.a5.w) + in.a6.w + in.a12.w + float(in.a13.w) * 0.01f + in.a14.w + in.a3.x;
      o.col = float4(fract(abs(r)), fract(abs(g)), fract(abs(b)), 1.0f); o.uv = float2(0.0f); return o; }''',
    'vs_multibuf': r'''struct MB { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; float2 uv [[attribute(2)]]; };
    vertex VOut vs_multibuf(MB in [[stage_in]]) { VOut o; o.pos = in.pos; o.col = in.col; o.uv = in.uv; return o; }''',
    'fs_uint': r'''fragment uint4 fs_uint(VOut in [[stage_in]]) { return uint4(in.col * 200.0f); }''',
    'fs_sint': r'''fragment int4 fs_sint(VOut in [[stage_in]]) { return int4(in.col * 100.0f) - int4(50); }''',
    'vs_tessq': r'''struct CPQ { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };
    [[patch(quad, 4)]] vertex VOut vs_tessq(patch_control_point<CPQ> cp [[stage_in]], float2 uv [[position_in_patch]]) {
      float4 p0 = mix(cp[0].pos, cp[1].pos, uv.x); float4 p1 = mix(cp[3].pos, cp[2].pos, uv.x); VOut o; o.pos = mix(p0, p1, uv.y); o.col = float4(uv, 0.5f, 1.0f); o.uv = uv; return o; }''',
    'MSRD_depth': r'''kernel void k(depth2d_ms<float, access::read> t [[texture(0)]], device float *o [[buffer(0)]], constant uint3 &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {
      for (uint s = 0u; s < p.y; s++) o[(g.y * p.x + g.x) * p.y + s] = t.read(g, s); }''',
    'MSRD_color': r'''kernel void k(texture2d_ms<float, access::read> t [[texture(0)]], device uint *o [[buffer(0)]], constant uint3 &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {
      for (uint s = 0u; s < p.y; s++) o[(g.y * p.x + g.x) * p.y + s] = pack_float_to_unorm4x8(t.read(g, s)); }''',
    'K_k_tf': r'''kernel void k_tf(device half *f [[buffer(0)]], uint t [[thread_position_in_grid]]) { f[t] = 4.0h; }''',
    'MESH_obj': r'''
  struct MV { float4 pos [[position]]; float4 col; };
  struct OPayload { float offs[2]; };
  using TM = metal::mesh<MV, void, 3, 1, metal::topology::triangle>;
  [[object]] void os_main(object_data OPayload &pl [[payload]], mesh_grid_properties mgp, uint t [[thread_index_in_threadgroup]]) {
    if (t == 0u) { pl.offs[0] = -0.5f; pl.offs[1] = 0.5f; mgp.set_threadgroups_per_grid(uint3(2, 1, 1)); } }
  [[mesh]] void ms_obj(TM m, const object_data OPayload &pl [[payload]], uint t [[thread_index_in_threadgroup]], uint g [[threadgroup_position_in_grid]]) {
    if (t < 3u) { MV v; float2 p[3] = { float2(-0.4f, -0.6f), float2(0.4f, -0.6f), float2(0.0f, 0.6f) }; v.pos = float4(p[t].x + pl.offs[g], p[t].y, 0.5f, 1.0f); v.col = float4(t == 0u, t == 1u, g == 1u, 1.0f); m.set_vertex(t, v); m.set_index(t, t); }
    if (t == 0u) m.set_primitive_count(1u); }
''',
}
# (line, name, vs, fs, colour fmt, ncolor, depth fmt, samples, geom, blend, ds, tex, samp, flags, w, h) = obcap_render.h rscenes[] row, tokens as in the source
R_ROWS = [
    (64, 'r_clear', 'vs_main', 'fs_const', 'RB', 1, '0', 1, 'G_NONE', '0', '0', '0', '0', 'F_CLEARVAL', 0, 0),
    (65, 'r_clear50', 'vs_main', 'fs_const', 'RB', 1, '0', 1, 'G_NONE', '0', '0', '0', '0', 'F_CLEARVAL', 50, 37),
    (66, 'r_clear_ms4', 'vs_main', 'fs_const', 'RB', 1, '0', 4, 'G_NONE', '0', '0', '0', '0', 'F_CLEARVAL', 0, 0),
    (67, 'r_tri', 'vs_main', 'fs_const', 'RB', 1, '0', 1, 'G_TRI', '0', '0', '0', '0', '0', 0, 0),
    (68, 'r_tri50', 'vs_main', 'fs_const', 'RB', 1, '0', 1, 'G_TRI', '0', '0', '0', '0', '0', 50, 37),
    (69, 'r_vary', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (70, 'r_tri2', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_TRI2', '0', '0', '0', '0', '0', 0, 0),
    (71, 'r_idx16', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_QIDX16', '0', '0', '0', '0', '0', 0, 0),
    (72, 'r_idx32', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_QIDX32', '0', '0', '0', '0', '0', 0, 0),
    (73, 'r_inst', 'vs_inst', 'fs_vary', 'RB', 1, '0', 1, 'G_INST', '0', '0', '0', '0', '0', 0, 0),
    (74, 'r_indirect', 'vs_inst', 'fs_vary', 'RB', 1, '0', 1, 'G_IND', '0', '0', '0', '0', '0', 0, 0),
    (75, 'r_indirect_idx', 'vs_inst', 'fs_vary', 'RB', 1, '0', 1, 'G_INDIDX', '0', '0', '0', '0', '0', 0, 0),
    (76, 'r_points', 'vs_point', 'fs_vary', 'RB', 1, '0', 1, 'G_POINTS', '0', '0', '0', '0', '0', 0, 0),
    (77, 'r_lines', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_LINES', '0', '0', '0', '0', '0', 0, 0),
    (78, 'r_lstrip', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_LSTRIP', '0', '0', '0', '0', '0', 0, 0),
    (79, 'r_tstrip', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_TSTRIP', '0', '0', '0', '0', '0', 0, 0),
    (81, 'r_fmt_bgra8', 'vs_main', 'fs_vary', 'BGRA8Unorm', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (82, 'r_fmt_srgb8', 'vs_main', 'fs_vary', 'RGBA8Unorm_sRGB', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (83, 'r_fmt_rgba16f', 'vs_main', 'fs_vary', 'RGBA16Float', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (84, 'r_fmt_rgba32f', 'vs_main', 'fs_vary', 'RGBA32Float', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (85, 'r_fmt_r8', 'vs_main', 'fs_vary', 'R8Unorm', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (86, 'r_fmt_rg8', 'vs_main', 'fs_vary', 'RG8Unorm', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (87, 'r_fmt_rgb10a2', 'vs_main', 'fs_vary', 'RGB10A2Unorm', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (88, 'r_fmt_r16f', 'vs_main', 'fs_vary', 'R16Float', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (89, 'r_fmt_rg16f', 'vs_main', 'fs_vary', 'RG16Float', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (90, 'r_fmt_r32f', 'vs_main', 'fs_vary', 'R32Float', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (91, 'r_fmt_rgba16u', 'vs_main', 'fs_vary', 'RGBA16Unorm', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (93, 'r_dep_d32', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float', 1, 'G_OVL', '0', 'D_LESS', '0', '0', '0', 0, 0),
    (94, 'r_dep_d16', 'vs_main', 'fs_vary', 'RB', 1, 'Depth16Unorm', 1, 'G_OVL', '0', 'D_LESS', '0', '0', '0', 0, 0),
    (95, 'r_dep_d32s8', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float_Stencil8', 1, 'G_OVL', '0', 'D_LESS', '0', '0', '0', 0, 0),
    (96, 'r_dep_d24s8', 'vs_main', 'fs_vary', 'RB', 1, 'Depth24Unorm_Stencil8', 1, 'G_OVL', '0', 'D_LESS', '0', '0', '0', 0, 0),
    (97, 'r_dep_s8', 'vs_main', 'fs_vary', 'RB', 1, 'Stencil8', 1, 'G_OVL', '0', 'D_ST_INC', '0', '0', '0', 0, 0),
    (98, 'r_depth_nowrite', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float', 1, 'G_OVL', '0', 'D_LESS_NOW', '0', '0', '0', 0, 0),
    (99, 'r_depth_greater', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float', 1, 'G_OVL', '0', 'D_GREATER', '0', '0', '0', 0, 0),
    (100, 'r_depth_always', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float', 1, 'G_OVL', '0', 'D_ALWAYS', '0', '0', '0', 0, 0),
    (101, 'r_depth_equal', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float', 1, 'G_COPL', '0', 'D_EQUAL', '0', '0', '0', 0, 0),
    (102, 'r_depth_out', 'vs_main', 'fs_depthout', 'RB', 1, 'Depth32Float', 1, 'G_OVL', '0', 'D_LESS', '0', '0', '0', 0, 0),
    (103, 'r_depth_bias', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float', 1, 'G_COPL', '0', 'D_BIAS', '0', '0', 'F_BIAS', 0, 0),
    (104, 'r_st_inc_eq', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float_Stencil8', 1, 'G_OVL', '0', 'D_ST_INC', '0', '0', '0', 0, 0),
    (105, 'r_st_repl_ne', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float_Stencil8', 1, 'G_OVL', '0', 'D_ST_REPL', '0', '0', '0', 0, 0),
    (106, 'r_st_invert', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float_Stencil8', 1, 'G_OVL', '0', 'D_ST_INV', '0', '0', '0', 0, 0),
    (107, 'r_st_twosided', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float_Stencil8', 1, 'G_OVLREV', '0', 'D_ST_TWO', '0', '0', '0', 0, 0),
    (109, 'r_bl_off', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_NONE', '0', '0', '0', '0', 0, 0),
    (110, 'r_bl_alpha', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_ALPHA', '0', '0', '0', '0', 0, 0),
    (111, 'r_bl_premul', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_PREMUL', '0', '0', '0', '0', 0, 0),
    (112, 'r_bl_add', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_ADD', '0', '0', '0', '0', 0, 0),
    (113, 'r_bl_revsub', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_REVSUB', '0', '0', '0', '0', 0, 0),
    (114, 'r_bl_min', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_MIN', '0', '0', '0', '0', 0, 0),
    (115, 'r_bl_max', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_MAX', '0', '0', '0', '0', 0, 0),
    (116, 'r_bl_mult', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_MULT', '0', '0', '0', '0', 0, 0),
    (117, 'r_bl_const', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_CONST', '0', '0', '0', '0', 0, 0),
    (118, 'r_bl_dual', 'vs_main', 'fs_dual', 'RB', 1, '0', 1, 'G_BLEND', 'B_DUAL', '0', '0', '0', '0', 0, 0),
    (119, 'r_bl_mask', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_BLEND', 'B_MASK', '0', '0', '0', '0', 0, 0),
    (120, 'r_bl_f16', 'vs_main', 'fs_vary', 'RGBA16Float', 1, '0', 1, 'G_BLEND', 'B_ALPHA', '0', '0', '0', '0', 0, 0),
    (122, 'r_ms2', 'vs_main', 'fs_const', 'RB', 1, '0', 2, 'G_TRI', '0', '0', '0', '0', '0', 0, 0),
    (123, 'r_ms4', 'vs_main', 'fs_const', 'RB', 1, '0', 4, 'G_TRI', '0', '0', '0', '0', '0', 0, 0),
    (124, 'r_ms8', 'vs_main', 'fs_const', 'RB', 1, '0', 8, 'G_TRI', '0', '0', '0', '0', '0', 0, 0),
    (125, 'r_ms4_depth', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float', 4, 'G_OVL', '0', 'D_LESS', '0', '0', '0', 0, 0),
    (126, 'r_ms4_sample', 'vs_main', 'fs_sample', 'RB', 1, '0', 4, 'G_TRI', '0', '0', '0', '0', '0', 0, 0),
    (128, 'r_tex_nearest', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_2D', 'S_NEAREST', '0', 0, 0),
    (129, 'r_tex_linear', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_2D', 'S_LINEAR', '0', 0, 0),
    (130, 'r_tex_mip', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QSMALL', '0', '0', 'TK_2D', 'S_MIPLIN', '0', 0, 0),
    (131, 'r_tex_aniso', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QANISO', '0', '0', 'TK_2D', 'S_ANISO', '0', 0, 0),
    (132, 'r_tex_repeat', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUV2', '0', '0', 'TK_2D', 'S_REPEAT', '0', 0, 0),
    (133, 'r_tex_mirror', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUV2', '0', '0', 'TK_2D', 'S_MIRROR', '0', 0, 0),
    (134, 'r_tex_border', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUV2', '0', '0', 'TK_2D', 'S_BORDER', '0', 0, 0),
    (135, 'r_tex_lod', 'vs_main', 'fs_texlod', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_2D', 'S_MIPLIN', '0', 0, 0),
    (136, 'r_tex_array', 'vs_main', 'fs_tex_arr', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_ARR', 'S_NEAREST', '0', 0, 0),
    (137, 'r_tex_cube', 'vs_main', 'fs_tex_cube', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_CUBE', 'S_NEAREST', '0', 0, 0),
    (138, 'r_tex_3d', 'vs_main', 'fs_tex_3d', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_3D', 'S_NEAREST', '0', 0, 0),
    (139, 'r_tex_astc', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_ASTC4', 'S_NEAREST', '0', 0, 0),
    (140, 'r_tex_bc1', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_BC1', 'S_NEAREST', '0', 0, 0),
    (141, 'r_tex_bc3', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_BC3', 'S_NEAREST', '0', 0, 0),
    (142, 'r_texf_rgba16f', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_RGBA16F', 'S_NEAREST', '0', 0, 0),
    (143, 'r_texf_rgba32f', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_RGBA32F', 'S_NEAREST', '0', 0, 0),
    (144, 'r_texf_r8', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_R8', 'S_NEAREST', '0', 0, 0),
    (145, 'r_texf_rg8', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_RG8', 'S_NEAREST', '0', 0, 0),
    (146, 'r_texf_rgb10a2', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_RGB10A2', 'S_NEAREST', '0', 0, 0),
    (147, 'r_texf_bgra8', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_BGRA8', 'S_NEAREST', '0', 0, 0),
    (148, 'r_texf_srgb', 'vs_main', 'fs_tex', 'RB', 1, '0', 1, 'G_QUAD', '0', '0', 'TK_SRGB', 'S_LINEAR', '0', 0, 0),
    (150, 'r_scissor', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', 'F_SCISSOR', 0, 0),
    (151, 'r_viewport', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', 'F_VIEWPORT', 0, 0),
    (152, 'r_cull', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_OVLREV', '0', '0', '0', '0', 'F_CULL', 0, 0),
    (153, 'r_wire', 'vs_main', 'fs_vary', 'RB', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', 'F_WIRE', 0, 0),
    (154, 'r_discard', 'vs_main', 'fs_discard', 'RB', 1, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (155, 'r_occl', 'vs_main', 'fs_vary', 'RB', 1, 'Depth32Float', 1, 'G_OVL', '0', 'D_LESS', '0', '0', 'F_OCCL', 0, 0),
    (156, 'r_mrt4', 'vs_main', 'fs_mrt', 'RB', 4, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (157, 'r_mrt4_f16', 'vs_main', 'fs_mrt', 'RGBA16Float', 4, '0', 1, 'G_VARY', '0', '0', '0', '0', '0', 0, 0),
    (159, 'r_tiler_big', 'vs_proc', 'fs_big', 'RB', 1, '0', 1, 'G_TILER', '0', '0', '0', '0', 'F_BENCH', 2048, 2048),
]


# ======================================================================================= source enums (as in the .h files)
def _enum_list(names, start=0):
    return {n: start + i for i, n in enumerate(names)}


GN = _enum_list(["G_NONE", "G_TRI", "G_TRI2", "G_VARY", "G_QIDX16", "G_QIDX32", "G_INST", "G_IND", "G_INDIDX", "G_POINTS",
                 "G_LINES", "G_LSTRIP", "G_TSTRIP", "G_QUAD", "G_QSMALL", "G_QANISO", "G_QUV2", "G_BLEND", "G_OVL",
                 "G_OVLREV", "G_COPL", "G_TILER"])
GN.update(_enum_list(["X_PROC3", "X_PROC3_I2", "X_RESTART16", "X_RESTART32", "X_BASEV", "X_BASEI", "X_ATTR16", "X_MBUF"], 100))
BN = _enum_list(["B_NONE", "B_ALPHA", "B_PREMUL", "B_ADD", "B_REVSUB", "B_MIN", "B_MAX", "B_MULT", "B_CONST", "B_DUAL", "B_MASK"])
DN = _enum_list(["D_NONE", "D_LESS", "D_LESS_NOW", "D_GREATER", "D_ALWAYS", "D_EQUAL", "D_BIAS", "D_ST_INC", "D_ST_REPL",
                 "D_ST_INV", "D_ST_TWO"])
SN = _enum_list(["S_NEAREST", "S_LINEAR", "S_MIPLIN", "S_ANISO", "S_REPEAT", "S_MIRROR", "S_BORDER"])
BN["0"] = 0
DN["0"] = 0
SN["0"] = 0
FL = {"0": 0, "F_SCISSOR": 1, "F_VIEWPORT": 2, "F_CULL": 4, "F_WIRE": 8, "F_OCCL": 16, "F_BENCH": 32, "F_CLEARVAL": 64, "F_BIAS": 128}
TK = _enum_list(["TK_2D", "TK_3D", "TK_ARR", "TK_CUBE", "TK_WR", "TK_ASTC4", "TK_BC1", "TK_BC3", "TK_RGBA16F", "TK_RGBA32F",
                 "TK_R8", "TK_RG8", "TK_RGB10A2", "TK_BGRA8", "TK_SRGB"], 1)
TK["0"] = 0
P_ = _enum_list(["P_CLEAR", "P_GEOM", "P_MINTRI", "P_2PSO", "P_NODRAW", "P_DRAW0", "P_GEO", "P_LAYER", "P_TILE"], 1)
LA = {"DONTCARE": 0, "LOAD": 1, "CLEAR": 2}
LA_NAME = {0: "dontcare", 1: "load", 2: "clear"}
SA_NAME = {0: "dontcare", 1: "store", 2: "resolve", 3: "store_and_resolve"}
CT = _enum_list(["CT_NONE", "CT_ETC2_RGB8", "CT_EAC_R11", "CT_EAC_RG11", "CT_EAC_RGBA8", "CT_BC4", "CT_BC5", "CT_BC6H", "CT_BC7",
                 "CT_ASTC8", "CT_ASTC8HDR"])
RT_ = _enum_list(["RT_NONE", "RT_MIP1", "RT_SLICE1", "RT_CUBE3", "RT_3D2"])

# MTLPixelFormat token (as written in the source) -> API-neutral name
MTLFMT = {
    "RB": "rgba8_unorm", "RGBA8Unorm": "rgba8_unorm", "BGRA8Unorm": "bgra8_unorm", "RGBA8Unorm_sRGB": "rgba8_unorm_srgb",
    "RGBA16Float": "rgba16_float", "RGBA32Float": "rgba32_float", "R8Unorm": "r8_unorm", "RG8Unorm": "rg8_unorm",
    "RGB10A2Unorm": "rgb10a2_unorm", "R16Float": "r16_float", "RG16Float": "rg16_float", "R32Float": "r32_float",
    "RGBA16Unorm": "rgba16_unorm", "RG16Unorm": "rg16_unorm", "R16Unorm": "r16_unorm", "R32Uint": "r32_uint",
    "RGBA8Uint": "rgba8_uint", "RGBA32Sint": "rgba32_sint", "RGBA8Snorm": "rgba8_snorm", "RG11B10Float": "rg11b10_float",
    "Depth32Float": "depth32_float", "Depth16Unorm": "depth16_unorm", "Depth32Float_Stencil8": "depth32_float_stencil8",
    "Depth24Unorm_Stencil8": "depth24_unorm_stencil8", "Stencil8": "stencil8",
    "0": None,
}
HAS_STENCIL = ("depth32_float_stencil8", "depth24_unorm_stencil8", "stencil8")


def has_depth(f):
    return f is not None and f != "stencil8"


def has_stencil(f):
    return f in HAS_STENCIL


def fnum(f):
    return 0 if f is None else scenedesc.FORMATS[f]


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


# ======================================================================================= small builders
def ti(name, type_, fmt, w, h, *, samples=1, storage="shared", usage=("render_target", "shader_read"), depth=1,
       array_length=1, mips=1, noopt=False, lossy=False):
    return {"name": name, "type": type_, "format": fmt, "width": w, "height": h, "depth": depth, "array_length": array_length,
            "mip_levels": mips, "samples": samples, "storage": storage, "usage": list(usage),
            "allow_gpu_optimized_contents": not noopt, "compression": "lossy" if lossy else "lossless"}


def init_undef():
    return {"kind": "undefined", "value": None}


def init_pre(v):
    return {"kind": "prefill_pass", "value": v}


def catt(index, fmt, w, h, ns, load, store, clear, tex, resolve=None, level=0, slice_=0, plane=0, init=None, spare=None):
    d = {"index": index, "format": fmt, "width": w, "height": h, "samples": ns, "load": load, "store": store,
         "clear": list(clear), "texture": tex, "resolve": resolve}
    if spare is not None:
        d["spare_resolve"] = spare
    d.update({"level": level, "slice": slice_, "depth_plane": plane, "initial": init or init_undef()})
    return d


def datt(fmt, w, h, ns, load, store, clear, tex, init=None):
    return {"format": fmt, "width": w, "height": h, "samples": ns, "load": load, "store": store, "clear": clear,
            "texture": tex, "initial": init or init_undef()}


def targets(w, h, color, depth=None, stencil=None, layers=1, rta_len=None, vis=None):
    return {"width": w, "height": h, "layers": layers, "render_target_array_length": rta_len, "color": color,
            "depth": depth, "stencil": stencil, "visibility_buffer": vis}


# ---- vertex data (struct Vtx { float pos[4]; float col[4]; float uv[2]; float pad[2]; }, 48 bytes)
def V(x, y, z, r, g, b, a, u, v):
    return [f32(x), f32(y), f32(z), 1.0, f32(r), f32(g), f32(b), f32(a), f32(u), f32(v), 0.0, 0.0]


def make_verts(g):
    n = []
    if g == "G_TRI":
        n += [V(-0.8, -0.8, 0.5, 1, 0.5, 0.25, 1, 0, 1), V(0.8, -0.8, 0.5, 1, 0.5, 0.25, 1, 1, 1), V(0.0, 0.8, 0.5, 1, 0.5, 0.25, 1, 0.5, 0)]
    elif g in ("G_VARY", "G_INST", "G_IND"):
        n += [V(-0.8, -0.8, 0.5, 1, 0, 0, 1, 0, 1), V(0.8, -0.8, 0.5, 0, 1, 0, 1, 1, 1), V(0.0, 0.8, 0.5, 0, 0, 1, 1, 0.5, 0)]
    elif g == "G_TRI2":
        n += [V(-0.9, -0.9, 0.5, 1, 0, 0, 1, 0, 0), V(-0.1, -0.9, 0.5, 1, 0, 0, 1, 0, 0), V(-0.5, -0.1, 0.5, 1, 0, 0, 1, 0, 0),
              V(0.1, 0.1, 0.5, 0, 1, 0, 1, 0, 0), V(0.9, 0.1, 0.5, 0, 1, 0, 1, 0, 0), V(0.5, 0.9, 0.5, 0, 1, 0, 1, 0, 0)]
    elif g in ("G_QIDX16", "G_QIDX32", "G_INDIDX"):
        n += [V(-0.7, -0.7, 0.5, 1, 0, 0, 1, 0, 1), V(0.7, -0.7, 0.5, 0, 1, 0, 1, 1, 1), V(0.7, 0.7, 0.5, 0, 0, 1, 1, 1, 0), V(-0.7, 0.7, 0.5, 1, 1, 0, 1, 0, 0)]
    elif g == "G_POINTS":
        n += [V(-0.6, -0.6, 0.5, 1, 0, 0, 1, 0, 0), V(0.6, -0.6, 0.5, 0, 1, 0, 1, 0, 0), V(0.6, 0.6, 0.5, 0, 0, 1, 1, 0, 0), V(-0.6, 0.6, 0.5, 1, 1, 0, 1, 0, 0)]
    elif g == "G_LINES":
        n += [V(-0.8, -0.8, 0.5, 1, 0, 0, 1, 0, 0), V(0.8, 0.8, 0.5, 0, 1, 0, 1, 0, 0), V(-0.8, 0.8, 0.5, 0, 0, 1, 1, 0, 0), V(0.8, -0.8, 0.5, 1, 1, 0, 1, 0, 0)]
    elif g == "G_LSTRIP":
        n += [V(-0.8, -0.8, 0.5, 1, 0, 0, 1, 0, 0), V(-0.4, 0.8, 0.5, 0, 1, 0, 1, 0, 0), V(0.0, -0.8, 0.5, 0, 0, 1, 1, 0, 0), V(0.8, 0.8, 0.5, 1, 1, 0, 1, 0, 0)]
    elif g == "G_TSTRIP":
        n += [V(-0.8, -0.8, 0.5, 1, 0, 0, 1, 0, 0), V(-0.8, 0.8, 0.5, 0, 1, 0, 1, 0, 0), V(0.0, -0.8, 0.5, 0, 0, 1, 1, 0, 0),
              V(0.0, 0.8, 0.5, 1, 1, 0, 1, 0, 0), V(0.8, -0.8, 0.5, 1, 0, 1, 1, 0, 0)]
    elif g in ("G_QUAD", "G_QSMALL", "G_QANISO", "G_QUV2"):
        hx = hy = f32(0.9)
        uvm = 1.0
        if g == "G_QSMALL":
            hx = hy = f32(0.0625)
        elif g == "G_QANISO":
            hx = f32(0.9)
            hy = f32(0.1)
        elif g == "G_QUV2":
            uvm = 2.0
        n += [V(-hx, -hy, 0.5, 1, 1, 1, 1, 0, uvm), V(hx, -hy, 0.5, 1, 1, 1, 1, uvm, uvm), V(hx, hy, 0.5, 1, 1, 1, 1, uvm, 0),
              V(-hx, -hy, 0.5, 1, 1, 1, 1, 0, uvm), V(hx, hy, 0.5, 1, 1, 1, 1, uvm, 0), V(-hx, hy, 0.5, 1, 1, 1, 1, 0, 0)]
    elif g == "G_BLEND":
        n += [V(-0.8, -0.8, 0.5, 0.9, 0.3, 0.1, 0.5, 0, 0), V(0.8, -0.8, 0.5, 0.9, 0.3, 0.1, 0.5, 0, 0), V(0.0, 0.8, 0.5, 0.9, 0.3, 0.1, 0.5, 0, 0)]
    elif g in ("G_OVL", "G_OVLREV", "G_COPL"):
        za, zb = f32(0.2), f32(0.6)
        if g == "G_COPL":
            za = zb = 0.5
        n += [V(-0.8, -0.8, za, 0, 1, 0, 1, 0, 0), V(0.4, -0.8, za, 0, 1, 0, 1, 0, 0), V(-0.2, 0.6, za, 0, 1, 0, 1, 0, 0)]
        if g == "G_OVLREV":
            n += [V(-0.4, -0.6, zb, 1, 0, 0, 1, 0, 0), V(0.2, 0.8, zb, 1, 0, 0, 1, 0, 0), V(0.8, -0.6, zb, 1, 0, 0, 1, 0, 0)]
        else:
            n += [V(-0.4, -0.6, zb, 1, 0, 0, 1, 0, 0), V(0.8, -0.6, zb, 1, 0, 0, 1, 0, 0), V(0.2, 0.8, zb, 1, 0, 0, 1, 0, 0)]
    return n


def flat(verts):
    return [x for v in verts for x in v]


def seg_f32(vals):
    return {"f32": [f32(v) for v in vals]}


def buf(name, contents, note=None, storage="shared"):
    size = sum(len(scenedesc.segment_bytes(s)) for s in contents)
    d = {"name": name, "size": size, "storage": storage, "contents": contents}
    if note:
        d["note"] = note
    return d


def vtx_buffer(name, verts):
    return buf(name, [seg_f32(flat(verts))])


# ---- bindings
def b_buf(stage, slot, name, offset=0, unknown=None, note=None):
    d = {"stage": stage, "kind": "buffer", "slot": slot, "resource": name, "offset": offset, "data": None}
    if unknown:
        d["unknown"] = True
    if note:
        d["note"] = note
    return d


def b_bytes(stage, slot, seg):
    return {"stage": stage, "kind": "bytes", "slot": slot, "resource": None, "offset": None, "data": seg}


def b_tex(stage, slot, name):
    return {"stage": stage, "kind": "texture", "slot": slot, "resource": name, "offset": None, "data": None}


def b_smp(stage, slot, name):
    return {"stage": stage, "kind": "sampler", "slot": slot, "resource": name, "offset": None, "data": None}


def b_as(stage, slot, name, note=None):
    d = {"stage": stage, "kind": "acceleration_structure", "slot": slot, "resource": name, "offset": None, "data": None}
    if note:
        d["note"] = note
    return d


# ---- draws
def draw(pipeline, raster, ds, *, ref=0, blendc=(0.0, 0.0, 0.0, 0.0), prim="triangles", vc=None, first=0, inst=1, binst=0,
         bvert=0, kind="draw", index=None, indirect=None, vis=None, bindings=(), patches=None, mesh_draw=None, tile=None, note=None):
    d = {"kind": kind, "pipeline": pipeline, "raster": raster, "depth_stencil": ds, "stencil_ref": ref,
         "blend_constant": [f32(x) for x in blendc], "primitive": prim, "vertex_count": vc, "first_vertex": first,
         "instance_count": inst, "base_instance": binst, "base_vertex": bvert, "index": index, "indirect": indirect,
         "visibility": vis, "bindings": list(bindings)}
    if patches is not None:
        d["patches"] = patches
    if mesh_draw is not None:
        d["mesh_draw"] = mesh_draw
    if tile is not None:
        d["tile_dispatch"] = tile
    if note:
        d["note"] = note
    return d


def index(type_, buffer, count, offset=0, restart=True):
    return {"type": type_, "buffer": buffer, "offset": offset, "count": count, "primitive_restart": restart}


# ---- pipelines / state
BLEND_OFF = {"enabled": False, "rgb_op": "add", "alpha_op": "add", "src_rgb": "one", "dst_rgb": "zero", "src_alpha": "one",
             "dst_alpha": "zero"}


def pcolor(index_, fmt, blend=None, mask="rgba"):
    return {"index": index_, "format": fmt, "blend": dict(blend or BLEND_OFF), "write_mask": mask}


def pipe(name, vs, fs, colors, *, depth=None, stencil=None, ns=1, a2c=False, topo="unspecified", layout=None, tess=None,
         kind="render", mesh=None, tile_function=None, tgm=None):
    return {"name": name, "kind": kind, "vs": vs, "fs": fs, "tile_function": tile_function, "vertex_layout": layout,
            "color_attachments": colors, "depth_format": depth, "stencil_format": stencil, "sample_count": ns,
            "alpha_to_coverage": a2c, "input_primitive_topology": topo, "tessellation": tess, "mesh": mesh,
            "threadgroup_size_matches_tile_size": tgm}


def vp(x, y, w, h, zn=0.0, zf=1.0):
    return {"x": x, "y": y, "w": w, "h": h, "znear": zn, "zfar": zf}


def rect(x, y, w, h):
    return {"x": x, "y": y, "w": w, "h": h}


def rstate(W, H, *, viewports=None, scissors=None, cull="none", ff="cw", fill="fill", clip="clip", bias=None):
    return {"viewports": viewports or [vp(0.0, 0.0, float(W), float(H))], "scissors": scissors, "cull": cull,
            "front_face": ff, "fill": fill, "depth_clip": clip,
            "depth_bias": None if bias is None else {"constant": f32(bias[0]), "slope": f32(bias[1]), "clamp": f32(bias[2])},
            "rasterization_enabled": True}


def sface(cmp="always", fail="keep", dfail="keep", pas="keep", rm=0xFFFFFFFF, wm=0xFFFFFFFF):
    return {"compare": cmp, "fail_op": fail, "depth_fail_op": dfail, "pass_op": pas, "read_mask": rm, "write_mask": wm}


def dstate(cmp="always", write=False, front=None, back=None):
    return {"depth_compare": cmp, "depth_write": write, "front_stencil": front or sface(), "back_stencil": back or sface()}


def mkds(ds, hasS, draw_no):
    """mirror of mkds(): returns (state, stencil reference, clear depth). ds is the D_* name."""
    cmp, write, front, back, ref, cd = "always", False, None, None, 0, 1.0
    if ds == "D_LESS":
        cmp, write = "less", True
    elif ds == "D_LESS_NOW":
        cmp = "less"
    elif ds == "D_GREATER":
        cmp, write, cd = "greater", True, 0.0
    elif ds == "D_ALWAYS":
        write = True
    elif ds == "D_EQUAL":
        if draw_no == 0:
            write = True
        else:
            cmp = "equal"
    elif ds == "D_BIAS":
        if draw_no == 0:
            write = True
        else:
            cmp = "less"
    elif ds == "D_ST_INC" and hasS:
        if draw_no == 0:
            front = sface("always", "keep", "keep", "increment_clamp", 0xFF, 0xFF)
        else:
            front = sface("equal", "keep", "keep", "keep", 0xFF, 0xFF)
            ref = 1
        back = dict(front)
    elif ds == "D_ST_REPL" and hasS:
        if draw_no == 0:
            front = sface("always", "keep", "keep", "replace", 0xFF, 0xFF)
        else:
            front = sface("not_equal", "keep", "keep", "keep", 0xFF, 0xFF)
        ref = 5
        back = dict(front)
    elif ds == "D_ST_INV" and hasS:
        if draw_no == 0:
            front = sface("always", "keep", "keep", "invert", 0xFF, 0xFF)
        else:
            front = sface("equal", "keep", "keep", "keep", 0xF0, 0xFF)
            ref = 0xFF
        back = dict(front)
    elif ds == "D_ST_TWO" and hasS:
        if draw_no == 0:
            front = sface("always", "keep", "keep", "increment_wrap", 0xFF, 0xFF)
            back = sface("always", "keep", "keep", "decrement_wrap", 0xFF, 0xFF)
        else:
            front = sface("equal", "keep", "keep", "keep", 0xFF, 0xFF)
            back = dict(front)
            ref = 1
    return dstate(cmp, write, front, back), ref, cd


def blend_for(b):
    """mirror of setblend(): returns (blend dict, write mask) for the B_* name."""
    if b == "B_NONE":
        return dict(BLEND_OFF), "rgba"
    if b == "B_MASK":
        return dict(BLEND_OFF), "ra"
    d = {"enabled": True, "rgb_op": "add", "alpha_op": "add", "src_rgb": "src_alpha", "dst_rgb": "one_minus_src_alpha",
         "src_alpha": "one", "dst_alpha": "zero"}
    if b == "B_PREMUL":
        d["src_rgb"] = "one"
    elif b == "B_ADD":
        d.update(src_rgb="one", dst_rgb="one", src_alpha="one", dst_alpha="one")
    elif b == "B_REVSUB":
        d.update(rgb_op="reverse_subtract", alpha_op="reverse_subtract", src_rgb="one", dst_rgb="one", dst_alpha="one")
    elif b == "B_MIN":
        d.update(rgb_op="min", alpha_op="min", src_rgb="one", dst_rgb="one")
    elif b == "B_MAX":
        d.update(rgb_op="max", alpha_op="max", src_rgb="one", dst_rgb="one")
    elif b == "B_MULT":
        d.update(src_rgb="dst_color", dst_rgb="zero")
    elif b == "B_CONST":
        d.update(src_rgb="blend_color", dst_rgb="one_minus_blend_color")
    elif b == "B_DUAL":
        d.update(src_rgb="src1_color", dst_rgb="one_minus_src1_color", src_alpha="src1_alpha")
    return d, "rgba"


FLT_MAX = 3.4028234663852886e+38


def mksampler(sp):
    """mirror of mksampler(): sp is the S_* name."""
    lin = sp != "S_NEAREST"
    am = {"S_REPEAT": "repeat", "S_MIRROR": "mirror_repeat", "S_BORDER": "clamp_to_border"}.get(sp, "clamp_to_edge")
    return {"name": "sampler0", "min_filter": "linear" if lin else "nearest", "mag_filter": "linear" if lin else "nearest",
            "mip_filter": "linear" if sp in ("S_MIPLIN", "S_ANISO") else "none", "address_s": am, "address_t": am, "address_r": am,
            "max_anisotropy": 16 if sp == "S_ANISO" else 1, "lod_min_clamp": 0.0, "lod_max_clamp": FLT_MAX, "compare": "never",
            "border_color": "opaque_white" if sp == "S_BORDER" else "transparent_black", "normalized_coordinates": True}


# ======================================================================================= shaders
P1 = "#include <metal_stdlib>\nusing namespace metal;\n"                                         # kPrelude (obcap_common.h)
P2 = ("#include <metal_stdlib>\n#include <metal_simdgroup>\n#include <metal_simdgroup_matrix>\n"
      "using namespace metal;\n")                                                                 # kPrelude2 (obcap_common2.h)
RPRE = ("struct Vtx { float4 pos; float4 col; float2 uv; float2 pad; };\n"
        "struct VOut { float4 pos [[position]]; float4 col; float2 uv; };\n"
        "struct VOutP { float4 pos [[position]]; float4 col; float2 uv; float psize [[point_size]]; };\n"
        "struct VBig { float4 pos [[position]]; float4 a; float4 b; float4 c; float4 d; float4 e; float4 f; float4 g; float4 h; };\n")
PRT = ("#include <metal_stdlib>\n#include <metal_raytracing>\nusing namespace metal;\nusing namespace metal::raytracing;\n")

# functions of the round-1 table rfns[] (found by rfunc(): kPrelude + RPRE); everything added with rs2_add() is found by
# rfunc2() (kPrelude2 + RPRE)
_R1_FUNCS = ["vs_main", "vs_inst", "vs_point", "vs_proc", "fs_big", "fs_const", "fs_vary", "fs_tex", "fs_texlod", "fs_tex_arr",
             "fs_tex_cube", "fs_tex_3d", "fs_mrt", "fs_dual", "fs_sample", "fs_depthout", "fs_discard", "vs_tess", "fs_mesh"]
_INTERP = ["flat", "noperspective", "centroid", "sample"]
_INTERP_Q = ["[[flat]]", "[[center_no_perspective]]", "[[centroid_perspective]]", "[[sample_perspective]]"]


def _interp_sources():
    d = {}
    for i, tn in enumerate(_INTERP):
        q = _INTERP_Q[i]
        d["vs_i_" + tn] = ("struct VI%d { float4 pos [[position]]; float4 col %s; };\n"
                           "vertex VI%d vs_i_%s(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]]) { VI%d o; o.pos = v[vid].pos; o.col = v[vid].col; return o; }\n"
                           % (i, q, i, tn, i))
        d["fs_i_" + tn] = ("struct VI%d { float4 pos [[position]]; float4 col %s; };\n"
                           "fragment float4 fs_i_%s(VI%d in [[stage_in]]) { return in.col; }\n" % (i, q, tn, i))
    return d


_RTFRAG_SRC = ("struct VF { float4 pos [[position]]; };\n"
               "vertex VF vs_rtf(uint v [[vertex_id]]) { const float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) }; VF o; o.pos = float4(p[v], 0.5f, 1.0f); return o; }\n"
               "fragment float4 fs_rtf(VF in [[stage_in]], primitive_acceleration_structure as [[buffer(0)]]) {\n"
               "  ray r; r.origin = float3(in.pos.x / 4.0f - 1.0f, in.pos.y / 4.0f - 1.0f, -1.0f); r.direction = float3(0.0f, 0.0f, 1.0f); r.min_distance = 0.0f; r.max_distance = 10.0f;\n"
               "  intersector<triangle_data> i; auto h = i.intersect(r, as); return h.type == intersection_type::triangle ? float4(h.distance * 0.5f, 0.5f, 0.25f, 1.0f) : float4(0.0f, 0.0f, 0.0f, 1.0f); }\n")

_ALL_SRC = dict(MSL_SOURCES)
_ALL_SRC.update(_interp_sources())


def shader(name):
    """Shader record for a function looked up by rfunc()/rfunc2() (vs_*, fs_*)."""
    src = _ALL_SRC[name]
    prelude = (P1 if name in _R1_FUNCS else P2) + RPRE
    return {"stage": "vertex" if name.startswith("vs_") else "fragment", "entry": name, "source": src, "prelude": prelude,
            "language_version": "default", "fast_math": True}


def shaders_for(*names):
    return {n: shader(n) for n in names if n}


MSRD_NOTE = ("compute kernel k (one thread per pixel, loops over the samples), run in its own unarmed command buffer AFTER the "
             "captured pass; it only reads back the multisample surface for the capture log")


# ======================================================================================= source textures
HASH32_TEXT = ("hash32(x): x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16 (uint32 arithmetic)")
TEXEL8_TEXT = ("texel8(x, y, level, slice): bytes r = (0x10*x + 1 + slice*64) & 0xff, g = (0x10*y + 2) & 0xff, "
               "b = (0x40 + level*0x30 + slice*8 + (x ^ y)) & 0xff, a = 0xff; x, y are texel coordinates inside the mip level; "
               "applied to every texel of every level / slice / plane, rows tightly packed; for a 3-D texture the texel (x, y, z) "
               "uses x' = x + z and slice' = z")

# make_tex(kind): (type, format, w, h, depth, slices, levels, class)
TK_INFO = {
    "TK_2D": ("2d", "rgba8_unorm", 16, 16, 1, 1, 5, 0), "TK_3D": ("3d", "rgba8_unorm", 8, 8, 8, 1, 1, 0),
    "TK_ARR": ("2d_array", "rgba8_unorm", 8, 8, 1, 4, 1, 0), "TK_CUBE": ("cube", "rgba8_unorm", 8, 8, 1, 6, 1, 0),
    "TK_ASTC4": ("2d", "astc_4x4_ldr", 16, 16, 1, 1, 1, 3), "TK_BC1": ("2d", "bc1_rgba", 16, 16, 1, 1, 1, 4),
    "TK_BC3": ("2d", "bc3_rgba", 16, 16, 1, 1, 1, 5), "TK_RGBA16F": ("2d", "rgba16_float", 16, 16, 1, 1, 1, 1),
    "TK_RGBA32F": ("2d", "rgba32_float", 16, 16, 1, 1, 1, 2), "TK_R8": ("2d", "r8_unorm", 16, 16, 1, 1, 1, 6),
    "TK_RG8": ("2d", "rg8_unorm", 16, 16, 1, 1, 1, 6), "TK_RGB10A2": ("2d", "rgb10a2_unorm", 16, 16, 1, 1, 1, 6),
    "TK_BGRA8": ("2d", "bgra8_unorm", 16, 16, 1, 1, 1, 6), "TK_SRGB": ("2d", "rgba8_unorm_srgb", 16, 16, 1, 1, 1, 6),
}


def tex_contents(kind):
    typ, fmt, w, h, d, sl, lv, cls = TK_INFO[kind]
    base = {"levels": lv, "slices": sl}
    if cls == 0:
        return {"generator": "texel8_pattern", "params": dict(base), "description": TEXEL8_TEXT}
    if cls == 1:
        return {"generator": "half_ramp", "params": dict(base), "description":
                "IEEE half texels, 4 channels per texel in memory order: element k (k counted from 0 over the level's w*h*4 elements, "
                "row-major, channels fastest) = half(float((k*37) % 256) / 255.0), converted float -> __fp16 (round to nearest even)"}
    if cls == 2:
        return {"generator": "float_ramp", "params": dict(base), "description":
                "float32 texels, element k (over the level's w*h*4 elements) = float((k*37) % 256) / 255.0"}
    if cls == 3:
        return {"generator": "astc4_void_extent_blocks", "params": dict(base), "description":
                "ASTC 4x4 LDR: one 16-byte block per 4x4 texels (block k in row-major block order): bytes 0..7 = 0xff except b[0] = 0xfc, "
                "b[1] = 0xfd (void-extent header), then four little-endian uint16 at +8: 0x1000*(k%16), 0x0800*(k%7)+0x4000, "
                "0x3000+0x400*level, 0xffff"}
    if cls == 4:
        return {"generator": "bc1_blocks", "params": dict(base), "description":
                "BC1: one 8-byte block per 4x4 texels (block k row-major): bytes 0..3 = 00 f8 1f 00 (the two RGB565 endpoints 0xf800 and "
                "0x001f), bytes 4..7 = little-endian uint32 hash32(k); " + HASH32_TEXT}
    if cls == 5:
        return {"generator": "bc3_blocks", "params": dict(base), "description":
                "BC3: one 16-byte block per 4x4 texels (block k row-major): b[0] = 0xff, b[1] = 0x20, b[2..7] = uint8(hash32(k*8 + i)) "
                "for i = 2..7, then at +8 the colour half as BC1: 00 f8 1f 00 + little-endian uint32 hash32(k); " + HASH32_TEXT}
    return {"generator": "hash_bytes", "params": dict(base), "description":
            "every byte k of the level image (k counted from 0 over the level's whole image in memory order) = "
            "uint8(hash32(k + level*977)); " + HASH32_TEXT}


def source_texture(kind):
    typ, fmt, w, h, d, sl, lv, cls = TK_INFO[kind]
    return {"name": "source", "type": typ, "format": fmt, "width": w, "height": h, "depth": d, "array_length": sl if typ == "2d_array" else 1,
            "mip_levels": lv, "usage": ["shader_read"], "storage": "shared", "contents": tex_contents(kind)}


# r3_ctex(kind): (format, block width, block bytes, texture width/height)
CT_INFO = {
    "CT_ETC2_RGB8": ("etc2_rgb8", 4, 8, 16), "CT_EAC_R11": ("eac_r11_unorm", 4, 8, 16), "CT_EAC_RG11": ("eac_rg11_unorm", 4, 16, 16),
    "CT_EAC_RGBA8": ("eac_rgba8", 4, 16, 16), "CT_BC4": ("bc4_r_unorm", 4, 8, 16), "CT_BC5": ("bc5_rg_unorm", 4, 16, 16),
    "CT_BC6H": ("bc6h_rgb_ufloat", 4, 16, 16), "CT_BC7": ("bc7_rgba_unorm", 4, 16, 16),
    "CT_ASTC8": ("astc_8x8_ldr", 8, 16, 32), "CT_ASTC8HDR": ("astc_8x8_hdr", 8, 16, 32),
}


def ctex_texture(kname):
    fmt, bw, nbytes, tw = CT_INFO[kname]
    kind = CT[kname]
    nb = tw // bw
    desc = ("block k (0 .. %d, row-major, %dx%d blocks of %d bytes): byte i = uint8(hash32(k*131 + i*7 + kind*977 + 3)) with kind = %d; %s"
            % (nb * nb - 1, nb, nb, nbytes, kind, HASH32_TEXT))
    if kname == "CT_BC6H":
        desc += "; then b[0] &= 0xfc"
    if kname == "CT_BC7":
        desc += "; then b[0] = 0x40 | (b[0] & 0x80)"
    if kname in ("CT_ASTC8", "CT_ASTC8HDR"):
        desc += ("; then the block is overwritten with a void-extent block: bytes 0..7 = 0xff except b[0] = 0xfc and b[1] = %s, then four "
                 "little-endian uint16 at +8: " % ("0xfd" if kname == "CT_ASTC8" else "0xff"))
        if kname == "CT_ASTC8":
            desc += "0x1000*(k%16), 0x0800*(k%7)+0x4000, 0x3000+0x200*(k%9), 0xffff"
        else:
            desc += ("hv[k%8], hv[(k/2)%8], hv[(k/3)%8], 0x3c00 with hv = {0x3400, 0x3800, 0x3a00, 0x3b00, 0x3c00, 0x3000, 0x2c00, 0x3900}")
    return {"name": "source", "type": "2d", "format": fmt, "width": tw, "height": tw, "depth": 1, "array_length": 1, "mip_levels": 1,
            "usage": ["shader_read"], "storage": "shared",
            "contents": {"generator": "r3_ctex_blocks", "params": {"kind": kind, "block_width": bw, "block_bytes": nbytes}, "description": desc}}


# ======================================================================================= scene assembly
def resources(buffers=(), textures=(), samplers=(), accel=()):
    return {"buffers": list(buffers), "textures": list(textures), "samplers": list(samplers), "acceleration_structures": list(accel)}


def prov(file, line, table, run, why, gate, row, captured, notes=()):
    return {"source_file": file, "source_line": line, "table": table, "run_function": run, "why": why, "gate": gate,
            "table_row": row, "captured_pass": captured, "notes": list(notes)}


# creation order of the scene programs' API objects, transcribed from the Metal sources (<repo>/tools/agxcap): line numbers of the first creation of each kind.
CREATION_ORDER = {
    "run_render": ["buffers", "targets", "pipelines", "queue"],        # obcap_render.h: buffers 270-277, targets 285-299, pipeline 314, queue 339
    "run_render2": ["queue", "targets", "pipelines", "buffers"],       # obcap_render2.h: queue 217, targets 224-234, pipelines (mkpso2) ~263-264, buffer 279
    "run_r3_geom": ["queue", "targets", "pipelines", "buffers"],       # obcap_render3.h: queue 283, targets 295-306, pipeline 331, buffers 337-349
    "run_tess": ["buffers", "targets", "pipelines", "queue"],          # obcap_render.h: buffers 396 / 398, target 401, pipeline 411, queue 416
    "run_r3_tess": ["buffers", "targets", "pipelines", "queue"],       # obcap_render3.h: buffers 430 / 433, target 437, pipeline 448, queue 458
    "run_mesh": ["targets", "pipelines", "queue"],                     # obcap_render.h: target 444, pipeline 447, queue 452 (no buffers)
    "run_r3_mesh": ["targets", "pipelines", "queue"],                  # obcap_render3.h: target 489, pipeline 492, queue 497 (no buffers)
    "run_r3_rtfrag": ["pipelines", "buffers", "queue", "targets"],     # obcap_render3.h: pipeline 527, buffer 531, queue 538, target 543
}


def make_scene(name, pv, setup, tg, res, shaders, rasters, dss, pipes, draws, after=(), notes=()):
    return {"schema": scenedesc.SCHEMA_ID, "name": name, "provenance": pv, "creation_order": list(CREATION_ORDER[pv["run_function"]]), "setup": list(setup), "targets": tg, "resources": res,
            "shaders": shaders, "raster_states": rasters, "depth_stencil_states": dss, "pipelines": list(pipes), "draws": list(draws),
            "after_pass": list(after), "notes": list(notes)}


def step(kind, description, **detail):
    return {"kind": kind, "description": description, "detail": detail}


CLEAR_11223344 = (0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 0x44 / 255.0)
PREFILL_COLOR = (0.9, 0.1, 0.3, 0.7)
DS_DEFAULT = dstate()           # the encoder's depth-stencil state when setDepthStencilState was never called (assumed default)
TOPO_OF = {"G_POINTS": "point"}


# ======================================================================================= run_render (corpus 1 table rscenes[])
def scene_r(row):
    (line, name, vs, fs, fmt_tok, nc, dfmt_tok, ns, geom, blend, ds, tex, samp, flags, w, h) = row
    fmt, dfmt = MTLFMT[fmt_tok], MTLFMT[dfmt_tok]
    W, H = w or 64, h or 64
    g, b, dsc, fl = GN[geom], BN[blend], DN[ds], FL[flags]
    hasD, hasS = has_depth(dfmt), has_stencil(dfmt)
    tbl_row = {"fmt": fnum(fmt), "ncolor": nc, "dfmt": fnum(dfmt), "samples": ns, "geom": g, "blend": b, "ds": dsc,
               "tex": TK[tex], "samp": SN[samp], "flags": fl, "w": w, "h": h, "log_w": W, "log_h": H,
               "tokens": {"geom": geom, "blend": blend, "ds": ds, "tex": tex, "samp": samp, "flags": flags}}
    # ---- geometry buffers (run_render)
    verts = make_verts(geom) if g < 100 else []
    buffers = []
    if verts:
        buffers.append(vtx_buffer("vertex", verts))
    if geom in ("G_QIDX16", "G_INDIDX"):
        buffers.append(buf("index", [{"u16": [0, 1, 2, 0, 2, 3]}]))
    if geom == "G_QIDX32":
        buffers.append(buf("index", [{"u32": [0, 1, 2, 0, 2, 3]}]))
    if geom == "G_IND":
        buffers.append(buf("indirect-args", [{"u32": [3, 3, 0, 0]}], note="vertexCount, instanceCount, vertexStart, baseInstance"))
    if geom == "G_INDIDX":
        buffers.append(buf("indirect-args", [{"u32": [6, 3, 0, 0, 0]}], note="indexCount, instanceCount, indexStart, baseVertex, baseInstance"))
    # ---- targets
    color = []
    if fl & FL["F_CLEARVAL"]:
        clear = CLEAR_11223344
    elif geom == "G_BLEND":
        clear = (0.2, 0.4, 0.6, 0.8)
    else:
        clear = (0.0, 0.0, 0.0, 1.0)
    for i in range(nc):
        ctex = ti("color%d" % i, "2d", fmt, W, H)
        if ns > 1:
            mtex = ti("msaa%d" % i, "2d_multisample", fmt, W, H, samples=ns, storage="private", usage=("render_target",))
            color.append(catt(i, fmt, W, H, ns, "clear", "resolve", clear, mtex, resolve=ctex))
        else:
            color.append(catt(i, fmt, W, H, 1, "clear", "store", clear, ctex))
    depth = stencil = None
    ref0 = ref1 = 0
    cdepth = 1.0
    st0 = st1 = None
    if dfmt:
        dtex = ti("depth", "2d_multisample" if ns > 1 else "2d", dfmt, W, H, samples=ns,
                  storage="private" if ns > 1 else "shared", usage=("render_target",))
        st0, ref0, cdepth = mkds(ds, hasS, 0)
        st1, ref1, _ = mkds(ds, hasS, 1)
        if hasD:
            depth = datt(dfmt, W, H, ns, "clear", "dontcare" if ns > 1 else "store", cdepth, dtex)
        if hasS:
            stencil = datt(dfmt, W, H, ns, "clear", "dontcare", 0, dtex)
    vis = None
    if fl & FL["F_OCCL"]:
        vis = {"name": "visibility", "size": 64, "fill_byte": 0xEE}
        buffers.append(buf("visibility", [{"fill": {"byte": 0xEE, "count": 64}}]))
    tg = targets(W, H, color, depth, stencil, vis=vis)
    # ---- resources
    textures, samplers = [], []
    if TK[tex]:
        textures.append(source_texture(tex))
        samplers.append(mksampler(samp))
    # ---- state
    rs = rstate(W, H,
                viewports=[vp(8.0, 8.0, 48.0, 40.0, 0.25, 0.75)] if fl & FL["F_VIEWPORT"] else None,
                scissors=[rect(16, 16, 32, 32)] if fl & FL["F_SCISSOR"] else None,
                cull="back" if fl & FL["F_CULL"] else "none", ff="ccw" if fl & FL["F_CULL"] else "cw",
                fill="lines" if fl & FL["F_WIRE"] else "fill")
    rasters = {"rs0": rs}
    if fl & FL["F_BIAS"]:
        rasters["rs1"] = rstate(W, H, bias=(-1000000.0, 0.0, 0.0))
    dss = {"ds_default": DS_DEFAULT}
    if dfmt:
        dss["ds0"], dss["ds1"] = st0, st1
    # ---- pipeline
    blend_d, mask = blend_for("B_NONE" if blend == "0" else blend)
    colors = []
    for i in range(nc):
        colors.append(pcolor(i, fmt, blend_d if i == 0 else None, mask if i == 0 else "rgba"))
    pso = pipe("pso0", vs, fs, colors, depth=dfmt if hasD else None, stencil=dfmt if hasS else None, ns=ns,
               topo=TOPO_OF.get(geom, "unspecified"))
    # ---- draws
    bind = []
    if verts:
        bind.append(b_buf("vertex", 0, "vertex"))
    if TK[tex]:
        bind += [b_tex("fragment", 0, "source"), b_smp("fragment", 0, "sampler0")]
    bc = (0.75, 0.5, 0.25, 1.0) if b == BN["B_CONST"] else (0.0, 0.0, 0.0, 0.0)
    draws = []
    nv = len(verts)

    def D(**kw):
        kw.setdefault("bindings", bind)
        kw.setdefault("blendc", bc)
        return draw("pso0", kw.pop("raster", "rs0"), kw.pop("ds", "ds_default"), **kw)
    if g != GN["G_NONE"]:
        if geom in ("G_OVL", "G_OVLREV", "G_COPL"):
            for d in range(2):
                v = {"mode": "counting", "offset": 8 * d} if vis else None
                draws.append(D(raster="rs1" if (d == 1 and fl & FL["F_BIAS"]) else "rs0", ds=("ds%d" % d) if dfmt else "ds_default",
                               ref=(ref1 if d else ref0) if hasS else 0, vc=3, first=3 * d, vis=v))
        elif geom == "G_QIDX16":
            draws.append(D(kind="draw_indexed", vc=None, index=index("u16", "index", 6)))
        elif geom == "G_QIDX32":
            draws.append(D(kind="draw_indexed", index=index("u32", "index", 6)))
        elif geom == "G_INST":
            draws.append(D(vc=3, inst=3))
        elif geom == "G_IND":
            draws.append(D(vc=None, inst=None, indirect={"buffer": "indirect-args", "offset": 0, "arguments":
                           {"vertex_count": 3, "instance_count": 3, "first_vertex": 0, "base_instance": 0}}))
        elif geom == "G_INDIDX":
            draws.append(D(kind="draw_indexed", vc=None, inst=None, index=index("u16", "index", None),
                           indirect={"buffer": "indirect-args", "offset": 0, "arguments":
                                     {"index_count": 6, "instance_count": 3, "first_index": 0, "base_vertex": 0, "base_instance": 0}}))
        elif geom == "G_POINTS":
            draws.append(D(prim="points", vc=4))
        elif geom == "G_LINES":
            draws.append(D(prim="lines", vc=4))
        elif geom == "G_LSTRIP":
            draws.append(D(prim="line_strip", vc=4))
        elif geom == "G_TSTRIP":
            draws.append(D(prim="triangle_strip", vc=5))
        elif geom == "G_TILER":
            for d in range(2):
                draws.append(D(vc=900000))
        else:
            draws.append(D(vc=nv))
    notes = []
    if geom == "G_NONE":
        notes.append("G_NONE: the pipeline is created (and archived) but never bound; the pass only clears and stores")
    if fl & FL["F_BENCH"]:
        notes.append("after the armed pass the program submits 3 unarmed repeats of the same two draws (timing only); they are not part of the capture")
    if ns > 1:
        notes.append("multisampled: the pass renders into msaa%d (private) and resolves into color%d at the end of the pass" % (0, 0))
    pv = prov(SRC_R1, line, "rscenes[] row (obcap_render.h:62-160)", "run_render", None, None, tbl_row,
              "the only render pass of the scene (one MTLRenderCommandEncoder, committed armed); no prefill, no earlier pass", notes)
    return make_scene(name, pv, [], tg, resources(buffers, textures, samplers), shaders_for(vs, fs), rasters, dss, [pso], draws)


# ======================================================================================= tessellation (r_tess, r_tess_wire, r3_tess_*) and mesh
def tess_pipeline(variant, ncp):
    quad = variant == 1
    part = {2: "fractional_odd", 3: "fractional_even"}.get(variant, "pow2")
    layout = {"attributes": [{"index": 0, "format": "float4", "offset": 0, "buffer": 0}, {"index": 1, "format": "float4", "offset": 16, "buffer": 0}],
              "layouts": [{"buffer": 0, "stride": 48, "step_function": "per_patch_control_point", "step_rate": 1}]}
    tess = {"patch_type": "quad" if quad else "triangle", "control_points": ncp, "partition": part, "max_factor": 16,
            "factor_step_function": "constant", "output_winding": "ccw", "control_point_index_type": "none"}
    return pipe("pso0", "vs_tessq" if quad else "vs_tess", "fs_vary", [pcolor(0, "rgba8_unorm")], layout=layout, tess=tess)


def scene_tess_common(name, pv, variant, wire, clear, factors, gpu_factors, tfb_size):
    quad = variant == 1
    if quad:
        verts = [V(-0.8, -0.8, 0.5, 1, 0, 0, 1, 0, 0), V(0.8, -0.8, 0.5, 0, 1, 0, 1, 0, 0), V(0.8, 0.8, 0.5, 0, 0, 1, 1, 0, 0), V(-0.8, 0.8, 0.5, 1, 1, 0, 1, 0, 0)]
    else:
        verts = [V(-0.8, -0.8, 0.5, 1, 0, 0, 1, 0, 0), V(0.8, -0.8, 0.5, 0, 1, 0, 1, 0, 0), V(0.0, 0.8, 0.5, 0, 0, 1, 1, 0, 0)]
    ncp = len(verts)
    bufs = [vtx_buffer("controlpoints", verts)]
    contents = []
    if not gpu_factors:
        contents.append({"u16": list(factors)})
        pad = tfb_size - 2 * len(factors)
        if pad:
            contents.append({"zero": pad})
    else:
        contents.append({"zero": tfb_size})
    bufs.append(buf("tessfactors", contents, note="half-precision factors: 0x4400 = 4.0, 0x4300 = 3.5, 0x4480 = 4.5"))
    tex = ti("color0", "2d", "rgba8_unorm", 64, 64)
    tg = targets(64, 64, [catt(0, "rgba8_unorm", 64, 64, 1, "clear", "store", clear, tex)])
    setup = []
    if gpu_factors:
        setup.append(step("compute_pass", "k_tf: compute pass in the same command buffer, before the render pass; writes half 4.0 (0x4400) to elements 0..5 of the factor buffer",
                          kernel="k_tf", source=MSL_SOURCES["K_k_tf"], prelude=P2, buffers=[{"slot": 0, "buffer": "tessfactors", "offset": 0}],
                          dispatch_threads=[6, 1, 1], threads_per_threadgroup=[6, 1, 1],
                          result_u16=[0x4400] * 6))
    draws = [draw("pso0", "rs0", "ds_default", prim=None, kind="draw_patches", first=0, inst=None, vc=None,
                  bindings=[b_buf("vertex", 0, "controlpoints")],
                  patches={"control_points": ncp, "patch_start": 0, "patch_count": 1, "patch_index_buffer": None, "instance_count": 1,
                           "base_instance": 0, "tess_factor_buffer": "tessfactors", "tess_factor_offset": 0, "tess_factor_instance_stride": 0})]
    sh = shaders_for("vs_tessq" if quad else "vs_tess", "fs_vary")
    return make_scene(name, pv, setup, tg, resources(bufs), sh,
                      {"rs0": rstate(64, 64, fill="lines" if wire else "fill")}, {"ds_default": DS_DEFAULT},
                      [tess_pipeline(variant, ncp)], draws)


def scene_r_tess(name, wire):
    line = 391
    pv = prov(SRC_R1, line, "run_tess (special scene, not in rscenes[])", "run_tess", None, None,
              {"wire": 1 if wire else 0}, "the only render pass of the scene (one MTLRenderCommandEncoder, committed armed)",
              ["tessellation factors are CPU-written half 4.0 for all of 3 edges + 1 inside, drawPatches:3 patchStart:0 patchCount:1"])
    return scene_tess_common(name, pv, 0, wire, (0.0, 0.0, 0.0, 1.0), [0x4400] * 4, False, 8)


MESH_SRC_KEY = "MESH_ms_tri"


def scene_r_mesh():
    name = "r_mesh"
    tex = ti("color0", "2d", "rgba8_unorm", 64, 64)
    tg = targets(64, 64, [catt(0, "rgba8_unorm", 64, 64, 1, "clear", "store", (0.0, 0.0, 0.0, 1.0), tex)])
    sh = shaders_for("fs_mesh")
    sh["ms_tri"] = {"stage": "mesh", "entry": "ms_tri", "source": MSL_SOURCES[MESH_SRC_KEY], "prelude": P1,
                    "language_version": "3.0", "fast_math": True}
    mesh = {"object_function": None, "mesh_function": "ms_tri", "max_vertices": 3, "max_primitives": 1, "topology": "triangle", "payload": None}
    p = pipe("pso0", None, "fs_mesh", [pcolor(0, "rgba8_unorm")], kind="mesh", mesh=mesh)
    d = draw("pso0", "rs0", "ds_default", prim=None, kind="draw_mesh", vc=None, inst=None,
             mesh_draw={"threadgroups_per_grid": [1, 1, 1], "threads_per_object_threadgroup": [1, 1, 1], "threads_per_mesh_threadgroup": [32, 1, 1]})
    pv = prov(SRC_R1, 436, "run_mesh (special scene, not in rscenes[])", "run_mesh", None, None, {}, "the only render pass of the scene (committed armed)",
              ["mesh-only draw (no object function); the mesh function builds one triangle with 3 vertices from 32 threads"])
    return make_scene(name, pv, [], tg, resources(), sh, {"rs0": rstate(64, 64)}, {"ds_default": DS_DEFAULT}, [p], [d])


# ======================================================================================= round 2 table (obcap_render2.h build_r2) -> RS2 rows
R2 = []
LA_LOAD, LA_CLEAR, LA_DONTCARE, SA_STORE, SA_DONTCARE = 1, 2, 0, 1, 0


def R2add(name, why, prog, line, **kw):
    r = dict(name=name, why=why, prog=prog, fmt="rgba8_unorm", dfmt=None, ns=1, w=64, h=64, cload=LA_CLEAR, cstore=SA_STORE,
             dload=LA_CLEAR, dstore=SA_STORE, sload=LA_CLEAR, sstore=SA_STORE, prefill=0, vs="vs_min", fs="fs_min", vs2="", fs2="",
             seq="", geom="G_NONE", tris=0, tsize=0.0, vbo_off=0, vp=0, sc=0, cull=0, wind=0, bias=0, wmask0=0, depthtest=0,
             draws=1, nverts=3, capmb=0, maxdump=0, bench=0, line=line, src=SRC_R2)
    r.update(kw)
    R2.append(r)
    return r


def build_r2():
    del R2[:]
    LS = [("L_S", 1, 1), ("L_D", 1, 0), ("D_S", 0, 1), ("D_D", 0, 0), ("C_S", 2, 1), ("C_D", 2, 0)]
    # ---- tier 5: clear variants
    for tag, ld, st in LS:
        R2add("r2_clr_" + tag, "R7.7: colour load/store action combination, no draw, prefilled target", "P_CLEAR", 112, cload=ld, cstore=st, prefill=1)
    for i in range(3):
        tag, ld, _ = LS[i * 2]
        R2add("r2_clrdraw_" + tag, "R7.7: load action with one triangle drawn (store = Store)", "P_MINTRI", 113, cload=ld, cstore=SA_STORE, prefill=1)
    for k in (4, 5, 0, 2):
        tag, ld, st = LS[k]
        R2add("r2_clrd_" + tag, "R7.7 clear of depth alone (no colour attachment)", "P_CLEAR", 114, fmt=None, dfmt="depth32_float", dload=ld, dstore=st, prefill=1)
    for k in (4, 0, 2):
        tag, ld, st = LS[k]
        R2add("r2_clrs_" + tag, "R7.7 clear of stencil alone (Stencil8)", "P_CLEAR", 115, fmt=None, dfmt="stencil8", sload=ld, sstore=st, prefill=1)
    R2add("r2_clrds_CC", "R7.7 clear depth and stencil together (D32S8)", "P_CLEAR", 116, fmt=None, dfmt="depth32_float_stencil8", prefill=1)
    R2add("r2_clrds_CL", "R7.7 depth Clear, stencil Load (D32S8)", "P_CLEAR", 117, fmt=None, dfmt="depth32_float_stencil8", sload=LA_LOAD, prefill=1)
    R2add("r2_clrds_LC", "R7.7 depth Load, stencil Clear (D32S8)", "P_CLEAR", 118, fmt=None, dfmt="depth32_float_stencil8", dload=LA_LOAD, prefill=1)
    R2add("r2_clrcds", "R7.7 colour + depth + stencil clear in one pass (no draw)", "P_CLEAR", 119, dfmt="depth32_float_stencil8", prefill=1)
    for w, h in ((1, 1), (31, 31), (33, 33), (64, 64), (65, 65), (100, 100), (255, 255), (256, 256), (257, 257), (1000, 600), (1920, 1080), (3840, 2160)):
        r = R2add("r2_clrsz_%dx%d" % (w, h), "R7.7: clear at a target size (tile count, non multiples of the tile)", "P_CLEAR", 122, w=w, h=h)
        if w >= 1920:
            r["capmb"], r["maxdump"] = 64, 4
    R2add("r2_clrsz_ms4_1920x1080", "R7.7: 4x MSAA clear + resolve at 1080p", "P_CLEAR", 125, w=1920, h=1080, ns=4, capmb=64, maxdump=4)
    R2add("r2_clrsz_dcs_1920x1080", "R7.7: colour+depth+stencil clear at 1080p", "P_CLEAR", 126, w=1920, h=1080, dfmt="depth32_float_stencil8", capmb=64, maxdump=4)
    for tag, f in (("bgra8", "bgra8_unorm"), ("srgb8", "rgba8_unorm_srgb"), ("rgba16f", "rgba16_float"), ("rgba32f", "rgba32_float"), ("r8", "r8_unorm"),
                   ("rg8", "rg8_unorm"), ("rgb10a2", "rgb10a2_unorm"), ("r16f", "r16_float"), ("r32f", "r32_float"), ("rg16f", "rg16_float"),
                   ("rgba16u", "rgba16_unorm")):
        R2add("r2_clrfmt_" + tag, "G16: clear of a colour target in each format (clear value encoding in the attachment page)", "P_CLEAR", 129, fmt=f)
    R2add("r2_clrfmt_rgba16f_1920x1080", "G16: 1080p rgba16f clear (compressed colour target layout)", "P_CLEAR", 130, fmt="rgba16_float", w=1920, h=1080, capmb=64, maxdump=4)
    R2add("r2_clrfmt_bgra8_1920x1080", "G16: 1080p bgra8 clear", "P_CLEAR", 131, fmt="bgra8_unorm", w=1920, h=1080, capmb=64, maxdump=4)
    # ---- tier 6: the triangle and its one-change variants
    R2add("r2_t0", "R7.1 R7.2: the smallest triangle, baseline for every r2_t_* diff", "P_MINTRI", 135)
    R2add("r2_t_vs2", "R7.2: another vertex shader, same fragment shader and same output", "P_MINTRI", 136, vs="vs_min2")
    R2add("r2_t_vsbuf", "R7.2: vertex shader reading positions from a vertex buffer at offset 0", "P_MINTRI", 137, vs="vs_buf", vbo_off=0)
    R2add("r2_t_fs2", "R7.2: another fragment shader (other constants), same vertex shader", "P_MINTRI", 138, fs="fs_min2")
    R2add("r2_t_fspos", "R7.2: another fragment shader (reads the position), same vertex shader", "P_MINTRI", 139, fs="fs_pos")
    R2add("r2_t_2tri", "R7.1: two triangles in one draw of 6 vertices", "P_MINTRI", 140, nverts=6)
    R2add("r2_t_2draw", "R7.1: two draws of one triangle each (vertexStart 0 and 3)", "P_MINTRI", 141, draws=2)
    for off in (16, 64, 256, 4096):
        R2add("r2_t_vbo%d" % off, "R7.1: vertex buffer bound at another byte offset (state word with the shifted VA)", "P_MINTRI", 142, vs="vs_buf", vbo_off=off)
    R2add("r2_t_vp", "R7.1: smaller viewport (8,8,48,40)", "P_MINTRI", 143, vp=1)
    R2add("r2_t_vp_depth", "R7.1: viewport with depth range 0.25..0.75 (depth attachment)", "P_MINTRI", 144, vp=2, dfmt="depth32_float", depthtest=1)
    R2add("r2_t_scissor", "R7.1: scissor 16,16,32,32", "P_MINTRI", 145, sc=1)
    R2add("r2_t_vp_scissor", "R7.1: viewport and scissor together", "P_MINTRI", 146, vp=1, sc=1)
    for (c, wv), tg in zip(((1, 1), (1, 0), (2, 1), (2, 0)), ("back_ccwfront", "back_cwfront", "front_ccwfront", "front_cwfront")):
        R2add("r2_t_cull_" + tg, "R7.1: cull mode x front-face winding (the triangle is counter-clockwise on screen)", "P_MINTRI", 148, cull=c, wind=wv + 1)
    for i, wv in enumerate((1, 2)):
        R2add("r2_t_cull_none_%s" % ("ccw" if i else "cw"), "R7.1: winding set, culling off", "P_MINTRI", 149, wind=wv)
    R2add("r2_t_depth0", "R7.1: depth attachment and test, no bias (baseline for the bias scenes)", "P_MINTRI", 150, vs="vs_tilt", dfmt="depth32_float", depthtest=1)
    for bi, bn in zip((1, 2, 3, 4), ("const", "slope", "slope_clamp", "const_half")):
        R2add("r2_t_bias_" + bn, "R7.1 G20: depth bias constant / slope scale / clamp on a tilted triangle", "P_MINTRI", 152, vs="vs_tilt", dfmt="depth32_float", depthtest=1, bias=bi)
    R2add("r2_t_wmask0", "R7.1: colour write mask none (the draw writes nothing)", "P_MINTRI", 153, wmask0=1)
    R2add("r2_t_depthonly", "R7.1: depth-only draw, no colour attachment, no fragment function", "P_MINTRI", 154, fmt=None, dfmt="depth32_float", fs="", depthtest=1, prefill=0)
    for t in (16, 32, 48, 64, 128, 256):
        R2add("r2_t_scis%d" % t, "R7.1: one fullscreen triangle, scissor NxN at the origin of a 256x256 target (tile count steps; tile size unknown)", "P_MINTRI", 156,
              vs="vs_full", w=256, h=256, sc=100 + t)
    R2add("r2_t_2pso_fs", "R7.3: two pipelines in one pass, same vertex shader, different fragment shaders (A then B)", "P_2PSO", 157, vs2="vs_min", fs2="fs_min2", seq="AB")
    R2add("r2_t_2pso_vs", "R7.3: two pipelines in one pass, different vertex shaders, same fragment shader", "P_2PSO", 158, vs2="vs_min2", fs2="fs_min", seq="AB")
    R2add("r2_t_2pso_both", "R7.3: two pipelines in one pass, both shaders differ", "P_2PSO", 159, vs2="vs_min2", fs2="fs_pos", seq="AB")
    R2add("r2_t_2pso_aba", "R7.3: pipeline A, B, then A again (re-bind, shader selection per draw)", "P_2PSO", 160, vs2="vs_min", fs2="fs_min2", seq="ABA")
    R2add("r2_t_2pso_same", "R7.3: the same pipeline bound twice (control for the A/B scenes)", "P_2PSO", 161, vs2="vs_min", fs2="fs_min", seq="AB")
    R2add("r2_t_nodraw_vp", "R7.7: pass with a pipeline, viewport and scissor set but zero draws", "P_NODRAW", 162, vp=1, sc=1)
    R2add("r2_t_nodraw_plain", "R7.7: pass with a pipeline set and zero draws", "P_NODRAW", 163)
    R2add("r2_t_draw0", "R7.7: one draw call with vertexCount 0", "P_DRAW0", 164, vp=1)
    # ---- tier 8
    wd = "ISA:frag (f32dfdx, f32dfdy, qRed*, quadbfly, pixinfo, imgwci, ldcfr, cem_calc): "
    fr = [(170, "r2_f_dfdx", "fs_dfdx", "dfdx of a varying", 1, "G_VARY", "vs_main"), (170, "r2_f_dfdy", "fs_dfdy", "dfdy of a varying", 1, "G_VARY", "vs_main"),
          (170, "r2_f_fwidth", "fs_fwidth", "fwidth of a colour varying", 1, "G_VARY", "vs_main"),
          (171, "r2_f_quad", "fs_quad", "quad_sum / quad_max / quad_broadcast in a fragment shader", 1, "G_VARY", "vs_main"),
          (171, "r2_f_half", "fs_half", "half-precision fragment math", 1, "G_VARY", "vs_main"),
          (172, "r2_f_smask", "fs_smask", "[[sample_mask]] output, 4x MSAA", 4, "G_VARY", "vs_main"),
          (172, "r2_f_pointcoord", "fs_pc", "[[point_coord]]", 1, "G_POINTS", "vs_point"),
          (172, "r2_f_front", "fs_front", "[[front_facing]]", 1, "G_OVLREV", "vs_main"),
          (173, "r2_f_bary", "fs_bary", "[[barycentric_coord]]", 1, "G_VARY", "vs_main"),
          (173, "r2_f_interp_flat", "fs_i_flat", "flat interpolation", 1, "G_VARY", "vs_i_flat"),
          (174, "r2_f_interp_noperspective", "fs_i_noperspective", "center_no_perspective interpolation", 1, "G_VARY", "vs_i_noperspective"),
          (174, "r2_f_interp_centroid", "fs_i_centroid", "centroid_perspective, 4x MSAA", 4, "G_VARY", "vs_i_centroid"),
          (175, "r2_f_interp_sample", "fs_i_sample", "sample_perspective, 4x MSAA", 4, "G_VARY", "vs_i_sample")]
    for ln, n, f, w, ns, geom, vs in fr:
        R2add(n, wd + w, "P_GEOM", ln, fs=f, vs=vs, ns=ns, geom=geom)
    R2add("r2_f_fbfetch", "ISA:frag: fragment shader reading the framebuffer ([[color(0)]] input, programmable blending), load action Load", "P_GEOM", 178,
          fs="fs_fbf", vs="vs_main", geom="G_VARY", cload=LA_LOAD, prefill=1)
    R2add("r2_f_layered", "G18: layered rendering, 4 slices, instance id selects the layer ([[render_target_array_index]])", "P_LAYER", 179, vs="vs_layer", fs="fs_layer")
    R2add("r2_tile_fn", "ISA:tile (allocate_uvb, ldtps, sttps, atomictps, imageblock): a tile function after a draw", "P_TILE", 181, vs="vs_min", fs="fs_min")
    for n, nn in zip((1000, 10000, 100000, 1000000), ("1k", "10k", "100k", "1m")):
        R2add("r2_geo_" + nn, "G21 R7.8: n small triangles in one draw (no varyings), 2048x2048: tiler heap growth, steps", "P_GEO", 186,
              vs="vs_geo", fs="fs_min", w=2048, h=2048, tris=n, tsize=f32(0.01), bench=3, capmb=8, maxdump=4)
        R2add("r2_geo8_" + nn, "G21 R7.8: n triangles with 8 varyings each (vs_proc/fs_big), 2048x2048", "P_GEO", 187,
              vs="vs_proc", fs="fs_big", w=2048, h=2048, tris=n, tsize=0.0, bench=3, capmb=8, maxdump=4)
    R2add("r2_geo_4m", "G21: 4M tiny triangles, no varyings (parameter buffer growth beyond the default)", "P_GEO", 191, vs="vs_geo", fs="fs_min", w=2048, h=2048,
          tris=4000000, tsize=f32(0.005), bench=2, capmb=8, maxdump=4)
    R2add("r2_geo_partial", "G21 R7.8: 1M large overlapping triangles with depth test at 4096x4096 (overdraw, partial render)", "P_GEO", 192, vs="vs_geo", fs="fs_min",
          w=4096, h=4096, dfmt="depth32_float", depthtest=1, tris=1000000, tsize=f32(0.1), bench=2, capmb=8, maxdump=4)
    R2add("r2_geo8_4m", "G21: 4M triangles with 8 varyings (12M vertices: forces tiler heap growth / partial render)", "P_GEO", 194, vs="vs_proc", fs="fs_big",
          w=2048, h=2048, tris=4000000, bench=1, capmb=8, maxdump=4)
    # ---- gate 21 scenes of obcap_render3.h: plain RS2 rows run by run_render2
    for n, nn in zip((10000, 100000, 1000000), ("10k", "100k", "1m")):
        r = R2add("r3_geo_%s_256" % nn, "G21: n small triangles in one draw (vs_geo, no varyings) on a 256x256 rgba8 target, Clear/Store: tiler pool growth with a target that fits the replay",
                  "P_GEO", 70, vs="vs_geo", fs="fs_min", w=256, h=256, tris=n, tsize=f32(0.01), bench=2, capmb=16, maxdump=4)
        r["src"] = SRC_R3
    return R2


# ======================================================================================= run_render2
def prefill_step(attachments, what):
    return step("prefill_pass", "unarmed fill pass before the captured pass (empty render encoder, load Clear + store Store on every attachment): " + what,
                attachments=attachments)


def scene_r2(s):
    name, W, H, ns = s["name"], s["w"], s["h"], s["ns"]
    fmt, dfmt, prog = s["fmt"], s["dfmt"], P_[s["prog"]]
    hasC, hasD, hasS = fmt is not None, has_depth(dfmt), has_stencil(dfmt)
    layer = prog == P_["P_LAYER"]
    assert not (ns > 1 and dfmt), "multisampled depth is not used by any round-2 scene"
    pre = bool(s["prefill"] and ns == 1)
    # ---- targets
    color = []
    pre_att = []
    if hasC:
        ctex = ti("color0", "2d_array" if layer else "2d", fmt, W, H, array_length=4 if layer else 1)
        if ns > 1:
            mtex = ti("msaa0", "2d_multisample", fmt, W, H, samples=ns, storage="private", usage=("render_target",))
            color.append(catt(0, fmt, W, H, ns, "clear", "resolve", CLEAR_11223344, mtex, resolve=ctex))
        else:
            color.append(catt(0, fmt, W, H, 1, LA_NAME[s["cload"]], SA_NAME[s["cstore"]], CLEAR_11223344, ctex,
                              init=init_pre(list(PREFILL_COLOR)) if pre else None))
        if pre:
            pre_att.append({"attachment": "color0", "clear": list(PREFILL_COLOR), "store": "store"})
    depth = stencil = None
    if dfmt:
        dtex = ti("depth", "2d", dfmt, W, H, usage=("render_target",))
        if hasD:
            depth = datt(dfmt, W, H, 1, LA_NAME[s["dload"]], SA_NAME[s["dstore"]], 1.0 if s["depthtest"] else 0.75, dtex,
                         init=init_pre([0.25]) if pre else None)
            if pre:
                pre_att.append({"attachment": "depth", "clear": 0.25, "store": "store"})
        if hasS:
            stencil = datt(dfmt, W, H, 1, LA_NAME[s["sload"]], SA_NAME[s["sstore"]], 0x55, dtex, init=init_pre([0x33]) if pre else None)
            if pre:
                pre_att.append({"attachment": "stencil", "clear": 0x33, "store": "store"})
    tg = targets(W, H, color, depth, stencil, layers=4 if layer else 1, rta_len=4 if layer else None)
    setup = [prefill_step(pre_att, "colour (0.9, 0.1, 0.3, 0.7), depth 0.25, stencil 0x33 where the scene has them")] if pre else []
    # ---- state
    drawing = prog != P_["P_CLEAR"]
    vpl = None
    if s["vp"] == 1:
        vpl = [vp(8.0, 8.0, 48.0, 40.0, 0.0, 1.0)]
    elif s["vp"] == 2:
        vpl = [vp(0.0, 0.0, float(W), float(H), 0.25, 0.75)]
    scis = None
    if s["sc"] == 1:
        scis = [rect(16, 16, 32, 32)]
    elif s["sc"] > 100:
        scis = [rect(0, 0, s["sc"] - 100, s["sc"] - 100)]
    cull = {0: "none", 1: "back", 2: "front"}[s["cull"]]
    ff = "ccw" if s["wind"] == 2 else "cw"
    bias = {0: None, 1: (1000000.0, 0.0, 0.0), 2: (0.0, 100.0, 0.0), 3: (0.0, 100.0, 0.01), 4: (500000.0, 0.0, 0.0)}[s["bias"]]
    rasters = {"rs0": rstate(W, H, viewports=vpl, scissors=scis, cull=cull, ff=ff, bias=bias)}
    dss = {"ds_default": DS_DEFAULT}
    dsname = "ds_default"
    if hasD and s["depthtest"]:
        st, _, _ = mkds("D_LESS", hasS, 0)
        dss["ds0"] = st
        dsname = "ds0"
    # ---- pipelines
    pipes, draws, buffers, shaders = [], [], [], {}
    notes = []
    topo = "point" if s["geom"] == "G_POINTS" else "unspecified"
    if layer:
        topo = "triangle"

    def mkpso(nm, vs, fs):
        cols = [pcolor(0, fmt, None, "" if s["wmask0"] else "rgba")] if hasC else []
        return pipe(nm, vs, fs or None, cols, depth=dfmt if hasD else None, stencil=dfmt if hasS else None, ns=ns, topo=topo)
    verts = None
    if drawing:
        pipes.append(mkpso("psoA", s["vs"], s["fs"]))
        shaders.update(shaders_for(s["vs"], s["fs"]))
        if prog == P_["P_2PSO"]:
            pipes.append(mkpso("psoB", s["vs2"], s["fs2"]))
            shaders.update(shaders_for(s["vs2"], s["fs2"]))
    else:
        notes.append("P_CLEAR: no pipeline is built and nothing is drawn; the pass only performs the load/store actions")
    nv = s["nverts"]
    prim = "triangles"
    vb_bind = []
    if prog == P_["P_GEOM"]:
        verts = make_verts(s["geom"])
        nv = len(verts)
        buffers.append(vtx_buffer("vertex", verts))
        vb_bind = [b_buf("vertex", 0, "vertex", 0)]
        if s["geom"] == "G_POINTS":
            prim = "points"
    if prog == P_["P_MINTRI"] and s["vs"] == "vs_buf":
        off = s["vbo_off"]
        tri = [-0.8, -0.8, 0.5, 1, 0.8, -0.8, 0.5, 1, 0.0, 0.8, 0.5, 1, -0.8, 0.1, 0.5, 1, 0.8, 0.1, 0.5, 1, 0.0, 0.9, 0.5, 1]
        segs = ([{"zero": off}] if off else []) + [seg_f32(tri), {"zero": 64}]
        buffers.append(buf("vertex", segs))
        vb_bind = [b_buf("vertex", 0, "vertex", off)]

    def D(pl="psoA", **kw):
        kw.setdefault("bindings", vb_bind)
        return draw(pl, "rs0", dsname, prim=kw.pop("prim", prim), **kw)
    if drawing:
        if prog == P_["P_NODRAW"]:
            notes.append("P_NODRAW: pipeline, viewport and scissor are set on the encoder but no draw call is issued")
        elif prog == P_["P_DRAW0"]:
            draws.append(D(vc=0))
        elif prog == P_["P_2PSO"]:
            for i, ch in enumerate(s["seq"]):
                draws.append(D("psoA" if ch == "A" else "psoB", vc=3, first=3 * (i & 1)))
        elif prog == P_["P_GEO"]:
            geosz = s["tsize"]
            gb = []
            if s["vs"] == "vs_geo":
                gb = [b_bytes("vertex", 0, {"f32": [f32(geosz)]})]
            left, start, maxv = s["tris"] * 3, 0, 3000000
            while left:
                c = min(left, maxv)
                draws.append(D(vc=c, first=start, bindings=gb))
                start += c
                left -= c
            if s["bench"]:
                notes.append("after the armed pass the program re-submits the same pass %d more times, unarmed (timing only)" % s["bench"])
        elif prog == P_["P_LAYER"]:
            draws.append(D(vc=3, inst=4))
        elif prog == P_["P_TILE"]:
            draws.append(D(vc=3))
            tp = pipe("tile0", None, None, [pcolor(0, fmt, None, "rgba")], kind="tile", tile_function="tile_k", tgm=True)
            pipes.append(tp)
            shaders["tile_k"] = {"stage": "tile", "entry": "tile_k", "source": MSL_SOURCES["TILE_tile_k"], "prelude": P2, "language_version": "default", "fast_math": True}
            tp["color_attachments"][0]["blend"] = None
            draws.append(draw("tile0", "rs0", dsname, prim=None, kind="dispatch_tile", vc=None, inst=None, tile={"threads_per_tile": [32, 32, 1]}))
        elif s["draws"] == 2:
            draws.append(D(vc=3, first=0))
            draws.append(D(vc=3, first=3))
        else:
            draws.append(D(vc=nv))
    if ns > 1 and hasC:
        notes.append("multisampled: the pass renders into msaa0 (private) and resolves into color0; the table's cload/cstore are overridden "
                     "(load Clear, store MultisampleResolve) so the program's load=/store= log fields do not show the real actions")
    tbl = {"prog": P_[s["prog"]], "fmt": fnum(fmt), "dfmt": fnum(dfmt), "ns": ns, "w": W, "h": H, "cload": s["cload"], "dload": s["dload"],
           "cstore": s["cstore"], "dstore": s["dstore"], "sload": s["sload"], "sstore": s["sstore"], "prefill": s["prefill"]}
    cap = ("the scene's only armed render pass" + (" (a prefill pass ran before it, see setup)" if pre else ""))
    table = ("RS2 row added by R2add in build_r2() (obcap_render2.h:%d)" % s["line"]) if s["src"] == SRC_R2 else \
        "RS2 row added by R2add in build_r3() gate 21 (obcap_render3.h:%d)" % s["line"]
    pv = prov(s["src"], s["line"], table, "run_render2", s["why"], None, tbl, cap, notes)
    return make_scene(name, pv, setup, tg, resources(buffers), shaders, rasters, dss, pipes, draws)


# ======================================================================================= round 3 table (obcap_render3.h build_r3)
R3 = []


def R3add(name, why, gate, prog, line, **kw):
    r = dict(name=name, why=why, gate=gate, prog=prog, fmt="rgba8_unorm", dfmt=None, ns=1, w=64, h=64, geom="G_VARY", ds="D_NONE",
             vs="vs_main", fs="fs_vary", cstore=SA_STORE, dstore=SA_STORE, sstore=SA_STORE, readout=0, a2c=0, clamp=0, occl=0, ctex="CT_NONE",
             rt="RT_NONE", sub=0, noopt=0, lossy=0, line=line)
    r.update(kw)
    R3.append(r)
    return r


SA_RESOLVE_, SA_STORE_RESOLVE_ = 2, 3


def build_r3():
    del R3[:]
    a = R3add
    a("r3_a2c", "G20: alphaToCoverageEnabled, 4x MSAA, fragment alpha = u across a quad, StoreAndMultisampleResolve + per-sample read-out", "20", "Q_GEOM", 74,
      ns=4, geom="G_QUAD", fs="fs_a2c", a2c=1, cstore=3, readout=1)
    a("r3_a2c_off", "G20: control for r3_a2c: same shader and 4x MSAA, alphaToCoverage off", "20", "Q_GEOM", 76, ns=4, geom="G_QUAD", fs="fs_a2c", cstore=3, readout=1)
    a("r3_a2c_1x", "G20: alphaToCoverageEnabled at 1 sample (alpha dithering / threshold without MSAA)", "20", "Q_GEOM", 78, geom="G_QUAD", fs="fs_a2c", a2c=1)
    a("r3_depthclamp", "G20: depthClipMode Clamp, triangle with vertex z -0.5 / 1.5 / 0.5, D32F depth Always+write", "20", "Q_GEOM", 80,
      dfmt="depth32_float", geom="X_PROC3", vs="vs_zout", ds="D_ALWAYS", clamp=1)
    a("r3_depthclip", "G20: control for r3_depthclamp: same triangle, default depth clip (clipped at z<0 and z>1)", "20", "Q_GEOM", 82,
      dfmt="depth32_float", geom="X_PROC3", vs="vs_zout", ds="D_ALWAYS")
    a("r3_scis_array", "G20: two viewports and two scissor rects (setViewports/setScissorRects count 2), vertex shader writes [[viewport_array_index]] = instance id, 2 instances",
      "20", "Q_GEOM", 84, geom="X_PROC3_I2", vs="vs_vparr", fs="fs_vary")
    for ln, n, dsn, g, w in ((87, "r3_st_inc_store", "D_ST_INC", "G_OVL", "increment-clamp then compare equal 1"),
                             (87, "r3_st_repl_store", "D_ST_REPL", "G_OVL", "replace with ref 5 then compare not-equal"),
                             (88, "r3_st_invert_store", "D_ST_INV", "G_OVL", "invert then compare with read mask 0xf0"),
                             (88, "r3_st_twosided_store", "D_ST_TWO", "G_OVLREV", "front increment-wrap, back decrement-wrap")):
        a(n, "G20: stencil op %s, D32S8 with depth Store and stencil Store (the r_st_* scenes stored the stencil as DontCare)" % w, "20", "Q_GEOM", ln,
          dfmt="depth32_float_stencil8", geom=g, ds=dsn)
    a("r3_st_s8_store", "G20: stencil increment-clamp on a Stencil8 attachment with Store, colour target present", "20", "Q_GEOM", 91, dfmt="stencil8", geom="G_OVL", ds="D_ST_INC")
    a("r3_occl_bool", "G20: visibilityResultMode Boolean, 2 draws (A near, B far and partly hidden), own 256-byte buffer, dumped before and after", "20", "Q_GEOM", 93,
      dfmt="depth32_float", geom="G_OVL", ds="D_LESS", occl=1)
    a("r3_occl_count", "G20: control for r3_occl_bool: Counting mode, same two draws", "20", "Q_GEOM", 95, dfmt="depth32_float", geom="G_OVL", ds="D_LESS", occl=2)
    a("r3_restart16", "G18: triangle strip with u16 indices, 0xffff (primitive restart) in the middle: two strips of 4 vertices", "18", "Q_GEOM", 98, geom="X_RESTART16")
    a("r3_restart32", "G18: triangle strip with u32 indices, 0xffffffff (primitive restart) in the middle", "18", "Q_GEOM", 99, geom="X_RESTART32")
    a("r3_basevertex", "G18: drawIndexedPrimitives baseVertex 3 (indices 0,1,2 -> vertices 3,4,5)", "18", "Q_GEOM", 100, geom="X_BASEV")
    a("r3_baseinst", "G18: drawPrimitives instanceCount 2 baseInstance 2 (instance_id includes the base, base_instance given)", "18", "Q_GEOM", 101, geom="X_BASEI", vs="vs_binst")
    a("r3_vattr16", "G18: 16 vertex attributes in one MTLVertexDescriptor (float, float2/3/4, half2/4, uchar4n, char4n, ushort2n, short2, int, uint, uint1010102n, uchar4, short4n) + one per-instance attribute stepRate 2",
      "18", "Q_GEOM", 102, geom="X_ATTR16", vs="vs_attr16")
    a("r3_vbuf_multi", "G18: [[stage_in]] from 3 vertex buffers with different strides (16, 32, 12), buffer offsets (32, 64, 24) and attribute offsets (0, 8, 4)", "18", "Q_GEOM", 104,
      geom="X_MBUF", vs="vs_multibuf")
    a("r3_tess_quad", "G19: quad domain, pow2, factors 4 (4 edges, 2 inside), 1 patch of 4 control points", "19", "Q_TESS", 107, sub=1)
    a("r3_tess_frac_odd", "G19: triangle domain, fractionalOdd partition, edge factors 3.5, inside 4.5", "19", "Q_TESS", 108, sub=2)
    a("r3_tess_frac_even", "G19: triangle domain, fractionalEven partition, same factors as r3_tess_frac_odd", "19", "Q_TESS", 109, sub=3)
    a("r3_tess_gpu_factors", "G19: triangle pow2 factors 4 written by a compute pass in the same command buffer (factor buffer is GPU data)", "19", "Q_TESS", 110, sub=4)
    a("r3_mesh_object", "G19: object shader (payload with 2 offsets, set_threadgroups_per_grid 2) + mesh shader, one triangle per mesh threadgroup, grid 1 object threadgroup", "19", "Q_MESH", 111)
    for ln, n, f, fs in ((114, "r3_fmt_rgba16unorm", "rgba16_unorm", "fs_vary"), (114, "r3_fmt_rg16unorm", "rg16_unorm", "fs_vary"), (114, "r3_fmt_r16unorm", "r16_unorm", "fs_vary"),
                         (115, "r3_fmt_r32uint", "r32_uint", "fs_uint"), (115, "r3_fmt_rgba8uint", "rgba8_uint", "fs_uint"), (115, "r3_fmt_rgba32sint", "rgba32_sint", "fs_sint"),
                         (116, "r3_fmt_rgba8snorm", "rgba8_snorm", "fs_vary"), (116, "r3_fmt_rg11b10f", "rg11b10_float", "fs_vary")):
        a(n, "G16: the r_tri vertex-colour triangle on a colour target of this format (16-bit norm, integer, snorm, packed float)", "16", "Q_GEOM", ln, fmt=f, fs=fs)
    a("r3_rt_mip1", "G16: render into mip level 1 of a 64x64 texture with 4 levels (the other levels are prefilled by an unarmed pass); all levels read back", "16", "Q_GEOM", 118, rt="RT_MIP1")
    a("r3_rt_slice1", "G16: render into slice 1 of a 4-slice 2-D array (other slices prefilled)", "16", "Q_GEOM", 119, rt="RT_SLICE1")
    a("r3_rt_cube3", "G16: render into face 3 of a cube texture (other faces prefilled)", "16", "Q_GEOM", 120, rt="RT_CUBE3")
    a("r3_rt_3d2", "G16: render into depth plane 2 of a 64x64x4 3-D texture (other planes prefilled)", "16", "Q_GEOM", 121, rt="RT_3D2")
    for ln, n, f, ds, w in ((123, "r3_d16_only", "depth16_unorm", "D_LESS", "D16 depth-only pass"), (123, "r3_s8_only", "stencil8", "D_ST_INC", "S8 stencil-only pass"),
                            (124, "r3_d32_only", "depth32_float", "D_LESS", "D32F depth-only pass"), (124, "r3_d32s8_only", "depth32_float_stencil8", "D_ST_INC", "D32S8 depth+stencil-only pass")):
        a(n, "G16: %s, no colour attachment, no fragment function: the target is the only allocation (cross-check of the sub-range path)" % w, "16", "Q_GEOM", ln,
          fmt=None, dfmt=f, geom="G_OVL", ds=ds, fs="")
    a("r3_fbc_off", "G17: colour target with allowGPUOptimizedContents = NO (no lossless compression), Clear/Store on the r_tri triangle", "17", "Q_GEOM", 127, noopt=1)
    a("r3_fbc_lossy", "G17: colour target with compressionType = lossy (set by KVC if the SDK has the property), Clear/Store on the r_tri triangle", "17", "Q_GEOM", 128, lossy=1)
    for ln, n, k in ((131, "r3_tex_etc2_rgb8", "CT_ETC2_RGB8"), (131, "r3_tex_eac_r11", "CT_EAC_R11"), (131, "r3_tex_eac_rg11", "CT_EAC_RG11"),
                     (131, "r3_tex_eac_rgba8", "CT_EAC_RGBA8"), (131, "r3_tex_bc4", "CT_BC4"), (132, "r3_tex_bc5", "CT_BC5"), (132, "r3_tex_bc6h", "CT_BC6H"),
                     (132, "r3_tex_bc7", "CT_BC7"), (132, "r3_tex_astc_8x8", "CT_ASTC8"), (132, "r3_tex_astc_hdr", "CT_ASTC8HDR")):
        a(n, "G17: block-compressed texture of this format (hash blocks, valid encodings) sampled with nearest filtering over a full-target quad", "17", "Q_GEOM", ln,
          geom="G_QUAD", fs="fs_tex", ctex=k)
    a("r3_rt_frag", "G25: ray-triangle intersection in a fragment shader of a render pass (one primitive acceleration structure built before, 8x8 target, one ray per pixel as in r_rt)",
      "25", "Q_RTFRAG", 136, w=8, h=8)
    for nsv in (2, 4, 8):
        a("r3_ms%d_sr" % nsv, "G16/G20: MSAA triangle with StoreAndMultisampleResolve (the multisample surface is really stored), per-sample read-out", "16", "Q_GEOM", 139,
          ns=nsv, cstore=3, readout=1)
    a("r3_ms4_store", "G16: 4x MSAA triangle, storeAction Store only (no resolve), per-sample read-out", "16", "Q_GEOM", 141, ns=4, cstore=SA_STORE, readout=1)
    a("r3_ms4_resolve", "G16: 4x MSAA triangle, storeAction MultisampleResolve only, per-sample read-out of the (undefined) surface afterwards", "16", "Q_GEOM", 142, ns=4, cstore=2, readout=1)
    a("r3_ms4_smask", "G20: [[sample_mask]] 0x5 output at 4x, StoreAndMultisampleResolve, per-sample read-out", "20", "Q_GEOM", 143, ns=4, fs="fs_smask", cstore=3, readout=1)
    a("r3_ms4_sample", "G20: per-sample shading ([[sample_id]]) at 4x, StoreAndMultisampleResolve, per-sample read-out", "20", "Q_GEOM", 144, ns=4, fs="fs_sample", cstore=3, readout=1)
    a("r3_ms4_depth", "G16/G20: 4x MSAA colour + D32F depth, both Stored, depth Less with 2 overlapping triangles, per-sample read-out of colour and depth", "16", "Q_GEOM", 145,
      ns=4, dfmt="depth32_float", geom="G_OVL", ds="D_LESS", cstore=3, readout=2)
    return R3


# ======================================================================================= run_render3 family
ATTR_STRIDE = 92


def attr16_data():
    """r3_attr16_data(): 3 vertices of 92 bytes as typed segments (all offsets contiguous, so the segments concatenate)."""
    pos = [[-0.8, -0.8, 0.5, 1.0], [0.8, -0.8, 0.5, 1.0], [0.0, 0.8, 0.5, 1.0]]
    segs = []
    for i in range(3):
        a0 = f32(f32(0.1) * float(i + 1))
        a1 = [f32(f32(0.2) + f32(f32(0.05) * i)), f32(0.3)]
        a2 = [f32(0.05), f32(f32(0.1) * i), f32(0.15)]
        a4 = [0.25, f32(0.125 * float(i + 1))]
        a5 = [0.5, 0.125, 0.375, 0.0625]
        a6 = [10 + i, 20, 30, 255]
        a7 = [-10 + i, 20, -30, 127]
        a8 = [1000 * i + 500, 40000]
        a9 = [-100 + i, 200]
        a10 = -5 + i
        a11 = 7 + i
        a12 = (300 + i) | ((200 + i) << 10) | ((100 + i) << 20) | (2 << 30)
        a13 = [1 + i, 2, 3, 4]
        a14 = [1000, -2000, 3000, 4000 + i]
        segs += [{"f32": [a0]}, {"f32": a1}, {"f32": a2}, seg_f32(pos[i]), {"f16": a4}, {"f16": a5}, {"u8": a6}, {"i8": a7}, {"u16": a8},
                 {"i16": a9}, {"i32": [a10]}, {"u32": [a11]}, {"u32": [a12]}, {"u8": a13}, {"i16": a14}]
    return segs


def vdesc(g):
    if g == "X_ATTR16":
        fm = [("float", 0), ("float2", 4), ("float3", 12), ("float4", 24), ("half2", 40), ("half4", 44), ("uchar4_norm", 52), ("char4_norm", 56),
              ("ushort2_norm", 60), ("short2", 64), ("int", 68), ("uint", 72), ("uint1010102_norm", 76), ("uchar4", 80), ("short4_norm", 84)]
        attrs = [{"index": i, "format": f, "offset": o, "buffer": 0} for i, (f, o) in enumerate(fm)]
        attrs.append({"index": 15, "format": "float2", "offset": 0, "buffer": 1})
        return {"attributes": attrs, "layouts": [{"buffer": 0, "stride": ATTR_STRIDE, "step_function": "per_vertex", "step_rate": 1},
                                                 {"buffer": 1, "stride": 8, "step_function": "per_instance", "step_rate": 2}]}
    return {"attributes": [{"index": 0, "format": "float4", "offset": 0, "buffer": 0}, {"index": 1, "format": "float4", "offset": 8, "buffer": 1},
                           {"index": 2, "format": "float2", "offset": 4, "buffer": 2}],
            "layouts": [{"buffer": 0, "stride": 16, "step_function": "per_vertex", "step_rate": 1},
                        {"buffer": 1, "stride": 32, "step_function": "per_vertex", "step_rate": 1},
                        {"buffer": 2, "stride": 12, "step_function": "per_vertex", "step_rate": 1}]}


RESTART_VERTS = [V(-0.8, -0.8, 0.5, 1, 0, 0, 1, 0, 0), V(-0.8, 0.8, 0.5, 0, 1, 0, 1, 0, 0), V(-0.1, -0.8, 0.5, 0, 0, 1, 1, 0, 0), V(-0.1, 0.8, 0.5, 1, 1, 0, 1, 0, 0),
                 V(0.1, -0.8, 0.5, 1, 0, 1, 1, 0, 0), V(0.1, 0.8, 0.5, 0, 1, 1, 1, 0, 0), V(0.8, -0.8, 0.5, 1, 1, 1, 1, 0, 0), V(0.8, 0.8, 0.5, 0.5, 0.5, 0.5, 1, 0, 0)]


def r3_verts(g):
    if g in ("X_RESTART16", "X_RESTART32"):
        return RESTART_VERTS
    if g == "X_BASEV":
        return make_verts("G_TRI2")
    if g == "X_BASEI":
        return make_verts("G_VARY")
    if GN[g] >= 100:
        return []
    return make_verts(g)


def scene_r3_geom(s):
    name, ns, g = s["name"], s["ns"], s["geom"]
    W, H = s["w"], s["h"]
    fmt, dfmt = s["fmt"], s["dfmt"]
    hasC, hasD, hasS = fmt is not None, has_depth(dfmt), has_stencil(dfmt)
    rt = s["rt"]
    notes, setup, after = [], [], []
    # ---- colour target texture
    ext_w, ext_h = W, H           # extent of the rendered level
    color = []
    if hasC:
        kw = dict(noopt=bool(s["noopt"]))
        if rt == "RT_CUBE3":
            ctex = ti("color0", "cube", fmt, W, W, **kw)
        elif rt == "RT_MIP1":
            ctex = ti("color0", "2d", fmt, W, H, mips=4, **kw)
        elif rt == "RT_SLICE1":
            ctex = ti("color0", "2d_array", fmt, W, H, array_length=4, **kw)
        elif rt == "RT_3D2":
            ctex = ti("color0", "3d", fmt, W, H, depth=4, **kw)
        else:
            ctex = ti("color0", "2d", fmt, W, H, lossy=bool(s["lossy"]), storage="private" if s["lossy"] else "shared", **kw)
        lvl = 1 if rt == "RT_MIP1" else 0
        slc = 1 if rt == "RT_SLICE1" else (3 if rt == "RT_CUBE3" else 0)
        pln = 2 if rt == "RT_3D2" else 0
        if rt == "RT_MIP1":
            ext_w, ext_h = W >> 1, H >> 1
        cs = s["cstore"]
        if ns > 1:
            mtex = ti("msaa0", "2d_multisample", fmt, W, H, samples=ns, storage="private",
                      usage=("render_target", "shader_read") if s["readout"] else ("render_target",))
            res = ctex if cs & 2 else None
            color.append(catt(0, fmt, W, H, ns, "clear", SA_NAME[cs], CLEAR_11223344, mtex, resolve=res, spare=None if cs & 2 else ctex))
            if not cs & 2:
                notes.append("no resolve texture is attached (storeAction %s); color0 is allocated but not part of the pass" % SA_NAME[cs])
        else:
            color.append(catt(0, fmt, ext_w, ext_h, 1, "clear", SA_NAME[cs], CLEAR_11223344, ctex, level=lvl, slice_=slc, plane=pln,
                              init=init_pre(list(PREFILL_COLOR)) if rt != "RT_NONE" else None))
        if s["lossy"]:
            notes.append("compressionType lossy is set through key-value coding (value 1) on the texture descriptor if the SDK responds to setCompressionType:; "
                         "the capture log says it was set; the texture is Private")
        if rt != "RT_NONE":
            nlev = 4 if rt == "RT_MIP1" else 1
            nsl = {"RT_SLICE1": 4, "RT_CUBE3": 6, "RT_3D2": 4}.get(rt, 1)
            for l in range(nlev):
                for z in range(nsl):
                    att = {"attachment": "color0", "level": l, "slice": 0 if rt == "RT_3D2" else z, "depth_plane": z if rt == "RT_3D2" else 0,
                           "clear": list(PREFILL_COLOR), "store": "store"}
                    setup.append(prefill_step([att], "colour (0.9, 0.1, 0.3, 0.7) into level %d, %s %d (own command buffer, waited)" %
                                              (l, "depth plane" if rt == "RT_3D2" else "slice", z)))
    depth = stencil = None
    dss = {"ds_default": DS_DEFAULT}
    ref = [0, 0]
    cdepth = 1.0
    if dfmt:
        dtex = ti("depth", "2d_multisample" if ns > 1 else "2d", dfmt, W, H, samples=ns, storage="private" if ns > 1 else "shared",
                  usage=("render_target", "shader_read") if s["readout"] == 2 else ("render_target",))
        if s["ds"] != "D_NONE":
            for d in range(2):
                st, ref[d], cd = mkds(s["ds"], hasS, d)
                dss["ds%d" % d] = st
                if d == 0:
                    cdepth = cd
        if hasD:
            depth = datt(dfmt, W, H, ns, "clear", SA_NAME[s["dstore"]], cdepth, dtex)
        if hasS:
            stencil = datt(dfmt, W, H, ns, "clear", SA_NAME[s["sstore"]], 0, dtex)
    vis = None
    buffers = []
    if s["occl"]:
        vis = {"name": "visibility", "size": 256, "fill_byte": 0xEE}
        buffers.append(buf("visibility", [{"fill": {"byte": 0xEE, "count": 256}}], note="dumped before and after the pass (visibility-before.bin / visibility.bin)"))
    tg = targets(ext_w, ext_h, color, depth, stencil, vis=vis)
    # ---- geometry
    verts = r3_verts(g)
    if verts:
        buffers.append(vtx_buffer("vertex", verts))
    if g == "X_RESTART16":
        buffers.append(buf("index", [{"u16": [0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7]}]))
    if g == "X_RESTART32":
        buffers.append(buf("index", [{"u32": [0, 1, 2, 3, 0xFFFFFFFF, 4, 5, 6, 7]}]))
    if g == "X_BASEV":
        buffers.append(buf("index", [{"u16": [0, 1, 2]}]))
    bind = [b_buf("vertex", 0, "vertex")] if verts and g not in ("X_ATTR16", "X_MBUF") else []
    if g == "X_ATTR16":
        buffers = [b for b in buffers if b["name"] != "vertex"]
        buffers.append(buf("vertex", attr16_data()))
        buffers.append(buf("instance-attr", [seg_f32([0.5, 0.25, 0.75, 0.125])]))
        bind = [b_buf("vertex", 0, "vertex"), b_buf("vertex", 1, "instance-attr")]
    if g == "X_MBUF":
        buffers = [b for b in buffers if b["name"] != "vertex"]
        pos = [[9, 9, 9, 9], [9, 9, 9, 9], [-0.8, -0.8, 0.5, 1], [0.8, -0.8, 0.5, 1], [0.0, 0.8, 0.5, 1]]
        uv = [[9, 9, 9], [9, 9, 9], [0, 0.0, 1.0], [0, 1.0, 1.0], [0, 0.5, 0.0]]
        buffers.append(buf("pos", [seg_f32(flat(pos))], note="2 junk vertices (9.0) precede the 3 real ones; the binding offset 32 skips them"))
        buffers.append(buf("uv", [seg_f32(flat(uv))], note="floats per vertex: pad, u, v; attribute offset 4 reads (u, v); binding offset 24 skips the 2 junk rows"))
        bind = [b_buf("vertex", 0, "pos", 32),
                b_buf("vertex", 1, None, 64, unknown=True,
                      note="the source line that creates this buffer is swallowed by a // comment (obcap_render3.h:348), so the buffer is nil: setVertexBuffer:nil offset:64; "
                           "the capture log shows BUFFER col gpu=0x0 length=0; the attribute data read from slot 1 is therefore not defined by the source. "
                           "Intended contents were float col[5][8] = 2 rows of 9.0 then rows {0,0,1,0,0,1,0,0}, {0,0,0,1,0,1,0,0}, {0,0,0,0,1,1,0,0} (colour = floats 2..5)"),
                b_buf("vertex", 2, "uv", 24)]
        notes.append("vertex buffer slot 1 is nil in the capture (source bug, see the binding note): this scene's colour attribute is not defined by the source")
    textures, samplers = [], []
    if s["ctex"] != "CT_NONE":
        textures.append(ctex_texture(s["ctex"]))
        samplers.append(mksampler("S_NEAREST"))
        bind = bind + [b_tex("fragment", 0, "source"), b_smp("fragment", 0, "sampler0")]
    # ---- pipeline
    blend_d = None
    topo = "triangle" if g == "X_PROC3_I2" else "unspecified"
    cols = [pcolor(0, fmt)] if hasC else []
    pso = pipe("pso0", s["vs"], s["fs"] or None, cols, depth=dfmt if hasD else None, stencil=dfmt if hasS else None, ns=ns, a2c=bool(s["a2c"]), topo=topo,
               layout=vdesc(g) if g in ("X_ATTR16", "X_MBUF") else None)
    # ---- raster state
    if g == "X_PROC3_I2":
        rs = rstate(W, H, viewports=[vp(0.0, 0.0, 32.0, 64.0), vp(32.0, 0.0, 32.0, 64.0)], scissors=[rect(0, 0, 32, 48), rect(40, 16, 24, 48)])
    else:
        rs = rstate(ext_w, ext_h, clip="clamp" if s["clamp"] else "clip")
    rasters = {"rs0": rs}
    # ---- draws
    draws = []

    def D(**kw):
        kw.setdefault("bindings", bind)
        return draw("pso0", "rs0", kw.pop("ds", "ds_default"), **kw)
    has_ds = s["ds"] != "D_NONE"
    if g in ("G_OVL", "G_OVLREV", "G_COPL"):
        for d in range(2):
            v = None
            if vis:
                v = {"mode": "boolean" if s["occl"] == 1 else "counting", "offset": 8 * d}
            draws.append(D(ds=("ds%d" % d) if has_ds else "ds_default", ref=ref[d] if hasS else 0, vc=3, first=3 * d, vis=v))
    elif g == "X_PROC3":
        draws.append(D(ds="ds0" if has_ds else "ds_default", vc=3))
    elif g == "X_PROC3_I2":
        draws.append(D(vc=3, inst=2))
    elif g == "X_RESTART16":
        draws.append(D(kind="draw_indexed", prim="triangle_strip", index=index("u16", "index", 9)))
    elif g == "X_RESTART32":
        draws.append(D(kind="draw_indexed", prim="triangle_strip", index=index("u32", "index", 9)))
    elif g == "X_BASEV":
        draws.append(D(kind="draw_indexed", index=index("u16", "index", 3), bvert=3))
    elif g == "X_BASEI":
        draws.append(D(vc=3, inst=2, binst=2))
    elif g in ("X_ATTR16",):
        draws.append(D(vc=3, inst=2))
    elif g == "X_MBUF":
        draws.append(D(vc=3))
    else:
        draws.append(D(vc=len(verts)))
    if s["readout"] and ns > 1:
        after.append(step("readback", MSRD_NOTE + " (colour: pack_float_to_unorm4x8 of each sample)", kernel="k", source=MSL_SOURCES["MSRD_color"], prelude=P2,
                          texture="msaa0", dispatch_threads=[W, H, 1], threads_per_threadgroup=[8, 8, 1]))
    if s["readout"] == 2 and ns > 1:
        after.append(step("readback", MSRD_NOTE + " (depth: float depth of each sample)", kernel="k", source=MSL_SOURCES["MSRD_depth"], prelude=P2,
                          texture="depth", dispatch_threads=[W, H, 1], threads_per_threadgroup=[8, 8, 1]))
    if rt != "RT_NONE":
        after.append(step("readback", "CPU read of every level / slice / plane of the render-target-view texture (getBytes)"))
        notes.append("the attachment renders into a view of the texture (level %s, slice %s, depth plane %s); the default viewport/scissor are that level's extent %dx%d (Metal default, assumed)" %
                     (1 if rt == "RT_MIP1" else 0, 1 if rt == "RT_SLICE1" else (3 if rt == "RT_CUBE3" else 0), 2 if rt == "RT_3D2" else 0, ext_w, ext_h))
    tbl = {"fmt": fnum(fmt), "dfmt": fnum(dfmt), "ns": ns, "w": W, "h": H, "cstore": s["cstore"], "dstore": s["dstore"], "sstore": s["sstore"],
           "geom": GN[g], "ds": DN[s["ds"]], "a2c": s["a2c"], "clamp": s["clamp"], "occl": s["occl"], "ctex": CT[s["ctex"]], "rt": RT_[rt]}
    pv = prov(SRC_R3, s["line"], "R3add row in build_r3() (obcap_render3.h:%d)" % s["line"], "run_r3_geom", s["why"], s["gate"], tbl,
              "the scene's only armed render pass" + (" (the prefill passes in setup ran before it, unarmed)" if setup else ""), notes)
    sh = shaders_for(s["vs"], s["fs"])
    return make_scene(name, pv, setup, tg, resources(buffers, textures, samplers), sh, rasters, dss, [pso], draws, after)


def scene_r3_tess(s):
    v = s["sub"]
    factors = [0x4400] * 6
    if v in (2, 3):
        factors = [0x4300] * 3 + [0x4480, 0x4400, 0x4400]
    pv = prov(SRC_R3, s["line"], "R3add row in build_r3() (obcap_render3.h:%d)" % s["line"], "run_r3_tess", s["why"], s["gate"],
              {"variant": v}, "the scene's only armed render pass" + (" (preceded in the same command buffer by the k_tf compute pass, see setup)" if v == 4 else ""),
              ["factor buffer layout: 3 edge factors then the inside factor (quad: 4 edges then 2 inside), IEEE half"])
    return scene_tess_common(s["name"], pv, v, False, CLEAR_11223344, factors, v == 4, 16)


def scene_r3_mesh(s):
    tex = ti("color0", "2d", "rgba8_unorm", 64, 64)
    tg = targets(64, 64, [catt(0, "rgba8_unorm", 64, 64, 1, "clear", "store", CLEAR_11223344, tex)])
    lib = MSL_SOURCES["MESH_obj"]
    sh = shaders_for("fs_mesh")
    sh["os_main"] = {"stage": "object", "entry": "os_main", "source": lib, "prelude": P1, "language_version": "3.0", "fast_math": True}
    sh["ms_obj"] = {"stage": "mesh", "entry": "ms_obj", "source": lib, "prelude": P1, "language_version": "3.0", "fast_math": True}
    mesh = {"object_function": "os_main", "mesh_function": "ms_obj", "max_vertices": 3, "max_primitives": 1, "topology": "triangle",
            "payload": {"type": "OPayload", "fields": [{"name": "offs", "type": "float", "count": 2}], "size": 8}}
    p = pipe("pso0", None, "fs_mesh", [pcolor(0, "rgba8_unorm")], kind="mesh", mesh=mesh)
    d = draw("pso0", "rs0", "ds_default", prim=None, kind="draw_mesh", vc=None, inst=None,
             mesh_draw={"threadgroups_per_grid": [1, 1, 1], "threads_per_object_threadgroup": [1, 1, 1], "threads_per_mesh_threadgroup": [32, 1, 1]},
             note="the object shader (thread 0) writes payload offs = {-0.5, 0.5} and launches 2 mesh threadgroups (set_threadgroups_per_grid(2,1,1))")
    pv = prov(SRC_R3, s["line"], "R3add row in build_r3() (obcap_render3.h:%d)" % s["line"], "run_r3_mesh", s["why"], s["gate"], {},
              "the scene's only armed render pass", [])
    return make_scene(s["name"], pv, [], tg, resources(), sh, {"rs0": rstate(64, 64)}, {"ds_default": DS_DEFAULT}, [p], [d])


def scene_r3_rtfrag(s):
    W = H = s["w"]
    tex = ti("color0", "2d", "rgba8_unorm", W, H)
    tg = targets(W, H, [catt(0, "rgba8_unorm", W, H, 1, "clear", "store", CLEAR_11223344, tex)])
    bufs = [buf("rt-vertices", [seg_f32([-0.8, -0.8, 0.0, 0.8, -0.8, 0.0, 0.0, 0.8, 0.0])])]
    accel = [{"name": "as0", "description": "primitive acceleration structure over one triangle, built by an unarmed command buffer before the pass",
              "geometry": {"vertex_buffer": "rt-vertices", "vertex_stride": 12, "triangle_count": 1}, "size": None, "unknown": True,
              "note": "size comes from accelerationStructureSizesWithDescriptor: at run time (not defined by the source)"}]
    setup = [step("acceleration_structure_build", "accelerationStructureCommandEncoder buildAccelerationStructure:as0 (own command buffer, waited)",
                  acceleration_structure="as0", scratch="private buffer of the size the device reports (min 16 bytes)")]
    sh = {n: {"stage": st, "entry": n, "source": _RTFRAG_SRC, "prelude": PRT, "language_version": "3.0", "fast_math": True}
          for n, st in (("vs_rtf", "vertex"), ("fs_rtf", "fragment"))}
    sh["vs_rtf"]["fast_math"] = sh["fs_rtf"]["fast_math"] = True
    p = pipe("pso0", "vs_rtf", "fs_rtf", [pcolor(0, "rgba8_unorm")])
    d = draw("pso0", "rs0", "ds_default", vc=3,
             bindings=[b_as("fragment", 0, "as0", note="setFragmentAccelerationStructure:atBufferIndex:0 plus useResource:usage:Read stages:Fragment")])
    pv = prov(SRC_R3, s["line"], "R3add row in build_r3() (obcap_render3.h:%d)" % s["line"], "run_r3_rtfrag", s["why"], s["gate"], {},
              "the scene's only armed render pass (the acceleration structure was built before in an unarmed command buffer)",
              ["fast math: the library is compiled with default MTLCompileOptions (fastMathEnabled not set; Metal default is YES, assumed)"])
    return make_scene(s["name"], pv, setup, tg, resources(bufs, accel=accel), sh, {"rs0": rstate(W, H)}, {"ds_default": DS_DEFAULT}, [p], [d])


def scene_r3(s):
    p = s["prog"]
    if p == "Q_TESS":
        return scene_r3_tess(s)
    if p == "Q_MESH":
        return scene_r3_mesh(s)
    if p == "Q_RTFRAG":
        return scene_r3_rtfrag(s)
    return scene_r3_geom(s)


# ======================================================================================= driver
SKIPPED = {
    "r_dep_d24s8": "no render pass in the capture: the program logs 'SKIP: Depth24Unorm_Stencil8 not supported' on this device (the table row is still transcribed in R_ROWS)",
    "r_rt": "no render pass: run_rt builds an acceleration structure and runs a compute kernel (inventory: 'no render record in the capture')",
}


def all_scenes():
    out = {}
    for row in R_ROWS:
        if row[1] in SKIPPED:
            continue
        out[row[1]] = scene_r(row)
    out["r_tess"] = scene_r_tess("r_tess", False)
    out["r_tess_wire"] = scene_r_tess("r_tess_wire", True)
    out["r_mesh"] = scene_r_mesh()
    for s in build_r2():
        out[s["name"]] = scene_r2(s)
    for s in build_r3():
        out[s["name"]] = scene_r3(s)
    return out


def render_all():
    res = {}
    for name, sc in all_scenes().items():
        errs = scenedesc.validate(sc)
        if errs:
            raise SystemExit("%s does not validate: %s" % (name, "; ".join(errs[:5])))
        res[name] = scenedesc.dumps(sc)
    return res


def verify_source(root):
    """Compare the embedded MSL and the table line numbers with the .h files of the gpu-cap3 worktree."""
    d = os.path.join(root, "tools", "agxcap")
    texts = {f: open(os.path.join(d, f)).read() for f in ("obcap_render.h", "obcap_render2.h", "obcap_render3.h")}
    allh = "\n".join(texts.values())
    bad = []
    for k, v in MSL_SOURCES.items():
        if v not in allh:
            bad.append("MSL %s not found verbatim" % k)
    for ln in _RTFRAG_SRC.split("\n"):
        frag = ln.strip()
        if frag and "\\n" not in frag:
            core = frag.replace('"', '\\"') if False else frag
            if core.replace("\\", "") not in allh.replace("\\n\"", "").replace("\"\n    \"", "").replace('\\"', '"') and core[:40] not in allh:
                bad.append("rt-frag line not found: " + core[:50])
    for row in R_ROWS:
        txt = texts["obcap_render.h"].split("\n")[row[0] - 1]
        if '"%s"' % row[1] not in txt:
            bad.append("R_ROWS line %d does not hold %s" % (row[0], row[1]))
    for s in build_r2():
        f = {SRC_R2: "obcap_render2.h", SRC_R3: "obcap_render3.h"}[s["src"]]
        txt = texts[f].split("\n")[s["line"] - 1]
        if "R2add" not in txt and s["name"] not in txt and s["name"].split("_")[0] + "_" not in txt:
            bad.append("%s line %d: %s" % (s["name"], s["line"], txt[:60]))
    for s in build_r3():
        txt = texts["obcap_render3.h"].split("\n")[s["line"] - 1]
        if "R3add" not in txt and s["name"] not in txt:
            bad.append("%s line %d: %s" % (s["name"], s["line"], txt[:60]))
    return bad


def main(argv):
    if "--verify-source" in argv:
        bad = verify_source(argv[argv.index("--verify-source") + 1])
        for b in bad:
            print("MISMATCH", b)
        print("verify-source:", "OK" if not bad else "%d mismatches" % len(bad))
        return 1 if bad else 0
    res = render_all()
    if "--check" in argv:
        diff = [n for n, t in res.items() if not os.path.exists(os.path.join(OUT_DIR, n + ".json")) or open(os.path.join(OUT_DIR, n + ".json")).read() != t]
        extra = [f for f in os.listdir(OUT_DIR) if f.endswith(".json") and f[:-5] not in res] if os.path.isdir(OUT_DIR) else []
        print("check:", len(res), "scenes,", len(diff), "differ,", len(extra), "extra files")
        return 1 if diff or extra else 0
    os.makedirs(OUT_DIR, exist_ok=True)
    for f in os.listdir(OUT_DIR):
        if f.endswith(".json") and f[:-5] not in res:
            os.remove(os.path.join(OUT_DIR, f))
    for n, t in res.items():
        with open(os.path.join(OUT_DIR, n + ".json"), "w") as fh:
            fh.write(t)
    print("wrote %d scene descriptions to %s" % (len(res), OUT_DIR))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
