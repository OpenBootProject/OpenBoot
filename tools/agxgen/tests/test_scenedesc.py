# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tests of the scene description (schema, dataclasses, scenes/*.json) and its cross-check against the capture logs.

The JSON / schema tests need nothing but the repository.  The log cross-checks need ./scratch/agxcap-m5-2026-11-21/scenes3
and skip cleanly when it is absent; the "MSL text equals the .h" test needs the gpu-cap3 worktree and skips without it.
"""
import glob
import json
import os
import re
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
AGX = os.path.dirname(HERE)
import scenedesc  # noqa: E402
import mkscenes  # noqa: E402

SCENES_DIR = os.path.join(AGX, "scenes")
LOGS = "./scratch/agxcap-m5-2026-11-21/scenes3"
CAP3_SRC = "<repo>"
needs_logs = pytest.mark.skipif(not os.path.isdir(LOGS), reason="./scratch/src capture corpus 3 absent")
needs_src = pytest.mark.skipif(not os.path.isdir(os.path.join(CAP3_SRC, "tools", "agxcap")), reason="gpu-cap3 worktree absent")

NO_RENDER = {"r_dep_d24s8", "r_rt"}
STORAGE = {"shared": 0, "private": 2}
USAGE = {"shader_read": 1, "shader_write": 2, "render_target": 4}
LOAD_N = {"dontcare": 0, "load": 1, "clear": 2}
STORE_N = {"dontcare": 0, "store": 1, "resolve": 2, "store_and_resolve": 3}

SCENE_FILES = sorted(glob.glob(os.path.join(SCENES_DIR, "*.json")))
NAMES = [os.path.basename(p)[:-5] for p in SCENE_FILES]


def scene(name):
    return scenedesc.load(os.path.join(SCENES_DIR, name + ".json"))


def raw(name):
    with open(os.path.join(SCENES_DIR, name + ".json")) as f:
        return json.load(f)


# ------------------------------------------------------------------------------------------------ schema / dataclasses
def test_schema_file_is_generated_from_dataclasses():
    with open(scenedesc.SCHEMA_PATH) as f:
        on_disk = json.load(f)
    assert on_disk == scenedesc.generate_schema()
    assert on_disk["$schema"].endswith("2020-12/schema")


def test_validator_rejects_bad_data():
    d = raw("r2_t0")
    assert scenedesc.validate(d) == []
    bad = json.loads(json.dumps(d))
    del bad["targets"]
    assert any("targets" in e for e in scenedesc.validate(bad))
    bad = json.loads(json.dumps(d))
    bad["targets"]["color"][0]["load"] = "wipe"
    assert any("enum" in e for e in scenedesc.validate(bad))
    bad = json.loads(json.dumps(d))
    bad["draws"][0]["surprise"] = 1
    assert any("unexpected key" in e for e in scenedesc.validate(bad))
    bad = json.loads(json.dumps(d))
    bad["targets"]["color"][0]["format"] = "rgb565"
    assert scenedesc.validate(bad)
    bad = json.loads(json.dumps(d))
    bad["draws"][0]["vertex_count"] = "3"
    assert scenedesc.validate(bad)
    with pytest.raises(scenedesc.ValidationError):
        scenedesc.from_dict(bad)


def test_segment_needs_exactly_one_key():
    d = raw("r_tri")
    seg = d["resources"]["buffers"][0]["contents"][0]
    seg2 = dict(seg, zero=4)
    d["resources"]["buffers"][0]["contents"][0] = seg2
    assert scenedesc.validate(d)


def test_there_is_one_json_per_scene_without_extras():
    assert len(NAMES) == 271
    assert set(NAMES) == set(mkscenes.all_scenes())
    assert not (set(NAMES) & NO_RENDER)


def test_generated_files_are_up_to_date():
    res = mkscenes.render_all()
    assert set(res) == set(NAMES)
    for n, text in res.items():
        with open(os.path.join(SCENES_DIR, n + ".json")) as f:
            assert f.read() == text, n + ".json differs from what mkscenes.py generates"


@pytest.mark.parametrize("name", NAMES)
def test_json_validates_and_roundtrips(name):
    path = os.path.join(SCENES_DIR, name + ".json")
    d = scenedesc.load(path)
    assert d.name == name
    # dataclass -> dict -> text is the file again
    assert scenedesc.dumps(scenedesc.to_dict(d)) == open(path).read()


@pytest.mark.parametrize("name", NAMES)
def test_internal_consistency(name):
    d = raw(name)
    names = lambda lst: {x["name"] for x in lst}  # noqa: E731
    bufs, texs, smps = names(d["resources"]["buffers"]), names(d["resources"]["textures"]), names(d["resources"]["samplers"])
    accel = names(d["resources"]["acceleration_structures"])
    pipes = names(d["pipelines"])
    for b in d["resources"]["buffers"]:
        assert sum(len(scenedesc.segment_bytes(s)) for s in b["contents"]) == b["size"], b["name"]
    for p in d["pipelines"]:
        for fn in (p["vs"], p["fs"]):
            assert fn is None or fn in d["shaders"], fn
        if p["kind"] == "mesh":
            assert p["mesh"]["mesh_function"] in d["shaders"]
            assert p["mesh"]["object_function"] in d["shaders"] or p["mesh"]["object_function"] is None
        if p["kind"] == "tile":
            assert p["tile_function"] in d["shaders"]
    for dr in d["draws"]:
        assert dr["pipeline"] in pipes and dr["raster"] in d["raster_states"] and dr["depth_stencil"] in d["depth_stencil_states"]
        if dr["index"]:
            assert dr["index"]["buffer"] in bufs
        if dr["indirect"]:
            assert dr["indirect"]["buffer"] in bufs
        if dr.get("patches"):
            assert dr["patches"]["tess_factor_buffer"] in bufs
        for b in dr["bindings"]:
            if b.get("unknown"):
                assert b["resource"] is None and b.get("note")
                continue
            pool = {"buffer": bufs, "texture": texs, "sampler": smps, "acceleration_structure": accel}.get(b["kind"])
            if b["kind"] == "bytes":
                assert b["data"] is not None
            else:
                assert b["resource"] in pool, (b, pool)
        if dr["kind"] == "draw":
            assert dr["primitive"] in scenedesc.PRIMITIVES
    vis = d["targets"]["visibility_buffer"]
    if vis:
        assert vis["name"] in bufs
    # every colour attachment has a texture; ms attachments resolve or are Store only
    for c in d["targets"]["color"]:
        assert c["texture"]["samples"] == c["samples"]
        if c["samples"] > 1:
            assert c["texture"]["type"] == "2d_multisample"
            assert (c["resolve"] is not None) == (c["store"] in ("resolve", "store_and_resolve"))
    # every draw state is explicit: viewport list and blend constant are always present
    for rs in d["raster_states"].values():
        assert rs["viewports"] and all(v["w"] > 0 and v["h"] > 0 for v in rs["viewports"])
    for dr in d["draws"]:
        assert len(dr["blend_constant"]) == 4


@needs_src
def test_embedded_msl_and_table_lines_match_the_sources():
    assert mkscenes.verify_source(CAP3_SRC) == []


def test_why_text_present_for_round2_and_3():
    for n in NAMES:
        if n.startswith("r2_") or n.startswith("r3_"):
            assert raw(n)["provenance"]["why"], n
        else:
            assert raw(n)["provenance"]["why"] is None


# ------------------------------------------------------------------------------------------------ spot checks
def one(name):
    return scene(name)


def test_r2_t0():
    d = one("r2_t0")
    c = d.targets.color[0]
    assert (c.width, c.height, c.format, c.samples, c.load, c.store) == (64, 64, "rgba8_unorm", 1, "clear", "store")
    assert d.targets.depth is None and d.targets.stencil is None
    assert len(d.draws) == 1 and d.draws[0].vertex_count == 3 and d.draws[0].first_vertex == 0 and d.draws[0].primitive == "triangles"
    p = d.pipelines[0]
    assert (p.vs, p.fs, p.vertex_layout) == ("vs_min", "fs_min", None)
    assert "fs_min" in d.shaders and "vs_min" in d.shaders["vs_min"].source
    assert c.clear == pytest.approx([0x11 / 255, 0x22 / 255, 0x33 / 255, 0x44 / 255])
    assert d.provenance.source_line == 135


def test_r2_t_2draw():
    d = one("r2_t_2draw")
    assert [(x.first_vertex, x.vertex_count) for x in d.draws] == [(0, 3), (3, 3)]
    assert len(d.pipelines) == 1


def test_r2_t_vp_and_scissor():
    vp = one("r2_t_vp").raster_states["rs0"]
    assert [(v.x, v.y, v.w, v.h, v.znear, v.zfar) for v in vp.viewports] == [(8, 8, 48, 40, 0, 1)]
    assert vp.scissors is None
    sc = one("r2_t_scissor").raster_states["rs0"]
    assert [(r.x, r.y, r.w, r.h) for r in sc.scissors] == [(16, 16, 32, 32)]
    assert (sc.viewports[0].w, sc.viewports[0].h) == (64, 64)
    both = one("r2_t_vp_scissor").raster_states["rs0"]
    assert both.scissors and both.viewports[0].x == 8
    s256 = one("r2_t_scis32")
    assert (s256.targets.width, s256.targets.height) == (256, 256)
    assert [(r.w, r.h) for r in s256.raster_states["rs0"].scissors] == [(32, 32)]


def test_r2_cull_variants():
    r = one("r2_t_cull_back_ccwfront").raster_states["rs0"]
    assert (r.cull, r.front_face) == ("back", "ccw")
    r = one("r2_t_cull_back_cwfront").raster_states["rs0"]
    assert (r.cull, r.front_face) == ("back", "cw")
    r = one("r2_t_cull_front_ccwfront").raster_states["rs0"]
    assert (r.cull, r.front_face) == ("front", "ccw")
    r = one("r2_t_cull_front_cwfront").raster_states["rs0"]
    assert (r.cull, r.front_face) == ("front", "cw")
    r = one("r2_t_cull_none_ccw").raster_states["rs0"]
    assert (r.cull, r.front_face) == ("none", "ccw")


def test_r_inst_and_indices():
    d = one("r_inst")
    assert len(d.draws) == 1 and d.draws[0].instance_count == 3 and d.draws[0].vertex_count == 3
    assert d.pipelines[0].vs == "vs_inst"
    for n, t in (("r_idx16", "u16"), ("r_idx32", "u32")):
        d = one(n)
        x = d.draws[0]
        assert x.kind == "draw_indexed" and x.index.type == t and x.index.count == 6 and x.index.offset == 0
        buf = [b for b in raw(n)["resources"]["buffers"] if b["name"] == "index"][0]
        assert scenedesc.buffer_bytes(buf) == (b"\0\0\1\0\2\0\0\0\2\0\3\0" if t == "u16" else
                                               b"".join(i.to_bytes(4, "little") for i in (0, 1, 2, 0, 2, 3)))
    d = one("r_indirect_idx")
    assert d.draws[0].indirect.arguments["index_count"] == 6 and d.draws[0].indirect.arguments["instance_count"] == 3


def test_r_ms4_and_mrt4():
    d = one("r_ms4")
    c = d.targets.color[0]
    assert c.samples == 4 and c.store == "resolve" and c.load == "clear"
    assert c.texture.name == "msaa0" and c.texture.samples == 4 and c.texture.storage == "private"
    assert c.resolve.name == "color0" and c.resolve.samples == 1
    assert d.pipelines[0].sample_count == 4
    d = one("r_mrt4")
    assert len(d.targets.color) == 4 and [c.index for c in d.targets.color] == [0, 1, 2, 3]
    assert len(d.pipelines[0].color_attachments) == 4 and d.pipelines[0].fs == "fs_mrt"
    assert all(c.format == "rgba8_unorm" for c in d.targets.color)
    assert one("r_mrt4_f16").targets.color[3].format == "rgba16_float"


def test_r_dep_d32():
    d = one("r_dep_d32")
    assert d.targets.depth.format == "depth32_float" and d.targets.depth.load == "clear" and d.targets.depth.store == "store"
    assert d.targets.depth.clear == 1.0 and d.targets.stencil is None
    assert len(d.draws) == 2 and [x.first_vertex for x in d.draws] == [0, 3] and all(x.vertex_count == 3 for x in d.draws)
    s0 = d.depth_stencil_states["ds0"]
    assert (s0.depth_compare, s0.depth_write) == ("less", True)
    assert d.draws[0].depth_stencil == "ds0" and d.draws[1].depth_stencil == "ds1"
    assert d.pipelines[0].depth_format == "depth32_float" and d.pipelines[0].stencil_format is None
    assert one("r_depth_greater").targets.depth.clear == 0.0
    s = one("r_depth_nowrite").depth_stencil_states["ds0"]
    assert (s.depth_compare, s.depth_write) == ("less", False)


def test_r_st_repl_ne():
    d = one("r_st_repl_ne")
    assert d.targets.depth.format == "depth32_float_stencil8" and d.targets.stencil.format == "depth32_float_stencil8"
    assert (d.targets.stencil.load, d.targets.stencil.store, d.targets.stencil.clear) == ("clear", "dontcare", 0)
    f0, f1 = d.depth_stencil_states["ds0"].front_stencil, d.depth_stencil_states["ds1"].front_stencil
    assert (f0.compare, f0.pass_op, f0.fail_op, f0.depth_fail_op, f0.read_mask, f0.write_mask) == ("always", "replace", "keep", "keep", 0xFF, 0xFF)
    assert (f1.compare, f1.pass_op) == ("not_equal", "keep")
    assert d.depth_stencil_states["ds0"].back_stencil == f0
    assert [x.stencil_ref for x in d.draws] == [5, 5]
    assert d.depth_stencil_states["ds0"].depth_compare == "always" and not d.depth_stencil_states["ds0"].depth_write
    t = one("r_st_twosided")
    assert t.depth_stencil_states["ds0"].front_stencil.pass_op == "increment_wrap"
    assert t.depth_stencil_states["ds0"].back_stencil.pass_op == "decrement_wrap"
    assert [x.stencil_ref for x in t.draws] == [0, 1]


def test_r_bl_alpha_and_friends():
    b = one("r_bl_alpha").pipelines[0].color_attachments[0]
    assert b.blend.enabled and (b.blend.rgb_op, b.blend.alpha_op) == ("add", "add")
    assert (b.blend.src_rgb, b.blend.dst_rgb, b.blend.src_alpha, b.blend.dst_alpha) == ("src_alpha", "one_minus_src_alpha", "one", "zero")
    d = one("r_bl_alpha")
    assert d.targets.color[0].clear == [0.2, 0.4, 0.6, 0.8]
    bl = [x for x in raw("r_bl_alpha")["resources"]["buffers"] if x["name"] == "vertex"][0]
    assert len(scenedesc.buffer_bytes(bl)) == 144
    assert one("r_bl_off").pipelines[0].color_attachments[0].blend.enabled is False
    c = one("r_bl_const")
    assert c.draws[0].blend_constant == [0.75, 0.5, 0.25, 1.0]
    assert c.pipelines[0].color_attachments[0].blend.src_rgb == "blend_color"
    assert one("r_bl_dual").pipelines[0].color_attachments[0].blend.src_rgb == "src1_color"
    assert one("r_bl_mask").pipelines[0].color_attachments[0].write_mask == "ra"
    assert one("r_bl_revsub").pipelines[0].color_attachments[0].blend.rgb_op == "reverse_subtract"
    assert one("r2_t_wmask0").pipelines[0].color_attachments[0].write_mask == ""


def test_blend_enabled_exactly_for_the_blend_presets():
    for n in NAMES:
        d = raw(n)
        for p in d["pipelines"]:
            for c in p["color_attachments"]:
                if c["blend"] is not None:
                    want = d["provenance"]["table_row"].get("blend", 0) not in (0, 10) and c["index"] == 0
                    assert c["blend"]["enabled"] is want, n


def test_r_tex_linear():
    d = one("r_tex_linear")
    s = d.resources.samplers[0]
    assert (s.min_filter, s.mag_filter, s.mip_filter, s.address_s, s.max_anisotropy) == ("linear", "linear", "none", "clamp_to_edge", 1)
    t = d.resources.textures[0]
    assert (t.type, t.format, t.width, t.height, t.mip_levels) == ("2d", "rgba8_unorm", 16, 16, 5)
    kinds = {(b.stage, b.kind, b.slot, b.resource) for b in d.draws[0].bindings}
    assert ("fragment", "texture", 0, "source") in kinds and ("fragment", "sampler", 0, "sampler0") in kinds and ("vertex", "buffer", 0, "vertex") in kinds
    assert one("r_tex_nearest").resources.samplers[0].min_filter == "nearest"
    a = one("r_tex_aniso").resources.samplers[0]
    assert a.max_anisotropy == 16 and a.mip_filter == "linear"
    assert one("r_tex_border").resources.samplers[0].border_color == "opaque_white"
    assert one("r_tex_mirror").resources.samplers[0].address_t == "mirror_repeat"
    assert one("r_tex_3d").resources.textures[0].depth == 8
    assert one("r_tex_cube").resources.textures[0].type == "cube"


def test_r_depth_bias():
    d = one("r_depth_bias")
    assert d.raster_states["rs0"].depth_bias is None
    b = d.raster_states["rs1"].depth_bias
    assert (b.constant, b.slope, b.clamp) == (-1000000.0, 0.0, 0.0)
    assert [x.raster for x in d.draws] == ["rs0", "rs1"]
    s0, s1 = d.depth_stencil_states["ds0"], d.depth_stencil_states["ds1"]
    assert (s0.depth_compare, s0.depth_write, s1.depth_compare, s1.depth_write) == ("always", True, "less", False)
    t = one("r2_t_bias_slope_clamp").raster_states["rs0"].depth_bias
    assert (t.constant, t.slope) == (0.0, 100.0) and t.clamp == pytest.approx(0.01, rel=1e-6)


def test_other_state_spot_checks():
    v = one("r_viewport").raster_states["rs0"].viewports[0]
    assert (v.x, v.y, v.w, v.h, v.znear, v.zfar) == (8, 8, 48, 40, 0.25, 0.75)
    r = one("r_cull").raster_states["rs0"]
    assert (r.cull, r.front_face) == ("back", "ccw")
    assert one("r_wire").raster_states["rs0"].fill == "lines"
    assert one("r3_depthclamp").raster_states["rs0"].depth_clip == "clamp"
    assert one("r3_depthclip").raster_states["rs0"].depth_clip == "clip"
    d = one("r3_scis_array")
    assert len(d.raster_states["rs0"].viewports) == 2 and len(d.raster_states["rs0"].scissors) == 2
    assert d.draws[0].instance_count == 2 and d.pipelines[0].input_primitive_topology == "triangle"
    p = one("r_points")
    assert p.pipelines[0].input_primitive_topology == "point" and p.draws[0].primitive == "points"
    assert one("r_tstrip").draws[0].vertex_count == 5 and one("r_tstrip").draws[0].primitive == "triangle_strip"
    o = one("r_occl")
    assert [x.visibility.offset for x in o.draws] == [0, 8] and o.targets.visibility_buffer.size == 64
    assert one("r3_occl_bool").draws[0].visibility.mode == "boolean"
    t = one("r_tiler_big")
    assert (t.targets.width, t.targets.height) == (2048, 2048) and [x.vertex_count for x in t.draws] == [900000, 900000]
    g = one("r2_geo8_4m")
    assert [x.vertex_count for x in g.draws] == [3000000] * 4 and [x.first_vertex for x in g.draws] == [0, 3000000, 6000000, 9000000]
    dp = one("r2_t_depthonly")
    assert dp.targets.color == [] and dp.pipelines[0].fs is None and dp.pipelines[0].color_attachments == []


def test_kinds_of_draw():
    t = one("r_tess")
    assert t.draws[0].kind == "draw_patches" and t.draws[0].patches.control_points == 3 and t.pipelines[0].tessellation.partition == "pow2"
    assert one("r_tess_wire").raster_states["rs0"].fill == "lines"
    q = one("r3_tess_quad")
    assert q.pipelines[0].tessellation.patch_type == "quad" and q.draws[0].patches.control_points == 4
    assert one("r3_tess_frac_odd").pipelines[0].tessellation.partition == "fractional_odd"
    g = one("r3_tess_gpu_factors")
    assert g.setup and g.setup[0].kind == "compute_pass"
    m = one("r_mesh")
    assert m.draws[0].kind == "draw_mesh" and m.pipelines[0].kind == "mesh" and m.draws[0].mesh_draw.threads_per_mesh_threadgroup == [32, 1, 1]
    o = one("r3_mesh_object")
    assert o.pipelines[0].mesh.object_function == "os_main" and "os_main" in o.shaders
    tf = one("r2_tile_fn")
    assert [x.kind for x in tf.draws] == ["draw", "dispatch_tile"] and tf.pipelines[1].kind == "tile"
    la = one("r2_f_layered")
    assert la.targets.layers == 4 and la.draws[0].instance_count == 4 and la.targets.color[0].texture.type == "2d_array"
    rf = one("r3_rt_frag")
    assert (rf.targets.width, rf.targets.height) == (8, 8) and rf.draws[0].bindings[0].kind == "acceleration_structure"


def test_r3_vertex_fetch_scenes():
    v = one("r3_vattr16")
    assert len(v.pipelines[0].vertex_layout.attributes) == 16
    assert [(l.stride, l.step_function, l.step_rate) for l in v.pipelines[0].vertex_layout.layouts] == [(92, "per_vertex", 1), (8, "per_instance", 2)]
    vb = [b for b in raw("r3_vattr16")["resources"]["buffers"] if b["name"] == "vertex"][0]
    assert vb["size"] == 276 and len(scenedesc.buffer_bytes(vb)) == 276
    m = one("r3_vbuf_multi")
    assert [(l.buffer, l.stride) for l in m.pipelines[0].vertex_layout.layouts] == [(0, 16), (1, 32), (2, 12)]
    offs = [(b.slot, b.offset) for b in m.draws[0].bindings]
    assert offs == [(0, 32), (1, 64), (2, 24)]
    assert m.draws[0].bindings[1].unknown and m.draws[0].bindings[1].resource is None
    assert one("r3_basevertex").draws[0].base_vertex == 3
    b = one("r3_baseinst").draws[0]
    assert (b.instance_count, b.base_instance) == (2, 2)
    rs = one("r3_restart16").draws[0]
    assert rs.primitive == "triangle_strip" and rs.index.count == 9 and rs.index.primitive_restart
    ib = [x for x in raw("r3_restart32")["resources"]["buffers"] if x["name"] == "index"][0]
    assert scenedesc.buffer_bytes(ib)[16:20] == b"\xff\xff\xff\xff"


def test_r3_target_scenes():
    d = one("r3_rt_mip1")
    c = d.targets.color[0]
    assert (c.level, c.width, c.height, c.texture.mip_levels) == (1, 32, 32, 4) and len(d.setup) == 4
    d = one("r3_rt_slice1")
    assert d.targets.color[0].slice == 1 and d.targets.color[0].texture.array_length == 4 and len(d.setup) == 4
    d = one("r3_rt_cube3")
    assert d.targets.color[0].slice == 3 and d.targets.color[0].texture.type == "cube" and len(d.setup) == 6
    d = one("r3_rt_3d2")
    assert d.targets.color[0].depth_plane == 2 and d.targets.color[0].texture.depth == 4
    d = one("r3_ms4_store")
    assert d.targets.color[0].store == "store" and d.targets.color[0].resolve is None
    d = one("r3_ms4_resolve")
    assert d.targets.color[0].store == "resolve" and d.targets.color[0].resolve is not None
    d = one("r3_ms4_depth")
    assert d.targets.depth.samples == 4 and d.targets.depth.store == "store" and d.targets.color[0].store == "store_and_resolve"
    assert one("r3_fbc_off").targets.color[0].texture.allow_gpu_optimized_contents is False
    assert one("r3_fbc_lossy").targets.color[0].texture.compression == "lossy"
    assert one("r3_fbc_lossy").targets.color[0].texture.storage == "private"
    assert one("r3_a2c").pipelines[0].alpha_to_coverage and not one("r3_a2c_off").pipelines[0].alpha_to_coverage
    s8 = one("r3_s8_only")
    assert s8.targets.depth is None and s8.targets.stencil.format == "stencil8" and s8.targets.color == []
    d = one("r3_tex_astc_8x8")
    assert d.resources.textures[0].format == "astc_8x8_ldr" and d.resources.textures[0].width == 32


def test_prefill_scenes():
    d = one("r2_clr_L_S")
    assert d.targets.color[0].load == "load" and d.targets.color[0].initial.kind == "prefill_pass"
    assert d.targets.color[0].initial.value == pytest.approx([0.9, 0.1, 0.3, 0.7])
    assert d.setup[0].kind == "prefill_pass" and d.draws == [] and d.pipelines == []
    d = one("r2_clrds_CL")
    assert (d.targets.depth.load, d.targets.stencil.load) == ("clear", "load")
    assert d.targets.stencil.initial.value == [0x33] and d.targets.depth.initial.value == [0.25]
    assert one("r2_t0").setup == []
    m = one("r2_clrsz_ms4_1920x1080")
    assert m.setup == [] and m.targets.color[0].store == "resolve" and (m.targets.width, m.targets.height) == (1920, 1080)


# ------------------------------------------------------------------------------------------------ cross-checks against the capture logs
def parse_log(name):
    path = os.path.join(LOGS, name, "scene.txt")
    out = {"textures": {}, "buffers": {}, "scene": None, "why": None, "gate": None, "prefill": False, "rt": []}
    with open(path) as f:
        for line in f:
            line = line.rstrip("\n")
            m = re.match(r"TEXTURE (\S+) (\d+)x(\d+) fmt=(\d+) samples=(\d+) storage=(\d+) usage=0x([0-9a-f]+)", line)
            if m:
                out["textures"][m.group(1)] = dict(w=int(m.group(2)), h=int(m.group(3)), fmt=int(m.group(4)), ns=int(m.group(5)),
                                                   storage=int(m.group(6)), usage=int(m.group(7), 16))
            m = re.match(r"BUFFER (\S+) gpu=\S+ cpu=\S+ length=(\d+)", line)
            if m:
                out["buffers"][m.group(1)] = int(m.group(2))
            if line.startswith("SCENE "):
                out["scene"] = line
            if line.startswith("WHY "):
                out["why"] = line[4:]
            if line.startswith("GATE "):
                out["gate"] = line[5:]
            if line.startswith("PREFILL"):
                out["prefill"] = True
            m = re.match(r"RT (\S+) (\d+)x(\d+) bytesPerPixel=(\d+)", line)
            if m:
                out["rt"].append((m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4))))
    return out


def kv(line):
    return {k: v for k, v in re.findall(r"(\w+)=(\S+)", line)}


def usage_bits(lst):
    b = 0
    for u in lst:
        b |= USAGE[u]
    return b


def expected_log_dirs():
    res = []
    for d in sorted(os.listdir(LOGS)):
        if not re.match(r"r\d?_", d):
            continue
        p = os.path.join(LOGS, d, "scene.txt")
        if os.path.exists(p) and re.search(r"^TEXTURE (color0|depth) ", open(p).read(), re.M):
            res.append(d)
    return res


@needs_logs
def test_json_set_equals_the_loadable_scenes_of_the_corpus():
    assert sorted(NAMES) == expected_log_dirs()
    # the two render-named directories without a render pass are exactly the ones we skip
    all_r = [d for d in os.listdir(LOGS) if re.match(r"r\d?_", d)]
    assert sorted(set(all_r) - set(NAMES)) == sorted(NO_RENDER)


@needs_logs
@pytest.mark.parametrize("name", NAMES)
def test_against_log(name):
    d = raw(name)
    log = parse_log(name)
    tg = d["targets"]
    pv = d["provenance"]
    tr = pv["table_row"]
    # ---- textures: names, formats, sizes, samples, storage, usage
    mine = {}
    for i, c in enumerate(tg["color"]):
        for t in (c["texture"], c["resolve"]):
            if t:
                mine[t["name"]] = t
    if tg["depth"]:
        mine["depth"] = tg["depth"]["texture"]
    elif tg["stencil"]:
        mine["depth"] = tg["stencil"]["texture"]
    for t in d["resources"]["textures"]:
        mine[t["name"]] = t
    for c in tg["color"]:
        if c.get("spare_resolve"):
            mine[c["spare_resolve"]["name"]] = c["spare_resolve"]
    missing = set(log["textures"]) - set(mine)
    assert missing == set(), "log textures not described: %s" % missing
    assert set(mine) <= set(log["textures"]), "described textures not in the log: %s" % (set(mine) - set(log["textures"]))
    for n, t in mine.items():
        if n not in log["textures"]:
            continue
        L = log["textures"][n]
        assert scenedesc.FORMATS[t["format"]] == L["fmt"], (n, t["format"], L)
        assert (t["width"], t["height"]) == (L["w"], L["h"]), n
        assert t.get("samples", 1) == L["ns"]
        assert STORAGE[t["storage"]] == L["storage"], n
        assert usage_bits(t["usage"]) == L["usage"], (n, t["usage"], L)
    if name == "r3_ms4_store":
        assert log["textures"]["color0"]["ns"] == 1
    # ---- colour attachment count (color0..colorN textures)
    ncol = len([n for n in log["textures"] if re.match(r"color\d", n)])
    assert ncol == (len(tg["color"]) if name != "r3_ms4_store" else 1) or name == "r3_ms4_store"
    # ---- sample count: msaa0 samples == attachment samples
    for c in tg["color"]:
        if c["samples"] > 1:
            assert log["textures"]["msaa%d" % c["index"]]["ns"] == c["samples"]
    # ---- the SCENE line
    sc = log["scene"]
    assert sc is not None
    k = kv(sc)
    if name in ("r_tess", "r_tess_wire", "r_mesh") or sc.split()[2] in ("tessellation", "object", "fragment-shader") or "tessellation" in sc:
        pass
    elif pv["run_function"] == "run_render":
        assert "%dx%d" % (tr["log_w"], tr["log_h"]) in sc
        assert int(k["fmt"]) == tr["fmt"] and int(k["samples"]) == tr["samples"] and int(k["targets"]) == tr["ncolor"]
        assert (int(k["geom"]), int(k["blend"]), int(k["ds"])) == (tr["geom"], tr["blend"], tr["ds"])
        assert int(k["fmt"]) == scenedesc.FORMATS[tg["color"][0]["format"]]
        assert len(tg["color"]) == tr["ncolor"]
        assert (tg["width"], tg["height"]) == (tr["log_w"], tr["log_h"])
    elif pv["run_function"] == "run_render2":
        assert "%dx%d" % (tr["w"], tr["h"]) in sc
        assert (int(k["prog"]), int(k["fmt"]), int(k["depthfmt"]), int(k["samples"])) == (tr["prog"], tr["fmt"], tr["dfmt"], tr["ns"])
        lc, ld = k["load"].split("/")
        sc_, sd = k["store"].split("/")
        assert (int(lc), int(ld), int(sc_), int(sd)) == (tr["cload"], tr["dload"], tr["cstore"], tr["dstore"])
        assert int(k["fmt"]) == (scenedesc.FORMATS[tg["color"][0]["format"]] if tg["color"] else 0)
        dep = tg["depth"] or tg["stencil"]
        assert int(k["depthfmt"]) == (scenedesc.FORMATS[dep["format"]] if dep else 0)
        # the actions of the described pass equal the logged ones wherever the program really applied them
        if tg["color"] and tr["ns"] == 1:
            assert (LOAD_N[tg["color"][0]["load"]], STORE_N[tg["color"][0]["store"]]) == (int(lc), int(sc_))
        if tg["depth"]:
            assert (LOAD_N[tg["depth"]["load"]], STORE_N[tg["depth"]["store"]]) == (int(ld), int(sd))
        if tg["stencil"]:
            assert (LOAD_N[tg["stencil"]["load"]], STORE_N[tg["stencil"]["store"]]) == (tr["sload"], tr["sstore"])
        if tg["color"] and tr["ns"] > 1:
            # logged load/store show the struct defaults, the real pass is Clear + MultisampleResolve
            assert (tg["color"][0]["load"], tg["color"][0]["store"]) == ("clear", "resolve")
    elif pv["run_function"] in ("run_r3_geom",):
        assert "%dx%d" % (tr["w"], tr["h"]) in sc
        assert (int(k["fmt"]), int(k["depthfmt"]), int(k["samples"])) == (tr["fmt"], tr["dfmt"], tr["ns"])
        s3 = [int(x) for x in k["store"].split("/")]
        assert s3 == [tr["cstore"], tr["dstore"], tr["sstore"]]
        for key in ("geom", "ds", "a2c", "clamp", "occl", "ctex", "rt"):
            assert int(k[key]) == tr[key], key
        if tg["color"]:
            c = tg["color"][0]
            assert STORE_N[c["store"]] == s3[0] and c["load"] == "clear"
            assert int(k["fmt"]) == scenedesc.FORMATS[c["format"] if c["samples"] == 1 else c["texture"]["format"]]
        else:
            assert int(k["fmt"]) == 0
        if tg["depth"]:
            assert STORE_N[tg["depth"]["store"]] == s3[1] and int(k["depthfmt"]) == scenedesc.FORMATS[tg["depth"]["format"]]
        if tg["stencil"]:
            assert STORE_N[tg["stencil"]["store"]] == s3[2] and int(k["depthfmt"]) == scenedesc.FORMATS[tg["stencil"]["format"]]
        if not tg["depth"] and not tg["stencil"]:
            assert int(k["depthfmt"]) == 0
    # ---- why / gate
    if pv["why"] is not None:
        assert log["why"] == pv["why"]
    if pv["gate"] is not None:
        assert log["gate"] == pv["gate"]
    # ---- prefill passes
    has_prefill = any(s["kind"] == "prefill_pass" for s in d["setup"])
    assert has_prefill == log["prefill"], "PREFILL line in the log iff the description has a prefill pass"
    # ---- buffers: sizes of the buffers the program describes
    bufs = {b["name"]: b["size"] for b in d["resources"]["buffers"]}
    for n, ln in log["buffers"].items():
        if n in bufs:
            assert bufs[n] == ln, (n, bufs[n], ln)
        else:
            assert ln == 0 and name == "r3_vbuf_multi" and n == "col", (n, ln)
    for n in bufs:
        if n in ("visibility",) or n in log["buffers"]:
            continue
        pytest.fail("buffer %s of the description is not in the log" % n)
    # ---- rt read-back sizes (level 0 of colour 0 / depth)
    for (n, w, h, bpp) in log["rt"]:
        if n == "color0" and tg["color"] and not name.startswith("r3_rt_"):
            t = tg["color"][0]["resolve"] or tg["color"][0]["texture"]
            assert (t["width"], t["height"]) == (w, h)


def test_format_table_covers_every_format_used():
    used = set()
    for n in NAMES:
        d = raw(n)
        for c in d["targets"]["color"]:
            used.add(c["format"])
        for k in ("depth", "stencil"):
            if d["targets"][k]:
                used.add(d["targets"][k]["format"])
        for t in d["resources"]["textures"]:
            used.add(t["format"])
    assert used <= set(scenedesc.FORMATS)
    assert scenedesc.FORMATS["rgba8_unorm"] == 70 and scenedesc.FORMATS["depth32_float"] == 252
    assert len(set(scenedesc.FORMATS.values())) == len(scenedesc.FORMATS)
