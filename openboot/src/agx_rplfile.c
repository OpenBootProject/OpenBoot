/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_rplfile.h. */
#include "agx_rplfile.h"
#include "agx_render_replay.h"

/* id 1.. : the containers of the two captures (./scratch/agxcap-m5-2026-11-19/replay and -11-20/replay, scenes of gen_replay.py) */
static const char *const names[] = {"r2_clrsz_64x64", "r_clear", "r2_t0_heap", "r_tri", "r2_t0"};

unsigned agx_rplf_count(void) { return sizeof names / sizeof names[0]; }

const char *agx_rplf_name(unsigned id) { return id >= 1 && id <= agx_rplf_count() ? names[id - 1] : NULL; }

int agx_rplf_path_name(const char *n, const char *ext, char *out, size_t cap)
{
    const char *d = AGX_RPLF_DIR;
    size_t o = 0;

    if (!n || !ext || !out)
        return -1;
    for (int k = 0; k < 3; k++)
        for (const char *p = k == 0 ? d : k == 1 ? n : ext; *p; p++, o++) {
            if (o + 1 >= cap)
                return -1;
            out[o] = *p;
        }
    out[o] = 0;
    return 0;
}

int agx_rplf_path(unsigned id, const char *ext, char *out, size_t cap) { return agx_rplf_path_name(agx_rplf_name(id), ext, out, cap); }

uint32_t agx_rplf_crc32(uint32_t crc, const void *p, size_t n)
{
    const uint8_t *b = p;

    static uint32_t tab[256]; /* built on first use (the bitwise form took 8 shifts per byte: a 33 MiB target is 33 M bytes) */
    static _Bool have;

    if (!have) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;

            for (int k = 0; k < 8; k++)
                c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
            tab[i] = c;
        }
        have = 1;
    }
    crc = ~crc;
    while (n--)
        crc = tab[(crc ^ *b++) & 0xff] ^ crc >> 8;
    return ~crc;
}

int agx_rplf_parse_crc(const char *txt, size_t n, uint32_t *crc)
{
    uint32_t v = 0;

    if (!txt || n < 8)
        return -1;
    for (unsigned i = 0; i < 8; i++) {
        char c = txt[i];
        unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;

        if (d > 15)
            return -1;
        v = v << 4 | d;
    }
    *crc = v;
    return 0;
}

int agx_rplf_abi(const void *buf, size_t len, uint32_t *off, uint32_t *alen)
{
    const uint8_t *b = buf;
    uint32_t flags, o, n;

    if (buf == NULL || len < AGX_RPL_HDR || len > 0xffffffffu)
        return -1;
    flags = (uint32_t)b[0xc] | (uint32_t)b[0xd] << 8 | (uint32_t)b[0xe] << 16 | (uint32_t)b[0xf] << 24;
    if (!(flags & AGX_RPLF_FLAG_SUBMIT))
        return -1;
    o = (uint32_t)b[0x2c] | (uint32_t)b[0x2d] << 8 | (uint32_t)b[0x2e] << 16 | (uint32_t)b[0x2f] << 24;
    n = (uint32_t)b[0x30] | (uint32_t)b[0x31] << 8 | (uint32_t)b[0x32] << 16 | (uint32_t)b[0x33] << 24;
    if (o < AGX_RPL_HDR || n == 0 || n > 0x10000u || (n & 7) || (uint64_t)o + n > len)
        return -1;
    *off = o;
    *alen = n;
    return 0;
}

const char *agx_rplf_check(const void *buf, size_t len, uint32_t want_crc, uint32_t *got_crc)
{
    struct agx_rpl r;
    uint32_t c = agx_rplf_crc32(0, buf, len);

    if (got_crc)
        *got_crc = c;
    if (c != want_crc)
        return "crc";
    if (agx_rpl_open(&r, buf, len) != AGX_OK)
        return "no-magic/size/bounds";
    return NULL;
}

/* ---- triangle sets and the expected render target ---- */
/* The three triangle sets that merge pieces; every other set is one full container whose name is the scene, the user block and the expectation (openboot-windows-drivers/tools/agxtri/mkset1*.py
 * read the S1() rows). The table is a packed string, not an array of structs: 130 rows of three pointers were 5.3 KiB of data and 9.4 KiB of relocations in the EL2 image. */
static const struct agx_rplf_set sets3[] = {
    {"tri", {"tri_t0", "tri_usc", "tri_pipe"}, "tri_t0"},
    {"tri2", {"tri_2tri", "tri_usc", "tri_pipe"}, "tri_2tri"},
    {"trifs", {"tri_2pso", "tri_2pso_usc", "tri_pipe"}, "tri_2pso"},
};
#define S1(n) n "\0"
static const char sets1[] =
    /* gate 12 (openboot-windows-drivers/tools/agxtri/mkset12.py SETS, same order; ids 9..): one full container each, expectation AGXEXP02 with every target */
    S1("g12_rtri")
    S1("g12_cullb")
    S1("g12_cullf")
    S1("g12_vp")
    S1("g12_scis48")
    S1("g12_depth")
    S1("g12_depgt")
    S1("g12_depnw")
    S1("g12_vpdep")
    S1("g12_deponly")
    S1("g12_bias")
    S1("g12_d32s8")
    S1("g12_stencil")
    S1("g12_blalpha")
    S1("g12_bladd")
    S1("g12_texnear")
    S1("g12_texlin")
    S1("g12_flat")
    S1("g12_noper")
    S1("g12_ms4")
    S1("g12_mrt4")
    S1("g12_rgba16f")
    S1("g12_r32f")
    S1("g12_tri50")
    S1("g12_inst")
    S1("g12_idx16")
    S1("g12_2draw")
    S1("g12_vbo16")
    /* batch 2 (openboot-windows-drivers/tools/agxtri/mkset13.py SETS, same order; ids 37..): gates 16-20 and MSAA 2x/8x, one full container + AGXEXP02 each */
    S1("b2_bgra8")
    S1("b2_srgb8")
    S1("b2_rgb10a2")
    S1("b2_rgba16u")
    S1("b2_rgba32f")
    S1("b2_mrt4f16")
    S1("b2_rg8")
    S1("b2_r8")
    S1("b2_r16f")
    S1("b2_d16")
    S1("b2_s8")
    S1("b2_cs33")
    S1("b2_cs31")
    S1("b2_cs255")
    S1("b2_bc3")
    S1("b2_astc")
    S1("b2_bc1")
    S1("b2_points")
    S1("b2_lines")
    S1("b2_lstrip")
    S1("b2_tstrip")
    S1("b2_idx32")
    S1("b2_vbo256")
    S1("b2_indirect")
    S1("b2_tess")
    S1("b2_mesh")
    S1("b2_cullbcw")
    S1("b2_deq")
    S1("b2_dout")
    S1("b2_discard")
    S1("b2_blrevsub")
    S1("b2_bldual")
    S1("b2_blmask")
    S1("b2_stinv")
    S1("b2_stinc")
    S1("b2_st2side")
    S1("b2_wire")
    S1("b2_front")
    S1("b2_ms2")
    S1("b2_ms8")
    /* batch 3 (openboot-windows-drivers/tools/agxtri/mkset14.py, corpus 3 ./scratch/agxcap-m5-2026-11-21/scenes3, replay14/): ids 77.. */
    S1("b3_geo10k")
    S1("b3_geo100k")
    S1("b3_geo1m")
    S1("b3_r8")
    S1("b3_r16f")
    S1("b3_cs255")
    S1("b3_bc1")
    S1("b3_indirect")
    S1("b3_stinv")
    S1("b3_stinc")
    S1("b3_st2side")
    S1("b3_wire")
    S1("b3_front")
    S1("b3_clrLS")
    S1("b3_clrCD")
    S1("b3_clrsLS")
    S1("b3_clrdsLC")
    S1("b3_clrdrLS")
    S1("b3_fbfetch")
    S1("b3_smask")
    S1("b3_occl")
    S1("b3_layered")
    S1("b3_tilefn")
    S1("b3_a2c")
    S1("b3_dclamp")
    S1("b3_scisarr")
    S1("b3_occlbool")
    S1("b3_occlcnt")
    S1("b3_stincst")
    S1("b3_ms4smask")
    S1("b3_restart16")
    S1("b3_restart32")
    S1("b3_basevtx")
    S1("b3_baseinst")
    S1("b3_vattr16")
    S1("b3_vbufmulti")
    S1("b3_tessquad")
    S1("b3_fraceven")
    S1("b3_tessgpu")
    S1("b3_meshobj")
    S1("b3_rg16un")
    S1("b3_r16un")
    S1("b3_r32ui")
    S1("b3_rgba8ui")
    S1("b3_rgba32si")
    S1("b3_rg11b10f")
    S1("b3_mip1")
    S1("b3_slice1")
    S1("b3_cube3")
    S1("b3_3d2")
    S1("b3_d16own")
    S1("b3_s8own")
    S1("b3_ms4sr")
    S1("b3_ms4dep")
    S1("b3_etc2")
    S1("b3_eacrgba8")
    S1("b3_bc6h")
    S1("b3_bc7")
    S1("b3_astc8")
    S1("b3_astchdr")
    S1("b3_fbcoff")
    S1("b3_fbclossy")
    S1("gen_t0")
    S1("gen_rtri")
    S1("gen_t0_cc")
    S1("gen_t0_vp")
    S1("gen_t0_dev")
    S1("gen_rtri_dev")
    S1("gen_t0_cc2")
    S1("gen_sz_64x64")
    S1("gen_sz_128x128")
    S1("gen_sz_256x256")
    S1("gen_sz_192x192")
    S1("gen_sz_96x96")
    S1("gen_sz_160x160")
    S1("gen_sz_224x224")
    S1("gen_sz_128x64")
    S1("gen_sz_64x128")
    S1("gen_sz_256x64")
    S1("gen_sz_64x256")
    S1("gen_sz_512x64")
    S1("gen_sz_248x248")
    S1("gen_sz_255x255")
    S1("gen_sz_256x256_draw0")
    S1("gen_sz_256x256_tl64scis")
    S1("gen_sz_256x256_tl64")
    S1("gen_sz_128x128_scis48")
    S1("gen_sz_256x256_scis48")
    S1("gen_cullb")
    S1("gen_cullf")
    S1("gen_depth")
    S1("gen_c_a10_many_tris_depth")
    S1("gen_c_a01_depth_zrange_cull_scissor")
    S1("gen_c_a03_depth_ge_ne_clear0")
    S1("gen_c_a04_depth_never_lequal")
    S1("gen_c2_c07_depth_cmp3")
    S1("gen_c2_g01_depth_write_toggle")
    S1("gen_c2_c13_strip_depth")
    S1("gen_c2_g03_strip_depth_two_draws_cull")
    S1("gen_c2_g02_depth128_three_draws_vp_scissor")
    S1("gen_c2_c01_depth_blend_2draw")
    S1("gen_depnw")
    S1("gen_bias")
    S1("gen_tri50")
    S1("gen_vbo16")
    S1("gen_vbo256")
    S1("gen_cullbcw")
    S1("gen_deq")
    S1("gen_dclamp")
    S1("gen_texnear")
    S1("gen_c_b12_tex_rgba8_repeat_cull")
    S1("gen_texlin")
    S1("gen_bc3")
    S1("gen_astc")
    S1("gen_eacrgba8")
    S1("gen_bc6h")
    S1("gen_bc7")
    S1("gen_astc8")
    S1("gen_astchdr")
    S1("gen_scis48_r2")
    S1("gen_d32s8_r2")
    S1("gen_stencil_r2")
    S1("gen_st2side_r2")
    S1("gen_stincst_r2")
    S1("gen_c_a07_clear_values_cds")
    S1("gen_vpdep")
    S1("gen_blalpha")
    S1("gen_c_b01_blend_alpha_overlap")
    S1("gen_c2_g06_blend_strips_two_draws")
    S1("gen_bladd")
    S1("gen_flat")
    S1("gen_noper")
    S1("gen_idx16")
    S1("gen_bgra8")
    S1("gen_c_b08_bgra8_scissor_cull_clear")
    S1("gen_points")
    S1("gen_lines")
    S1("gen_lstrip")
    S1("gen_tstrip")
    S1("gen_c_a12_strip_cull")
    S1("gen_idx32")
    S1("gen_discard")
    S1("gen_blrevsub")
    S1("gen_bldual")
    S1("gen_blmask")
    S1("gen_front")
    S1("gen_restart16")
    S1("gen_restart32")
    S1("gen_basevtx")
    S1("gen_c_a13_idx_first_base")
    S1("gen_r32f")
    S1("gen_srgb8")
    S1("gen_c_b10_srgb_scissor_cull")
    S1("gen_rgb10a2")
    S1("gen_c_b09_rgb10a2_scissor_clear")
    S1("gen_rg8")
    S1("gen_r8")
    S1("gen_r16f")
    S1("gen_rg16un")
    S1("gen_r16un")
    S1("gen_rg11b10f")
    S1("gen_deponly")
    S1("gen_mrt4")
    S1("gen_c_b07_mrt4_scissor_vp_cull")
    S1("gen_c2_g07_mrt4_two_draws")
    S1("gen_d16")
    S1("gen_c_a08_d16_zrange_scissor")
    S1("gen_c2_g08_depth16_three_draws")
    S1("gen_s8")
    S1("gen_indirect")
    S1("gen_r32ui")
    S1("gen_rgba8ui")
    S1("gen_d16own")
    S1("gen_s8own")
    S1("gen_dout")
    S1("gen_c_b14_depthout_ge_clear0")
    S1("gen_vbufmulti")
    S1("gen_inst")
    S1("gen_c_a11_inst_scissor_viewport")
    S1("gen_baseinst")
    S1("gen_vattr16")
    S1("gen_rgba16f_r2")
    S1("gen_rgba16u_r2")
    S1("gen_rgba32f_r2")
    S1("gen_mrt4f16_r2")
    S1("gen_rgba32si_r2")
    S1("gen_layered_r2")
    S1("gen_scisarr")
    S1("gen_2draw_r2")
    S1("gen_clrLS")
    S1("gen_clrCD")
    S1("gen_clrdrLS")
    S1("gen_fbfetch")
    S1("gen_cs33")
    S1("gen_cs31")
    S1("gen_cs255_r2")
    S1("gen_fbclossy_r2")
    S1("gen_ms4_r2")
    S1("gen_ms2_r2")
    S1("gen_ms8_r2")
    S1("gen_smask_r2")
    S1("gen_a2c_r2")
    S1("gen_ms4smask_r2")
    S1("gen_ms4sr_r2")
    S1("gen_c_b04_msaa4_scissor_vp_cull")
    S1("gen_ms4dep_r2")
    S1("gen_c_b13_msaa4_depth_cull_zrange")
    S1("gen_c2_g05_ms4_depth_three_draws")
    S1("gen_vp")
    S1("gen_depgt")
    S1("gen_stinv_r2")
    S1("gen_stinc_r2")
    S1("gen_wire")
    S1("gen_c_a16_wire_scissor_cull")
    S1("gen_bc1")
    S1("gen_c_b11_tex_bc1_mirror_nearest")
    S1("gen_etc2")
    S1("gen_fbcoff_r2")
    S1("gen_c_a02_bias_swapped_draws")
    S1("gen_c_b02_blend_f16_overlap")
    S1("gen_c_b05_msaa8_overlap_clear")
    S1("gen_c_b06_msaa2_scissor_inst")
    S1("gen_c_a05_stencil_ref_masks")
    S1("gen_c_a06_s8_wrap_scissor")
    S1("gen_c_a09_depthonly_zrange_cull")
    S1("gen_c_a14_indirect_idx_first_base_inst")
    S1("gen_c_a15_odd_size_scissor")
    S1("gen_c_b03_blend_const_viewport")
    S1("gen_c2_c08_bias_equal3")
    S1("gen_c2_h05_three_launches_a_b_a_scissor_vp")
    S1("gen_c2_g10_s8_three_draws_invert_dec_replace")
    S1("gen_c2_g04_d32s8_depth_fail_stencil_chain")
    S1("gen_c2_g09_depthonly_96x80_three_draws")
    S1("gen_c2_h01_fspos_then_fs2")
    S1("gen_c2_h02_wmask_none_then_fs2")
    S1("gen_c2_h04_vs2_then_fs2_scissor32")
    S1("gen_c2_h03_fs2_then_fspos_vs2_vp_scissor")
    S1("gen_c2_h06_fspos_then_fs2_128")
    S1("gen_c2_h07_wmask_none_then_pos_192")
    S1("gen_c2_h08_fspos_then_min_two_joins")
    S1("gen_geo10k")
    S1("gen_geo100k")
    S1("gen_geo1m")
    /* ids 320..353: agxgen rows (./scratch/agxgen/all/rows-320-353.tsv; sets.patch of the generator session gives 320..332, the rb rows 333..353 come from the tsv) */
    S1("gen_sz_256x256_tl64_r2")
    S1("gen_c_a10_many_tris_depth_r2")
    S1("gen_c2_g03_strip_depth_two_draws_cull_r2")
    S1("gen_c_a07_clear_values_cds_r2")
    S1("gen_c_b04_msaa4_scissor_vp_cull_r2")
    S1("gen_c_b13_msaa4_depth_cull_zrange_r2")
    S1("gen_c_b02_blend_f16_overlap_r2")
    S1("gen_c_b05_msaa8_overlap_clear_r2")
    S1("gen_c_b06_msaa2_scissor_inst_r2")
    S1("gen_c_a05_stencil_ref_masks_r2")
    S1("gen_c_a15_odd_size_scissor_r2")
    S1("gen_c2_g09_depthonly_96x80_three_draws_r2")
    S1("gen_c_a14_indirect_idx_first_base_inst_r2")
    S1("rb_fill_4k_ov16")
    S1("rb_fill_1080p_ov16")
    S1("rb_msaa4_1080p")
    S1("rb_heavy_1080p")
    S1("rb_geo_1m_1080p")
    S1("rb_fill_1080p_ov1")
    S1("rb_fill_1080p_ov4")
    S1("rb_fill_4k_ov1")
    S1("rb_fill_4k_ov4")
    S1("rb_dpre_a_1080p")
    S1("rb_geo_1m_256")
    S1("gen_rb_fill_4k_ov16")
    S1("gen_rb_fill_1080p_ov16")
    S1("gen_rb_heavy_1080p")
    S1("gen_rb_geo_1m_1080p")
    S1("gen_rb_fill_1080p_ov1")
    S1("gen_rb_fill_1080p_ov4")
    S1("gen_rb_fill_4k_ov1")
    S1("gen_rb_fill_4k_ov4")
    S1("gen_rb_dpre_a_1080p")
    S1("gen_rb_geo_1m_256")
    /* ids 354..369: agxgen s1 batch (./scratch/agxgen/s1/sets-rows.txt), pairs control / own fragment code */
    S1("s1_t0_const_ctl")
    S1("s1_t0_const_own")
    S1("s1_r1b_const_ctl")
    S1("s1_r1b_const_own")
    S1("s1_r2_vary_ctl")
    S1("s1_r2_vary_own")
    S1("s1_r2b_scale_ctl")
    S1("s1_r2b_scale_own")
    S1("s1_r5_depth_ctl")
    S1("s1_r5_depth_own")
    S1("s1_r7_tenops_ctl")
    S1("s1_r7_tenops_own")
    S1("s1_r6a_branch_ctl")
    S1("s1_r6a_branch_own")
    S1("s1_r6b_loop_ctl")
    S1("s1_r6b_loop_own")
    /* ids 370..399: agxgen s2 batch (./scratch/agxgen/s2/sets-rows.txt), pairs control / own compiler code (fragment and vertex) */
    S1("s2_r5_mrt_ctl")
    S1("s2_r5_mrt_ctl_t1")
    S1("s2_r5_mrt_ctl_t2")
    S1("s2_r5_mrt_ctl_t3")
    S1("s2_r5_mrt_own")
    S1("s2_r5_mrt_own_t1")
    S1("s2_r5_mrt_own_t2")
    S1("s2_r5_mrt_own_t3")
    S1("s2_r3_fcmp_gt_ctl")
    S1("s2_r3_fcmp_gt_own")
    S1("s2_r3_fcmp_lt_ctl")
    S1("s2_r3_fcmp_lt_own")
    S1("s2_r3_fcmp_branch_ctl")
    S1("s2_r3_fcmp_branch_own")
    S1("s2_r1c_vswap_ctl")
    S1("s2_r1c_vswap_own")
    S1("s2_r1a_vscale_ctl")
    S1("s2_r1a_vscale_own")
    S1("s2_r2_tex_rgba8_ctl")
    S1("s2_r2_tex_rgba8_own")
    S1("s2_r2_tex_bc1_ctl")
    S1("s2_r2_tex_bc1_own")
    S1("s2_r2_tex_mix_ctl")
    S1("s2_r2_tex_mix_own")
    S1("s2_r4_discard_ctl")
    S1("s2_r4_discard_own")
    S1("s2_r6_both_ctl")
    S1("s2_r6_both_own")
    S1("s2_r1b_vmat2_ctl")
    S1("s2_r1b_vmat2_own");
#undef S1
/* The second id segment: ids AGX_RPLF_ID2 .. (ids 400..AGX_RPLF_ID2-1 are NOT sets: agx_rplf_set() returns NULL there). The big clear targets moved here from 320..322 so that
 * the generator's rows own 320..353; every id of the first segment keeps its name. Same packed-string form; a separate table so that nothing below 354 depends on it. */
#define S1(n) n "\0"
static const char sets2[] =
    /* batch 4 (openboot-windows-drivers/tools/agxtri/mkset15.py): big clear targets, AGXEXP03 expectation (chunk checksums); ids 400, 401, 402 */
    S1("b4_clr1000x600")
    S1("b4_clr1920x1080")
    S1("b4_clr3840x2160");
#undef S1
/* The third id segment: ids AGX_RPLF_ID3 .. (500..514: ub_tri0..ub_tri7, then ub_v2_0..ub_v2_3 of generator v2 = ids 508..511, then ub_v2_0_256 / ub_v2_0_1080p = ids 512 / 513: ub_v2_0 at 256x256 and 1920x1080, task agx-rtsize; ub_v2_4 = id 514: two triangles with a depth32_float target, depth LESS, task agx-depth): bridge containers (flags bit 0, the ABI blob of one submission after the segment bodies, see agx_rplf_abi), written by
 * openboot-windows-drivers/tools/agxgen/bridge_exp.py; <name>.rpl + .crc (+ .exp / .rgba / .mask for `render 17` / `render 12`) like every other set. Same packed form. */
#define S1(n) n "\0"
static const char sets_ub[] =
    S1("ub_tri0")
    S1("ub_tri1")
    S1("ub_tri2")
    S1("ub_tri3")
    S1("ub_tri4")
    S1("ub_tri5")
    S1("ub_tri6")
    S1("ub_tri7")
    S1("ub_v2_0")
    S1("ub_v2_1")
    S1("ub_v2_2")
    S1("ub_v2_3")
    S1("ub_v2_0_256")
    S1("ub_v2_0_1080p")
    S1("ub_v2_4")
    S1("ub_v2_5");
#undef S1
#define AGX_RPLF_NSET3 (sizeof sets3 / sizeof sets3[0])

static unsigned packed_count(const char *tab, size_t len)
{
    unsigned n = 0;

    for (const char *p = tab; p < tab + len - 1; p++)
        n += *p == 0;
    return n;
}

/* ids agx_rplf_count() + 1 .. agx_rplf_count() + agx_rplf_set_count() (6..399): sets3[] then sets1[]; ids from AGX_RPLF_ID2 (400..): sets2[]; ids from AGX_RPLF_ID3 (500..): sets_ub[]
 * (the bridge containers); anything else has no set */
unsigned agx_rplf_set_count(void) { return AGX_RPLF_NSET3 + packed_count(sets1, sizeof sets1); }

unsigned agx_rplf_set2_count(void) { return packed_count(sets2, sizeof sets2); }

unsigned agx_rplf_set3_count(void) { return packed_count(sets_ub, sizeof sets_ub); }

/* ids of the packed rows are served from a small ring of filled structs (a caller may hold the result while it asks for another id) */
const struct agx_rplf_set *agx_rplf_set(unsigned id)
{
    static struct agx_rplf_set ring[4];
    static unsigned next;
    unsigned b = agx_rplf_count(), idx;
    const char *p = sets1;
    struct agx_rplf_set *r;

    if (id >= AGX_RPLF_ID3) {
        if (id - AGX_RPLF_ID3 >= agx_rplf_set3_count())
            return NULL;
        idx = id - AGX_RPLF_ID3;
        p = sets_ub;
    } else if (id >= AGX_RPLF_ID2) {
        if (id - AGX_RPLF_ID2 >= agx_rplf_set2_count())
            return NULL;
        idx = id - AGX_RPLF_ID2;
        p = sets2;
    } else {
        if (id <= b || id - b > agx_rplf_set_count())
            return NULL;
        idx = id - b - 1;
        if (idx < AGX_RPLF_NSET3)
            return &sets3[idx];
        idx -= AGX_RPLF_NSET3;
    }
    for (; idx; idx--)
        while (*p++)
            ;
    r = &ring[next++ & 3];
    r->name = r->exp = r->piece[0] = p;
    r->piece[1] = r->piece[2] = NULL;
    return r;
}

int agx_rplf_exp_path(const struct agx_rplf_set *s, char *out, size_t cap)
{
    size_t o = 0;
    const char *parts[3];

    if (!s || !s->exp || !out)
        return -1;
    parts[0] = AGX_RPLF_DIR;
    parts[1] = s->exp;
    parts[2] = ".exp";
    for (unsigned i = 0; i < 3; i++)
        for (const char *p = parts[i]; *p; p++, o++) {
            if (o + 1 >= cap)
                return -1;
            out[o] = *p;
        }
    out[o] = 0;
    return 0;
}

static uint32_t ld32(const uint8_t *b, size_t o) { return b[o] | (uint32_t)b[o + 1] << 8 | (uint32_t)b[o + 2] << 16 | (uint32_t)b[o + 3] << 24; }

int agx_exp_open(struct agx_exp *e, const void *buf, size_t len)
{
    static const char magic[8] = {'A', 'G', 'X', 'E', 'X', 'P', '0', '1'};
    const uint8_t *b = buf;
    uint32_t doff;

    if (!e || !b || len < 0x40)
        return -1;
    for (unsigned i = 0; i < 8; i++)
        if (b[i] != (uint8_t)magic[i])
            return -1;
    if (ld32(b, 8) != 1 || ld32(b, 0x2c) != len)
        return -1;
    e->w = ld32(b, 0x10);
    e->h = ld32(b, 0x14);
    e->rt_len = ld32(b, 0x18);
    e->sto = ld32(b, 0x1c);
    e->tag_off = ld32(b, 0x20);
    e->tag_len = ld32(b, 0x24);
    doff = ld32(b, 0x28);
    e->ntag3 = ld32(b, 0x34);
    if (doff < 0x40 || (uint64_t)doff + e->rt_len != len || e->rt_len < 4 || (e->rt_len & 3) || (e->sto & 3) || (uint64_t)e->tag_off + e->tag_len > e->rt_len || e->sto > e->tag_off)
        return -1;
    if (agx_rplf_crc32(0, b + doff, e->rt_len) != ld32(b, 0x30))
        return -1;
    e->rt = b + doff;
    return 0;
}

void agx_exp_check(const struct agx_exp *e, const uint8_t *rt, uint32_t rt_len, uint32_t sentinel, struct agx_exp_res *r)
{
    struct agx_exp_res z = {0};
    uint32_t n = rt_len < e->rt_len ? rt_len : e->rt_len, ro = 0, rend = 0;
    _Bool open = 0;

    z.sto_words = e->sto / 4;
    z.tag_bytes = e->tag_len;
    z.tag3_exp = e->ntag3;
    z.tail_words = (e->rt_len - e->tag_off - e->tag_len) / 4;
    for (uint32_t o = 0; o + 4 <= e->rt_len; o += 4) {
        uint32_t got = o + 4 <= n ? ld32(rt, o) : 0xffffffffu, exp = ld32(e->rt, o);
        _Bool bad = got != exp;

        if (o < e->sto) {
            if (!bad)
                z.sto_eq++;
            else if (got == sentinel)
                z.sto_pre++;
            else
                z.sto_other++;
        } else if (o >= e->tag_off + e->tag_len || o < e->tag_off) {
            z.tail_bad += bad;
        }
        if (bad) {
            if (open && o - rend <= 16) {
                rend = o + 4;
            } else {
                if (open && z.nrng < AGX_EXP_RNG) {
                    z.rng[z.nrng][0] = ro;
                    z.rng[z.nrng][1] = rend - ro;
                    z.nrng++;
                } else if (open) {
                    z.nrng++;
                }
                if (!(open || z.nrng)) {
                    for (unsigned k = 0; k < 4; k++) {
                        z.first_got[k] = o + 4 * k + 4 <= n ? ld32(rt, o + 4 * k) : 0;
                        z.first_exp[k] = o + 4 * k + 4 <= e->rt_len ? ld32(e->rt, o + 4 * k) : 0;
                    }
                }
                ro = o;
                rend = o + 4;
                open = 1;
            }
        }
    }
    if (open) {
        if (z.nrng < AGX_EXP_RNG) {
            z.rng[z.nrng][0] = ro;
            z.rng[z.nrng][1] = rend - ro;
        }
        z.nrng++;
    }
    for (uint32_t i = 0; i < e->tag_len; i++) {
        uint8_t got = e->tag_off + i < n ? rt[e->tag_off + i] : 0xff, exp = e->rt[e->tag_off + i];

        z.tag3_got += got == 3;
        if (got == exp)
            z.tag_eq++;
        else if (got == 0x7f)
            z.tag_pre++;
        else
            z.tag_other++;
    }
    z.pass = rt_len >= e->rt_len && z.sto_eq == z.sto_words && z.tag_eq == z.tag_bytes && !z.tail_bad;
    *r = z;
}

/* ---- gate 12: AGXEXP02, several targets with their pre-pass runs ---- */
static uint64_t ld64(const uint8_t *b, size_t o) { return ld32(b, o) | (uint64_t)ld32(b, o + 4) << 32; }

int agx_exp2_open(struct agx_exp2 *e, const void *buf, size_t len)
{
    static const char magic[8] = {'A', 'G', 'X', 'E', 'X', 'P', '0', '2'};
    const uint8_t *b = buf;
    uint32_t n;

    if (!e || !b || len < 0x40)
        return -1;
    for (unsigned i = 0; i < 8; i++)
        if (b[i] != (uint8_t)magic[i])
            return -1;
    n = ld32(b, 0xc);
    if (ld32(b, 8) != 2 || ld32(b, 0x10) != len || n < 1 || n > AGX_EXP2_MAXT || 0x40 + 0x80ull * n > len)
        return -1;
    if (agx_rplf_crc32(0, b + 0x40, len - 0x40) != ld32(b, 0x14))
        return -1;
    e->n = n;
    e->flags = ld32(b, 0x18);
    for (unsigned i = 0; i < n; i++) {
        const uint8_t *d = b + 0x40 + 0x80 * i;
        struct agx_exp2_tgt *t = &e->t[i];
        uint32_t doff = ld32(d, 0xc);

        t->gpu = ld64(d, 0);
        t->len = ld32(d, 8);
        t->w = ld32(d, 0x10);
        t->h = ld32(d, 0x14);
        t->fmt = ld32(d, 0x18);
        t->samples = ld32(d, 0x1c);
        t->nrun = ld32(d, 0x20);
        if (t->len < 4 || (t->len & 3) || doff < 0x40 + 0x80 * n || (uint64_t)doff + t->len > len || t->nrun > AGX_EXP2_RUNS)
            return -1;
        t->pre = NULL;
        if (ld32(d, 0x24) & AGX_EXP2_F_PREIMG) {
            uint32_t poff = ld32(d, 0x68);

            if (t->nrun || poff < 0x40 + 0x80 * n || (uint64_t)poff + t->len > len)
                return -1;
            t->pre = b + poff;
        }
        for (unsigned k = 0; k < t->nrun; k++) {
            for (unsigned j = 0; j < 3; j++)
                t->run[k][j] = ld32(d, 0x28 + 12 * k + 4 * j);
            if ((t->run[k][0] & 3) || (t->run[k][1] & 3) || (uint64_t)t->run[k][0] + t->run[k][1] > t->len || t->run[k][2] > 0xff)
                return -1;
        }
        for (unsigned k = 0; k < 16; k++)
            t->name[k] = (char)d[0x58 + k];
        t->name[15] = 0;
        t->post = b + doff;
    }
    return 0;
}

static int exp2_run_of(const struct agx_exp2_tgt *t, uint32_t off)
{
    for (unsigned k = 0; k < t->nrun; k++)
        if (off >= t->run[k][0] && off - t->run[k][0] < t->run[k][1])
            return (int)k;
    return -1;
}

uint8_t agx_exp2_pre(const struct agx_exp2_tgt *t, uint32_t off)
{
    int k = exp2_run_of(t, off);

    if (t->pre)
        return off < t->len ? t->pre[off] : 0;
    return k < 0 ? 0 : (uint8_t)t->run[k][2];
}

void agx_exp2_prefill(const struct agx_exp2_tgt *t, uint8_t *dst)
{
    for (uint32_t i = 0; i < t->len; i++)
        dst[i] = t->pre ? t->pre[i] : 0;
    for (unsigned k = 0; k < t->nrun; k++)
        for (uint32_t i = 0; i < t->run[k][1]; i++)
            dst[t->run[k][0] + i] = (uint8_t)t->run[k][2];
}

/* Dead bytes of a compressed target (render-open3-report.md item 2): the layout of agx_fbc.h / openboot-windows-drivers/tools/agxcap/agxfb.py (16x16 tiles of 8 subtile records packed from the
 * tile start, record size = tag + 1 (1 B/px: tag & 0x1f, 2 B/px: tag & 0x3f), tag 0 = empty), re-done here because the verdict is built without AGX_FBC. */
static unsigned exp2_bpp(uint32_t fmt)
{
    switch (fmt) {
    case 10: case 12: case 13: case 14: /* r8 unorm / snorm / uint / sint */
        return 1;
    case 20: case 22: case 23: case 24: case 25: case 30: case 32: case 33: case 34: /* r16 *, rg8 * */
        return 2;
    case 53: case 54: case 55: case 60: case 62: case 63: case 64: case 65: case 70: case 71: case 72: case 73: case 74: case 80: case 81: case 90: case 92: case 93:
        return 4;
    case 103: case 104: case 105: case 110: case 112: case 113: case 114: case 115: /* rg32 *, rgba16 * */
        return 8;
    default:
        return 0;
    }
}
static uint32_t exp2_npot(uint32_t v)
{
    uint32_t p = 1;

    while (p < v)
        p <<= 1;
    return p;
}
static uint32_t exp2_ilv(uint32_t x, uint32_t y)
{
    uint32_t r = 0;

    for (unsigned i = 0; i < 16; i++)
        r |= ((x >> i) & 1u) << (2 * i) | ((y >> i) & 1u) << (2 * i + 1);
    return r;
}
struct exp2_lay { uint32_t bpp, tw, th, aw, data, meta, mw, mh, ntx, nty, tag_off; };
static int exp2_layout(const struct agx_exp2_tgt *t, struct exp2_lay *L)
{
    static const uint16_t tile[9][2] = {{0, 0}, {128, 128}, {128, 64}, {0, 0}, {64, 64}, {0, 0}, {0, 0}, {0, 0}, {64, 32}};
    uint32_t w = t->w, h = t->h, b = exp2_bpp(t->fmt);
    uint64_t data;

    if (!b || t->samples != 1 || w < 1 || h < 1 || w > 16384 || h > 16384)
        return -1;
    L->bpp = b;
    if (w >= tile[b][0] && h >= tile[b][1]) {
        L->tw = tile[b][0], L->th = tile[b][1], L->aw = (w + L->tw - 1) / L->tw * L->tw;
        data = (uint64_t)L->aw * ((h + L->th - 1) / L->th * L->th) * b;
    } else {
        uint32_t pw = exp2_npot(w), ph = exp2_npot(h);

        L->tw = L->th = pw < ph ? pw : ph, L->aw = pw;
        data = (uint64_t)pw * ph * b;
    }
    data = (data + 127) / 128 * 128;
    L->mw = exp2_npot(w > 16 ? w : 16) / 16, L->mh = exp2_npot(h > 16 ? h : 16) / 16;
    L->meta = (L->mw * L->mh * 8 + 127) / 128 * 128;
    L->ntx = (w + 15) / 16, L->nty = (h + 15) / 16;
    if (data + L->meta > t->len)
        return -1;
    L->data = (uint32_t)data;
    for (unsigned k = 0; k < t->nrun; k++) /* the tag plane must be one of the pre-pass runs, where the layout puts it */
        if (t->run[k][0] == L->data && t->run[k][1] >= L->meta) {
            L->tag_off = L->data;
            return 0;
        }
    return -1;
}
/* the tile of a data-plane byte offset: pixel (x, y) of its first pixel; -1 when the offset is outside the data plane */
static int exp2_xy(const struct exp2_lay *L, uint32_t off, uint32_t *px, uint32_t *py)
{
    const uint32_t b = L->bpp, gt = L->tw * L->th, q = off / b, row = q / (L->aw * L->th), rem = q % (L->aw * L->th), m = rem % gt;
    uint32_t x = (rem / gt) * L->tw, y = row * L->th;

    for (unsigned i = 0; i < 16; i++) /* deinterleave m */
        x |= ((m >> (2 * i)) & 1u) << i, y |= ((m >> (2 * i + 1)) & 1u) << i;
    if (off >= L->data)
        return -1;
    *px = x;
    *py = y;
    return 0;
}
/* the start offset and the record bytes of tile (tx, ty) from the tag plane `tags` (tag_len bytes): 0, or -1 (outside the image or the tag plane) */
static int exp2_tile_n(const uint8_t *tags, uint32_t tag_len, const struct exp2_lay *L, uint32_t tx, uint32_t ty, uint32_t *base_out, uint32_t *n_out)
{
    const uint32_t b = L->bpp;
    uint32_t base, n = 0, mn, ib = 0, mk, major, mi;

    if (tx >= L->ntx || ty >= L->nty)
        return -1;
    base = (((ty * 16) & ~(L->th - 1)) * L->aw + ((tx * 16) & ~(L->tw - 1)) * L->th + exp2_ilv((tx * 16) & (L->tw - 1), (ty * 16) & (L->th - 1))) * b;
    mn = L->mw < L->mh ? L->mw : L->mh;
    while ((1u << ib) < mn)
        ib++;
    mk = (1u << ib) - 1;
    major = L->mw > L->mh ? tx : ty;
    mi = exp2_ilv(tx & mk, ty & mk) + ((major & ~mk) << ib);
    if ((uint64_t)mi * 8 + 8 > tag_len)
        return -1;
    for (unsigned k = 0; k < 8; k++) {
        unsigned tg = tags[mi * 8 + k];

        n += tg == 0 ? 0 : b == 1 ? (tg & 0x1fu) + 1 : b == 2 ? (tg & 0x3fu) + 1 : tg + 1u;
    }
    *base_out = base;
    *n_out = n;
    return 0;
}
static int exp2_dead_tags(const uint8_t *tags, uint32_t tag_len, const struct exp2_lay *L, uint32_t off)
{
    uint32_t x, y, base, n;

    if (exp2_xy(L, off, &x, &y) != 0 || exp2_tile_n(tags, tag_len, L, x / 16, y / 16, &base, &n) != 0 || off < base)
        return -1;
    return off - base >= n;
}
static int exp2_dead_at(const struct agx_exp2_tgt *t, const struct exp2_lay *L, uint32_t off)
{
    return exp2_dead_tags(t->post + L->tag_off, t->len - L->tag_off, L, off);
}

int agx_exp2_dead(const struct agx_exp2_tgt *t, uint32_t off)
{
    struct exp2_lay L;

    if (!t || exp2_layout(t, &L) != 0)
        return -1;
    return exp2_dead_at(t, &L, off);
}

void agx_exp2_check(const struct agx_exp2_tgt *t, const uint8_t *got, uint32_t got_len, struct agx_exp2_res *r)
{
    struct exp2_lay L;
    const _Bool dead_rule = exp2_layout(t, &L) == 0;
    struct agx_exp2_res z = {0};
    uint32_t rend = 0;
    _Bool open = 0;

    for (uint32_t o = 0; o + 4 <= t->len; o += 4) {
        _Bool have = o + 4 <= got_len, bad = 0;

        if (exp2_run_of(t, o) >= 0) { /* runs are 4-aligned and 4-sized: a word is wholly inside or outside */
            for (uint32_t j = 0; j < 4; j++) {
                uint8_t g = have ? got[o + j] : 0, x = t->post[o + j];

                z.tag_bytes++;
                if (have && g == x)
                    z.tag_eq++;
                else if (have && g == agx_exp2_pre(t, o + j))
                    z.tag_pre++, bad = 1;
                else
                    z.tag_other++, bad = 1;
            }
        } else {
            uint32_t g = have ? ld32(got, o) : 0, x = ld32(t->post, o), pre = t->pre ? ld32(t->pre, o) : 0;

            z.data_words++;
            if (have && g == x)
                z.data_eq++;
            else if (have && dead_rule && exp2_dead_at(t, &L, o) == 1) /* a 4-byte word lies wholly inside one tile: records end on whole bytes, test its first byte */
                z.data_dead++;
            else if (have && g == pre)
                z.data_pre++, bad = 1;
            else
                z.data_other++, bad = 1;
        }
        if (bad) {
            if (open && o - rend <= 16) {
                rend = o + 4;
                if (z.nrng == 1)
                    z.rng0[1] = rend - z.rng0[0];
            } else {
                if (z.nrng == 0) {
                    z.rng0[0] = o;
                    z.rng0[1] = 4;
                    for (unsigned k = 0; k < 4; k++) {
                        z.first_got[k] = o + 4 * k + 4 <= got_len && o + 4 * k + 4 <= t->len ? ld32(got, o + 4 * k) : 0;
                        z.first_exp[k] = o + 4 * k + 4 <= t->len ? ld32(t->post, o + 4 * k) : 0;
                    }
                }
                z.nrng++;
                rend = o + 4;
                open = 1;
            }
        }
    }
    z.pass = got_len >= t->len && z.data_eq + z.data_dead == z.data_words && z.tag_eq == z.tag_bytes;
    *r = z;
}

/* ---- AGXEXP03: checksum expectation of a big target (agx_rplfile.h) ---- */
int agx_exp3_open(struct agx_exp2 *e, const void *buf, size_t len)
{
    static const char magic[8] = {'A', 'G', 'X', 'E', 'X', 'P', '0', '3'};
    const uint8_t *b = buf;
    uint32_t n;

    if (!e || !b || len < 0x40 || len > AGX_EXP3_MAX)
        return -1;
    for (unsigned i = 0; i < 8; i++)
        if (b[i] != (uint8_t)magic[i])
            return -1;
    n = ld32(b, 0xc);
    if (ld32(b, 8) != 3 || ld32(b, 0x10) != len || n < 1 || n > AGX_EXP2_MAXT || 0x40 + 0x80ull * n > len || ld32(b, 0x18) != 0)
        return -1;
    if (agx_rplf_crc32(0, b + 0x40, len - 0x40) != ld32(b, 0x14))
        return -1;
    e->n = n;
    e->flags = 0;
    e->crc = 1;
    for (unsigned i = 0; i < n; i++) {
        const uint8_t *d = b + 0x40 + 0x80 * i;
        struct agx_exp2_tgt *t = &e->t[i];
        const uint32_t toff = ld32(d, 0xc), coff = ld32(d, 0x70), first = 0x40 + 0x80 * n;
        struct exp2_lay L;

        t->gpu = ld64(d, 0);
        t->len = ld32(d, 8);
        t->w = ld32(d, 0x10);
        t->h = ld32(d, 0x14);
        t->fmt = ld32(d, 0x18);
        t->samples = ld32(d, 0x1c);
        t->nrun = ld32(d, 0x20);
        t->chunk_log2 = ld32(d, 0x68);
        t->nchunk = ld32(d, 0x6c);
        t->tag_len = ld32(d, 0x74);
        t->tag_pos = ld32(d, 0x78);
        t->post = NULL;
        t->pre = NULL;
        if (t->len < 4 || (t->len & 3) || t->nrun > AGX_EXP2_RUNS || ld32(d, 0x24) != 0 || t->chunk_log2 < 12 || t->chunk_log2 > 24 ||
            t->nchunk != (uint32_t)(((uint64_t)t->len + ((1ull << t->chunk_log2) - 1)) >> t->chunk_log2) || coff < first || (uint64_t)coff + 4ull * t->nchunk > len)
            return -1;
        t->crc = b + coff;
        for (unsigned k = 0; k < t->nrun; k++) {
            for (unsigned j = 0; j < 3; j++)
                t->run[k][j] = ld32(d, 0x28 + 12 * k + 4 * j);
            if ((t->run[k][0] & 3) || (t->run[k][1] & 3) || (uint64_t)t->run[k][0] + t->run[k][1] > t->len || t->run[k][2] > 0xff)
                return -1;
        }
        for (unsigned k = 0; k < 16; k++)
            t->name[k] = (char)d[0x58 + k];
        t->name[15] = 0;
        t->tags = NULL;
        if (t->tag_len) { /* the carried plane must be the one the layout puts after the data plane */
            if (exp2_layout(t, &L) != 0 || L.tag_off != t->tag_pos || t->tag_len != L.meta || toff < first || (uint64_t)toff + t->tag_len > len)
                return -1;
            t->tags = b + toff;
        } else if (toff != 0 || t->tag_pos != 0)
            return -1;
    }
    return 0;
}

/* dead-word map of the data plane: the live bytes of the tile region (256 * bpp bytes) that starts at region offset rs: R when the region is no tile of the image */
static uint32_t exp3_live(const struct agx_exp2_tgt *t, const struct exp2_lay *L, uint32_t rs)
{
    const uint32_t R = 256u * L->bpp;
    uint32_t x, y, base, n;

    if (exp2_xy(L, rs, &x, &y) != 0 || exp2_tile_n(t->tags, t->tag_len, L, x / 16, y / 16, &base, &n) != 0 || base != rs)
        return R;
    n = (n + 3) & ~3u;
    return n < R ? n : R;
}

uint32_t agx_exp3_crc(const struct agx_exp2_tgt *t, const uint8_t *data, uint32_t a, uint32_t b, uint32_t *dead)
{
    static const uint8_t zero[2048];
    struct exp2_lay L;
    uint32_t crc = 0, o = a, dend = 0, R = 0;

    if (t->tags && exp2_layout(t, &L) == 0) {
        dend = L.data < b ? L.data : b;
        R = 256u * L.bpp;
        while (o < dend) {
            const uint32_t rs = o / R * R, re = rs + R, hi = dend < re ? dend : re, live = rs + exp3_live(t, &L, rs);

            if (o < live) {
                const uint32_t lh = live < hi ? live : hi;

                crc = agx_rplf_crc32(crc, data + o, lh - o);
                o = lh;
            }
            if (o < hi) {
                for (uint32_t z = hi - o; z;) {
                    const uint32_t k = z < sizeof zero ? z : (uint32_t)sizeof zero;

                    crc = agx_rplf_crc32(crc, zero, k);
                    z -= k;
                }
                if (dead)
                    *dead += (hi - o) / 4;
                o = hi;
            }
        }
    }
    if (o < b)
        crc = agx_rplf_crc32(crc, data + o, b - o);
    return crc;
}

/* crc of the macOS pre-pass image (zero over the runs' bytes) of [a, b): chunks that nothing has touched */
static uint32_t exp3_pre_crc(const struct agx_exp2_tgt *t, uint32_t a, uint32_t b)
{
    static const uint8_t zero[256];
    uint32_t crc = 0, o = a;

    while (o < b) {
        int k = exp2_run_of(t, o);
        uint32_t end = b;

        if (k >= 0) {
            const uint32_t re = t->run[k][0] + t->run[k][1];
            uint8_t v[256];

            end = re < b ? re : b;
            for (unsigned q = 0; q < sizeof v; q++)
                v[q] = (uint8_t)t->run[k][2];
            for (uint32_t z = end - o; z;) {
                const uint32_t c = z < sizeof v ? z : (uint32_t)sizeof v;

                crc = agx_rplf_crc32(crc, v, c);
                z -= c;
            }
        } else {
            for (unsigned j = 0; j < t->nrun; j++)
                if (t->run[j][0] > o && t->run[j][0] < end)
                    end = t->run[j][0];
            for (uint32_t z = end - o; z;) {
                const uint32_t c = z < sizeof zero ? z : (uint32_t)sizeof zero;

                crc = agx_rplf_crc32(crc, zero, c);
                z -= c;
            }
        }
        o = end;
    }
    return crc;
}

void agx_exp3_check(const struct agx_exp2_tgt *t, const uint8_t *got, uint32_t got_len, struct agx_exp3_res *r)
{
    struct agx_exp3_res z = {0};
    struct exp2_lay L;
    const _Bool lay = t->tags && exp2_layout(t, &L) == 0;
    const uint32_t cs = 1u << t->chunk_log2;
    uint32_t rend = 0;
    _Bool open = 0;

    z.tile_x = z.tile_y = -1;
    for (uint32_t c = 0; c < t->nchunk; c++) {
        const uint32_t a = c * cs, b = (uint64_t)a + cs > t->len ? t->len : a + cs;
        const uint32_t want = t->crc[4 * c] | (uint32_t)t->crc[4 * c + 1] << 8 | (uint32_t)t->crc[4 * c + 2] << 16 | (uint32_t)t->crc[4 * c + 3] << 24;
        _Bool ok = 0;

        z.chunks++;
        if (got_len >= b) {
            const uint32_t have = agx_exp3_crc(t, got, a, b, &z.dead_words);

            if (have == want) {
                z.eq++;
                ok = 1;
            } else if (have == exp3_pre_crc(t, a, b))
                z.pre++;
            else
                z.other++;
        } else
            z.other++;
        if (ok)
            continue;
        if (open && a == rend) { /* adjacent to the open range */
            rend = b;
            if (z.nrng <= AGX_EXP3_RNG)
                z.rng[z.nrng - 1][1] = rend - z.rng[z.nrng - 1][0];
        } else {
            if (z.nrng == 0) {
                for (unsigned k = 0; k < 4; k++)
                    z.first_got[k] = a + 4 * k + 4 <= got_len ? ld32(got, a + 4 * k) : 0;
                if (lay && a < L.data) { /* the tile of the first byte of the chunk (the chunk may begin inside a tile: its region start) */
                    uint32_t x, y;

                    if (exp2_xy(&L, a / (256u * L.bpp) * (256u * L.bpp), &x, &y) == 0)
                        z.tile_x = (int)(x / 16), z.tile_y = (int)(y / 16);
                }
            }
            if (z.nrng < AGX_EXP3_RNG) {
                z.rng[z.nrng][0] = a;
                z.rng[z.nrng][1] = b - a;
            }
            z.nrng++;
            rend = b;
            open = 1;
        }
    }
    if (t->tags && got_len >= t->tag_pos + t->tag_len)
        for (uint32_t i = 0; i < t->tag_len; i++) {
            const uint8_t g = got[t->tag_pos + i], x = t->tags[i];

            z.tag_bytes++;
            if (g == x)
                z.tag_eq++;
            else if (g == (uint8_t)agx_exp2_pre(t, t->tag_pos + i))
                z.tag_pre++;
            else
                z.tag_other++;
        }
    z.pass = got_len >= t->len && z.eq == z.chunks;
    *r = z;
}

/* ---- which target does a reference picture belong to (pixel verdict) ---- */
int agx_exp2_fmt_is_depth(uint32_t fmt) { return fmt >= 250 && fmt <= 262; }

static int name_has(const char *name, const char *pfx, int whole) /* name starts with pfx (whole: and ends there) */
{
    unsigned i = 0;

    for (; pfx[i]; i++)
        if (name[i] != pfx[i])
            return 0;
    return !whole || name[i] == 0;
}

int agx_exp2_pick_colour(const struct agx_exp2 *e, uint64_t ref_bytes)
{
    int first = -1;

    if (e == NULL)
        return -1;
    for (unsigned pass = 0; pass < 3; pass++)
        for (unsigned i = 0; i < e->n && i < AGX_EXP2_MAXT; i++) {
            const struct agx_exp2_tgt *t = &e->t[i];
            int ok;

            if (agx_exp2_fmt_is_depth(t->fmt))
                continue;
            ok = pass == 0 ? name_has(t->name, "color0", 1) : pass == 1 ? name_has(t->name, "color", 0) : t->name[0] == 0;
            if (!ok)
                continue;
            if (first < 0)
                first = (int)i;
            if (ref_bytes == 0 || ref_bytes == 0x20 + (uint64_t)t->w * t->h * 4)
                return (int)i;
        }
    return first;
}

int agx_exp2_pick_depth(const struct agx_exp2 *e)
{
    if (e == NULL)
        return -1;
    for (unsigned i = 0; i < e->n && i < AGX_EXP2_MAXT; i++)
        if (e->t[i].fmt == 252)
            return (int)i;
    return -1;
}
