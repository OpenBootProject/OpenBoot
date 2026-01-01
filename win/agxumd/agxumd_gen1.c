// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_gen1.c - see agxumd_gen1.h.  The port of agxgen's builder for the triangle class.  Portable C.
 *
 * Citations are "py <file>:<line>" of tools/agxgen in the agxgen worktree at 529f0f0c; status P / H as the rule tables there say.  Where the Python does something this port cannot
 * explain it is ported as it is and the comment says so. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_render_replay.h"
#include "agx_user_block.h"
#include "gen/agx3_rules_gen.h"
#include "agxumd_bind.h"
#include "agxumd_fmt.h"
#include "agxumd_fmt_hw.h"
#include "agxumd_gg.h"
#include "agxumd_msaa.h"
#include "agxumd_smpdesc.h"
#include "agxumd_texdesc.h"
#include "agxumd_gen1.h"
#include "agxumd_lat3.h"
#include "agxumd_pipe.h"
#include "agxumd_rtc_lock.h"

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* roles and the layout (py layout.py)                                                                                                                */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

/* CAPTURE-G-GEN 10 (several colour targets): R_RT1..R_RT7 = colour targets 1..7 of the pass (py layout roles RT_COLOR1..), appended behind R_DBIAS so that the index of every older role
 * stays what the tests and tools know; role_order puts them behind R_RT0 (the py layout / container order) */
enum { R_VA0, R_STREAM, R_SL0, R_SL1, R_DRAWREC, R_STATE, R_CTXSW, R_USC, R_CONST, R_ETAB, R_DRV58, R_RT0, R_RTD, R_PIPE, R_DESC, R_ATTACH, R_ESLV, R_ESLF, R_SCISSOR, R_BIND,
       R_SH0, R_SH1, R_SH2, R_SH3, R_DBIAS, R_RT1, R_RT2, R_RT3, R_RT4, R_RT5, R_RT6, R_RT7,
       R_MS0,        /* GG3M (AGX_GG_MSAA): the private multisample surface of an MSAA pass (py role RT_MS0); R_RT0 is then the resolve target (or the spare 1x allocation of a store-only pass) */
       R_MS1, R_MS2, R_MS3, R_MS4, R_MS5, R_MS6, R_MS7,   /* G3FB I7: the multisample surfaces of targets 1..7 of a several-target MSAA pass (R_RTk is then target k's resolve target) */
       R_COUNT };
#define G1_MAX_RT 8u
/* the pool role of colour target k (0..7) */
static int rt_role(uint32_t k) { return k == 0 ? R_RT0 : R_RT1 + (int)k - 1; }
static int ms_role(uint32_t k) { return k == 0 ? R_MS0 : R_MS1 + (int)k - 1; }
static int is_rt_role(int r) { return r == R_RT0 || (r >= R_RT1 && r <= R_RT7) || (r >= R_MS0 && r <= R_MS7); }

/* py layout.py:171 POOL_SIZES (the sizes the capture allocated; the proven containers map them) */
static const uint32_t pool_size_base[R_COUNT] = {
    [R_VA0] = 0x10000, [R_STREAM] = 0x8000, [R_SL0] = 0x8000, [R_SL1] = 0x8000, [R_DRAWREC] = 0x8000, [R_STATE] = 0x8000, [R_CTXSW] = 0xc000, [R_USC] = 0x10000,
    [R_CONST] = 0x20000, [R_ETAB] = 0x10000, [R_DRV58] = 0x20000, [R_RT0] = 0x8000, [R_RTD] = 0x8000, [R_PIPE] = 0x70000, [R_DESC] = 0x8000, [R_ATTACH] = 0x8000, [R_ESLV] = 0x8000,
    [R_ESLF] = 0x8000, [R_SCISSOR] = 0x100000, [R_BIND] = 0x8000, [R_SH0] = 0x8000, [R_SH1] = 0x8000, [R_SH2] = 0x8000, [R_SH3] = 0x8000, [R_DBIAS] = 0xc0000,
    [R_RT1] = 0x8000, [R_RT2] = 0x8000, [R_RT3] = 0x8000, [R_RT4] = 0x8000, [R_RT5] = 0x8000, [R_RT6] = 0x8000, [R_RT7] = 0x8000,
};
static const char *const role_name[R_COUNT] = { "VA0", "STREAM", "SCRATCH_LOW0", "SCRATCH_LOW1", "DRAWREC", "STATE", "CTXSW", "USC_HEAP", "CONST_TABLE", "ETAB", "DRVPOOL58", "RT_COLOR0",
                                                "RT_DEPTH", "PIPE_HEAP", "DESC", "ATTACH", "ESL_V", "ESL_F", "SCISSOR", "BIND", "SCRATCH_HIGH0", "SCRATCH_HIGH1", "SCRATCH_HIGH2",
                                                "SCRATCH_HIGH3", "DEPTHBIAS", "RT_COLOR1", "RT_COLOR2", "RT_COLOR3", "RT_COLOR4", "RT_COLOR5", "RT_COLOR6", "RT_COLOR7", "RT_MS0", "RT_MS1", "RT_MS2", "RT_MS3", "RT_MS4", "RT_MS5", "RT_MS6", "RT_MS7" };
/* layout.roles(): the allocation order (also the order of the container's segments) */
static const uint8_t role_order[] = { R_VA0, R_STREAM, R_SL0, R_SL1, R_DRAWREC, R_STATE, R_CTXSW, R_USC, R_CONST, R_ETAB, R_DRV58, R_RT0, R_RT1, R_RT2, R_RT3, R_RT4, R_RT5, R_RT6,
                                      R_RT7, R_MS0, R_MS1, R_MS2, R_MS3, R_MS4, R_MS5, R_MS6, R_MS7, R_RTD, R_PIPE, R_DESC, R_ATTACH, R_ESLV, R_ESLF, R_SCISSOR, R_BIND, R_SH0, R_SH1, R_SH2, R_SH3, R_DBIAS };

#define DH (1ull << 40)
/* py layout.py:next_va (P, hardware fact), plus the 64 KB rule (task agx-tex item 1): VidMm maps whole 64 KB pages (AGX_VIDMM_PAGE), so the next pool starts no earlier than the 64 KB page
 * after the end of this one.  Python's rule alone puts a pool 0x4000 behind an allocation of 0x44000 bytes (256x256 colour: depth at 0xc8000 inside the colour mapping 0x80000..0xd0000).
 * The max keeps every address of the proven layouts (pools of 0x8000 / 0xc000 / multiples of 0x10000, the 64x64 target 0x8000: the page rule is already met) and moves a pool only where
 * its mapping could not exist; the Python parity runs apply the same function (tests/agxumd_host/parity.c). */
static uint64_t next_va(uint64_t va, uint64_t size)
{
    uint64_t n = (va + size + 0x4000 + 0x7fff) & ~0x7fffull, pg = (va + size + (AGX_VIDMM_PAGE - 1)) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);

    return n > pg ? n : pg;
}
static uint32_t up32(uint32_t x, uint32_t a) { return (x + a - 1) / a * a; }

#define G1_BASE_LAUNCH 16u       /* the launches the base pool sizes hold (every proven scene); a pass with more grows its pools (grow_pools) */
#define G1_D5_BLEND_CONST_OFF 0xba0u        /* AGX3_D5_BLEND_CONST_OFF of agx3_binding.h */
#define G1_MAX_XVB 8u
#define G1_MAX_XIB 1024u     /* distinct index buffers (address, size) in one pass: D3D11 applications bind another index buffer between draws all the time (DWM: one per sub-allocation of its dynamic chunk) */
#define G1_MAX_TEXS 128u     /* distinct textures (with their samplers) in one pass (D.24: was 4; one D5 slot per launch) */
#define G1_TEX_SET 0x8000u   /* D.25: draw_tex / launch[].tex key of a draw of the general pixel texture path: G1_TEX_SET | its register set */
#define G1_MAX_SMP 18u       /* the general pixel texture path: sampler array elements (16 registers, the driver's default, the Load sampler) */
#define G1_MAX_PACKS 128u    /* distinct shader pairs (program packs) in one pass (D.24: was 4; = AGX_GEN1_MAX_PIPE_PACKS) */

/* per extra pack: the item tables the resolver reads (swapped in by use_pack) */
struct g1_pctx { int32_t it_role[AGX_PP_MAX_ITEMS]; uint32_t it_off[AGX_PP_MAX_ITEMS]; int esl[AGX_PP_MAX_ITEMS]; };

#define G1_MAX_SCE 255u      /* GG4SPEC P.1: distinct scissor rectangles / biases of one pass (the entry number is 8 bits of the offset; more = the draw is dropped (g_fail_draw)) */
#define G1_MAX_DBE 255u
typedef struct g1 {
    const agx_progpack *pp;
    const agx_scene *sc;
    const agx_gen1_config *cfg;
    agx_g1_image *img;
    void *rd_user;
    int (*rd)(void *u, uint64_t va, size_t len, void *out);
    char *why;
    size_t whycap;
    uint8_t *wmap[R_COUNT];                 /* written flags, like pack.pool_image's `written` */
    uint32_t top[R_COUNT];                  /* Layout._top */
    /* the plan */
    uint32_t width, height;
    int has_depth, textured, indexed;
    int z_ro;                               /* G4A S3 (AGX_GG_DEPTHSRV, g4_dsrv_ro C): a read-only depth view: the plane is Loaded (z_load) and not stored (ZLS 0x00008044, +0x645 0) */
    int z_plain;                            /* G4A S1 (AGX_GG_DEPTHSRV, g4_dsrv_small C): a D32 plane under 16 px a side is stored uncompressed (ZLS 0x00080000: no compression, no tag plane) */
    int z_load;                             /* GG3Z Z.0 (AGX_GG_ZLOAD): the depth plane is Loaded (ZLS Z Load, bit 15 of the 3c8 word: UNPROVEN, no capture), not cleared */
    int nocol;                              /* GG2SPEC A (AGX_GG_ZONLY): a pass with no colour target (a DSV only) and a pipeline with no pixel shader: the zonly class (rule nocolour_attach) */
    int noatt;                              /* CAPIMPL3 P2 (AGX_GG_PSUAV): no colour target and no depth (g4_psuav_noatt C): nocol is set too, but the pipeline has a pixel program (its side effects) */
    const struct agx3_rule_format *fmt;
    const agx_gen1_rtfmt *rtf;
    uint32_t data_bytes, tag_bytes;         /* colour plane (target 0; the formats of the other targets: data_j / tag_j) */
    agx_rtview rtv_flat;                    /* LAYERED4: a copy of the layered view for a pass without hardware layer outputs (layered_n = 0: the draws write slice 0, D3D11) */
    const agx_rtview *rtv;                  /* GG3V R.1 (AGX_GG_RTVIEW): target 0 is a view of one subresource of its allocation (NULL = the whole target, package 182) */
    /* GG3R R.2 (AGX_GG_MRT): per colour target its own format, planes and tile offset.  Without the bit every entry equals target 0's and toff[j] = j * bpp (the equal-format rule of r_mrt4) */
    const agx_gen1_rtfmt *rtfj[G1_MAX_RT];
    const struct agx3_rule_format *fmtj[G1_MAX_RT];
    uint32_t data_j[G1_MAX_RT], tag_j[G1_MAX_RT];
    const agx_rtview *rtv_j[G1_MAX_RT];     /* MRTVIEW (LAYERED3): target j is a view of a subresource of its own allocation (rtv_j[0] = rtv); NULL = the whole allocation */
    uint32_t toff[G1_MAX_RT];               /* byte offset of target j in the tile pixel (the selector of the compiler's lstcol: agx3_rtfmt_align / agx3_rtfmt_bytes) */
    int mixed;                              /* G3FA I4 (AGX_GG_MRT8): several targets of which some are Loaded: built as a clear-class pass (the uber background program), the loaded targets in ld_mask */
    int mrt2ld;                             /* PACKS G3 (AGX_GG_GENGAP | MRT | ZLOAD, g4_mrt2_d32_ld C): two colour targets, both Loaded, with a depth Load: the pass of Apple's own 2-target Load programs (class bit 512), not the mixed uber form */
    int vload;                              /* PACKS R3 (AGX_GG_RTVIEW, g5_rtv_slice_load / _3d_load C): the pack is a slice / 3-D plane Load pack (class bits 1024 / 2048): the read state of set A is the whole allocation's */
    uint32_t ld_mask;                       /* bit j = colour target j is Loaded (not cleared) by the pass; the load mask of the background set (+0x16c) and the clear mask is the rest */
    uint32_t tile_total;                    /* bytes of all targets in a tile pixel before the power-of-two rounding of tile_bpp */
    uint32_t ms;                            /* GG3M (AGX_GG_MSAA): sample count of the pass (0 = the single-sample pass).  The colour target is the private multisample surface (pool R_MS0), R_RT0 the resolve target (msres) or a spare */
    uint32_t ms_data, ms_tag;               /* the surface's data / tag plane bytes (agx_gen1_ms_size) */
    uint32_t ms_data_j[G1_MAX_RT];          /* G3FB I7: the same per target (equal formats: equal values; target 0's = ms_data) */
    int msres;                              /* the pass stores AND resolves (agx_target.ms.res_on): R_RT0 is the application's resolve target at ms.res_va */
    uint8_t res_j[G1_MAX_RT];               /* MSCOLOR3: target j has its own resolve (res_on).  In a several-target pass with a resolve some targets may have none (the application resolved one target before a flush): the others resolve into the generator's own spare allocation (the resolve slot of a store-only pass) */
    uint32_t ncolor;                        /* CAPTURE-G-GEN 10: colour targets of the pass (1..G1_MAX_RT); target k's pool is rt_role(k) */
    uint32_t rt_pitch;                      /* DISPLAY.md 12.9: != 0 = the colour target is LINEAR (rows of rt_pitch bytes, no tag plane: tag_bytes 0) */
    int rt_plain;                           /* D3D11-PATH D.29: the colour targets have a side under 16 px: plain twiddled (agx_gen1_rt_compressed), no compression marks, no tag plane */
    uint32_t depth_data, depth_tag;
    /* CAPTURE-G-GEN 9: a depth32_float + stencil8 target (agx_gen1_zs_class 2): the stencil plane at st_off of the depth allocation; st_store = the stencil is stored (a pass that does not clear the
     * stencil and whose pipelines never test / write it builds the stencil as clear + don't care: the memory keeps the earlier contents, r_dep_d32s8) */
    int has_stencil, st_store;
    /* CAPTURE-G-GEN 10: the stencil is LOADED (a pipeline of the pass tests / writes a stencil the pass does not clear): ZLS control bit 14 (Mesa genxml cmdbuf.xml "ZLS Control" S Load, H: no Apple
     * capture loads a depth or stencil plane; every captured ZLS bit (2 / 4 / 6 / 8 compress, 18 / 19 store, 25..26 format) sits where Mesa's layout has it), the stencil then stored */
    int st_load;
    uint32_t cur_draw;                      /* the draw whose records the stream writes (its stencil reference) */
    uint32_t st_off, st_data, st_tag;
    uint64_t zo_d, zo_dt, zo_s, zo_st;      /* GG3B (AGX_GG_ZSHAPE): the byte offsets from the depth pool base of the depth data / its tags / the stencil data / its tags: a DSV of a level / slice names them (agx_zview), else 0 / depth_data / st_off / st_off + st_data */
    uint32_t psize[R_COUNT];                /* pool sizes of this pass: pool_size_base, the two render-target pools by the size rules */
    uint32_t xvb_region_bytes;              /* REGIONVTAB: bytes of the slot-table copies behind the region's index data (0 = none) */
    uint32_t inline_bytes;                  /* inline buffer bytes of the NEW scene (py build.py:_inline_bytes) */
    /* placement of the pack's items */
    int32_t it_role[AGX_PP_MAX_ITEMS];      /* my role, -1 */
    uint32_t it_off[AGX_PP_MAX_ITEMS];      /* placed offset */
    uint32_t it_len[AGX_PP_MAX_ITEMS];      /* placed length (the region record of the donor is cut to its driver tables) */
    uint32_t const_shift_u;
    int esl[AGX_PP_MAX_ITEMS];              /* the item is an ESL block */
    /* vertex data regions */
    uint8_t *vdata;
    uint32_t vsize;
    uint32_t vb_off;                        /* in the constants pool */
    int vb_inplace;                         /* D3D11-PATH D.27: the buffer is bound where it is (its GPU VA), not copied into the constants pool (agx_gen1_buffer_inplace) */
    /* the index buffers: every draw carries its OWN index buffer in its index list (IndexBuffer address + trailer extent, CAPTURE-G-GEN item 2), so the distinct (address, size) pairs of the pass's indexed
     * draws each get a place: the first one as before (a copy behind the vertex buffer below 64 KiB, in place from there: the layout of every one-buffer pass), every further one bound in place */
    uint32_t nxib;
    struct g1_xib { uint64_t va; uint32_t size, off; uint8_t *data; int inplace; } *xib;
    uint32_t *draw_ib;                      /* per draw: index into xib (indexed draws only) */
    uint32_t xib_bytes;                     /* bytes the copies of ALL index buffers take in the pool (each rounded up to 0x100) */
    int region;                             /* the pack is of the "region" vertex-data regime (a Load pack: donor r2_f_fbfetch): the driver tables of the donor record at CONST +0x2d00, vertex data from +0x4d00 (py build.py REGION_RECORD) */
    /* one launch per run of draws with the same vertex uniform table and vertex buffer (M2-PREP generator v2, MULTIDRAW.md): launch 0 is the pack's own, a later one has its own vertex ESL
     * block (+ vs_const record with the draw's table, + the D0 vertex-buffer cell) and its own fragment ESL block, as macOS lays out every launch (r2_t_2pso_same / _aba) */
    uint32_t nlaunch;
    uint32_t fs_tab_owner;                  /* PIXTAB: the launch whose pixel table is the pass's record when launch 0's pack has none (0 = launch 0, the normal case) */
    struct g1_launch { uint32_t vb, vs_esl_off, fs_esl_off, const_off, cell_off, pack, outputs; int frag_only; uint32_t draw0, fs_rec_off, tex, slot; } *launch;   /* D.25: tex = the draw_tex key, slot = its D5 slot (offset in D5, multitex) */   /* ndraws entries (calloc'd at the start of the build) */
    const agx_progpack *pps[G1_MAX_PACKS];   /* pps[0] = the pack of draw 0 (the pack of the pass); the others only place their pipeline items (code / CF records, ESL copies per launch) */
    uint32_t npack, cur_pack;
    int multi;                              /* the caller mapped pipelines to packs: shader pairs may differ between draws */
    int usc_moved;                          /* D.24: the code pool outgrew its base size and sits behind the last pool (grow_pools) */
    uint8_t pipe_pack[AGX_SCENE_MAX_PIPES];
    struct g1_pctx *pctx[G1_MAX_PACKS];
    uint32_t pack_va0_mask;
    uint32_t *draw_launch;                  /* ndraws entries */
    /* GG4SPEC P / R.2: the pass's scissor array (D4) and depth-bias array (D10): entry 0 = the whole target / the default, entries 1.. the distinct clip rectangles / biases the draws select */
    uint16_t *draw_sce, *draw_dbe;          /* per draw: the D4 / D10 entry number (0 = none: entry 0).  calloc'd at the start of the build (free at the end) */
    uint32_t nsce, ndbe;
    int32_t sce[G1_MAX_SCE][4];
    float sce_z[G1_MAX_SCE][2];             /* ZVALCLAMP: the entry's min_z / max_z (0, 1 = the default range) */
    float dbe[G1_MAX_DBE][3];
    uint32_t nxvb;                          /* vertex buffers of the draws other than draw 0's: copies in the constants pool behind the index buffer */
    struct g1_xvb { uint64_t va; uint32_t size, off; uint8_t *data; int inplace; uint32_t ntab; } xvb[G1_MAX_XVB];   /* ntab: a GG4U2 slot table (data = its bytes, va unused) */
      /* D.27: inplace = bound at va, no copy (off unused) */
    uint8_t *draw_vb;                       /* per draw: 0 = draw 0's buffer, 1 + j = xvb[j] */
    uint32_t (*draw_rc)[AGX_BIND_CBV_SLOTS];   /* root constants: offset in the constants pool of the values of draw i for b<n>, 0xffffffff none (a copy per distinct value set) */
    uint32_t fs_cd_off;                     /* the pixel constant-data buffer (agx_progpack.fs_const_words, CAPTURE-G-COMPILER.md section 16): its offset in the constants pool */
    int ov_item;                            /* resolver override while a later launch's vertex ESL block is placed: the item, and the D0 cell its first pair points at */
    uint32_t ov_cell;
    /* the sampled texture (py texstate.py) */
    /* the sampled textures (draw 0's is tex[0]; CAPTURE-G-GEN item 2: draws with another texture / sampler get a texture each, a D5 slot per launch) */
    uint32_t ntex;
    struct g1_tex {
        int draw;                           /* the first draw that binds it */
        uint8_t *mem;                       /* data plane (Morton storage of the whole chain) then tag plane */
        uint32_t data, tag, off;            /* bytes of the two planes, offset in the constants pool (rule texture_placement) */
        uint32_t w, h, levels;
        const agx_gen1_texfmt *fmt;         /* the sampled texture's format row */
        uint32_t layers;                    /* > 1: a 2-D array (section 16, build_array_one) */
        uint64_t ext_va;                    /* D3D11-PATH D.7: != 0 = a rendered (compressed) target sampled where it is: data plane at ext_va, tag plane behind it, no copy (mem NULL) */
        uint32_t pitch;                     /* DISPLAY.md 12.9: != 0 (with ext_va) = a LINEAR rendered target of rows of `pitch` bytes, no tag plane */
        const agx_scene_texture *srcp;      /* D.25: the template texture's view and sampler (the register the program names, or the draw's texture / sampler) */
        const agx_scene_sampler *smpp;
        uint8_t plain;                      /* D3D11-PATH D.29: a rendered target with a side under 16 px sampled in place: plain twiddled, no compression marks, no tag plane */
    } tex[G1_MAX_TEXS];
    uint16_t *draw_tex;                     /* the draw's binding key: a template texture j (tex[j]), or G1_TEX_SET | set (a pipeline of the general pixel texture path, register set `set` of the scene) */
    int multitex;                           /* more than one binding in the pass: every launch has its own self-contained D5 slot (launch[].slot; 0xb80 + 0x80 * k while every slot is a template slot) */
    uint32_t slots_end;                     /* multitex: the end of the last launch's slot in D5 */
    uint64_t sampler_word;                  /* the driver's sampler record for the scene block (draw 0's sampler) */
    /* PS constants per launch (CAPTURE-G-GEN item 3): the fs_const record of a launch whose pixel words differ from launch 0's, 0 = the pass's own record at AGX_PIPE_FS_ETAB_OFF */
    int ov_fs_item;                         /* resolver override while the fragment ESL block of a later launch is placed: the item, its D5 slot and its fs_const record */
    uint32_t ov_slot, ov_fs_rec;
    uint32_t fs_rec0;                       /* D3D11-PATH D.14: the pass's fs_const record (AGX_PIPE_FS_ETAB_OFF, or behind the pack's ETAB items when a pack item sits there: the Load donor) */
    /* loadAction = Load (agx-load, LOAD.md): the colour target is loaded by the background program of a Load pack, not cleared */
    int load;
    /* PERF.md sections 11 / 11.7 (ClearHist): a dual pack ("passprog":"dual_history", tools/agxfill/make-clearh-pack.py) carries the generic first-use pass programs (kind
     * pass_program) AND r2_clrdraw_C_S's later-pass programs (kind pass_program_hist: load / clear-colour background pair, specialised end-of-tile pair).  clrh = this pass places
     * the history set (hist_form(): knob bits, format, class), D1 is then the compact layout of a later pass; clrh_bg = the format's own background / load colour pack
     * (hist_bg_variant) is written over the rgba8 one in the two background code records */
    int dual, clrh;
    uint32_t clrh_abi;
    uint32_t va0_base;                      /* the VA-0 table slot of pipeline 0: 0x1c0, behind the earlier pass's 0x3c0 bytes of driver programs for a Load pass (py prefill.va0_base, rule va0_slots) */
    int esl_order[6], n_esl_order;          /* load pass: the pass programs (tag index into esl_f_tag) in ESLF placement order */
    int esl_tags[6];                        /* the pack item of each tag, -1 none */
    /* the general pixel texture path (agx3c_result.ps_gentex, CAPTURE-G-COMPILER.md 12.3): the arrays indexed by register.  D.25: gentex = some pipeline of the pass is of this path; its draws
     * name register sets of the scene (draws[].ps_set), every distinct view of those sets is one texture gt[] (placed once), set_gt[set][reg] its index (0xff unbound).  gt_one = the 103 layout
     * (one pipeline, one set, no template texture): one binding table at +0xb80, the arrays behind the fragment data pool */
    int gentex, gt_one;
    uint32_t ngt;
    struct g1_tex gt[G1_MAX_TEXS];          /* layers > 1: a 2-D array (section 16) */
    const agx_scene_texture *gt_src[G1_MAX_TEXS];
    uint8_t set_gt[AGX_SCENE_MAX_PSSETS][AGX_SCENE_MAX_TEX];
    uint64_t sets_used;                     /* bit k: set k is named by a draw of the general path */
    int vtex;                               /* CAPIMPL2: the pass's vertex program samples (progpack vs_tex): D0 holds its state / sampler arrays, vs_gt[k] = gt index of element k */
    uint8_t vs_gt[AGX_SCENE_MAX_TEX];
    /* user-visible results */
    int64_t err;
    agx_g1_arena *ar;                       /* PERF.md section 8 GenArena: the buffers kept between passes, NULL none */
    uint64_t *site_va;                      /* PERF.md section 8 (GenFast bit 2): while set, res_site_va_w notes the VA it decides for site j of the item being placed (site_set bit j) */
    uint8_t *site_set;
} g1;

/* PERF.md section 8 (GenArena): every buffer here is owned by the arena; a pool buffer is all zero while it is not lent to an image (lent = the image's pool[].data points at it) */
#define G1_AR_TABS 5u
struct agx_g1_arena {
    struct { uint8_t *data, *wmap; uint32_t cap; int lent; } pool[AGX_G1_NROLE];
    uint8_t *tmp;                           /* the 0x80000 item scratch (malloc semantics: its contents are not used before they are written) */
    uint8_t *st;                            /* the control stream buffer (realloc semantics) */
    uint32_t st_cap;
    void *tab[G1_AR_TABS];                  /* launch, draw_launch, draw_vb, draw_rc, draw_tex: zeroed to the size asked (calloc semantics) */
    size_t tab_cap[G1_AR_TABS];
};

agx_g1_arena *agx_g1_arena_create(void) { return (agx_g1_arena *)calloc(1, sizeof(agx_g1_arena)); }

void agx_g1_arena_destroy(agx_g1_arena *ar)
{
    if (!ar)
        return;
    for (uint32_t i = 0; i < AGX_G1_NROLE; i++) {
        free(ar->pool[i].data);
        free(ar->pool[i].wmap);
    }
    free(ar->tmp);
    free(ar->st);
    for (uint32_t i = 0; i < G1_AR_TABS; i++)
        free(ar->tab[i]);
    free(ar);
}

/* a zeroed table of `bytes` from slot t of the arena (calloc without an arena) */
static void *ar_tab(agx_g1_arena *ar, uint32_t t, size_t bytes)
{
    if (!ar)
        return calloc(1, bytes);
    if (ar->tab_cap[t] < bytes) {
        void *n = calloc(1, bytes);

        if (!n)
            return NULL;
        free(ar->tab[t]);
        ar->tab[t] = n;
        ar->tab_cap[t] = bytes;
        return n;
    }
    memset(ar->tab[t], 0, bytes);
    return ar->tab[t];
}

/* the pool buffer (data + write map) of `role`, zero, at least `size` bytes: lent from the arena, or calloc'ed */
static int ar_pool(g1 *g, int role, uint32_t size)
{
    agx_g1_arena *ar = g->ar;
    agx_g1_pool *p = &g->img->pool[role];

    if (!ar || ar->pool[role].lent) {
        p->data = (uint8_t *)calloc(1, size);
        g->wmap[role] = (uint8_t *)calloc(1, size);
        return p->data && g->wmap[role] ? 0 : -1;
    }
    if (ar->pool[role].cap < size) {
        free(ar->pool[role].data);
        free(ar->pool[role].wmap);
        ar->pool[role].data = (uint8_t *)calloc(1, size);
        ar->pool[role].wmap = (uint8_t *)calloc(1, size);
        ar->pool[role].cap = size;
        if (!ar->pool[role].data || !ar->pool[role].wmap) {
            free(ar->pool[role].data);
            free(ar->pool[role].wmap);
            ar->pool[role].data = ar->pool[role].wmap = NULL;
            ar->pool[role].cap = 0;
            return -1;
        }
    }
    ar->pool[role].lent = 1;
    p->data = ar->pool[role].data;
    g->wmap[role] = ar->pool[role].wmap;
    return 0;
}

/* the write map of `role` is the arena's (freed with the arena, not with the pass) */
static int ar_owns_wmap(const g1 *g, uint32_t role) { return g->ar && g->wmap[role] && g->wmap[role] == g->ar->pool[role].wmap; }

/* make pack j the pack the resolver and place_item work on (its item tables swapped in) */
static void use_pack(g1 *g, uint32_t j)
{
    struct g1_pctx *c;

    if (g->cur_pack == j)
        return;
    c = g->pctx[g->cur_pack];
    memcpy(c->it_role, g->it_role, sizeof g->it_role);
    memcpy(c->it_off, g->it_off, sizeof g->it_off);
    memcpy(c->esl, g->esl, sizeof g->esl);
    c = g->pctx[j];
    memcpy(g->it_role, c->it_role, sizeof g->it_role);
    memcpy(g->it_off, c->it_off, sizeof g->it_off);
    memcpy(g->esl, c->esl, sizeof g->esl);
    g->pp = g->pps[j];
    g->cur_pack = j;
}

/* IndexExtra.output_class of a draw by the vertex-output count (position included) [capture]: <= 9 -> 7 (243 scenes of the first corpora), 10 -> 6, and the M5 session-G captures (decode-stream of
 * ./scratch/agxcap-m5-2026-11-24/scenesG): g_v_attr5_part 11 -> 6, g_v_varycnt 12 -> 5 / 16 -> 3 / 28 -> 0 / 32 -> 0, g_r_flat 13 -> 4, g_v_attr5 14 -> 4, r2_geo8 36 -> 0, g_v_many 68 -> 0.
 * The value never rises with the count (it reads as a vertex batch size), so every count >= 28 is 0.
 * P9HANG round 21a (dwm's 20-output index list, the one class-1 refusal of 169): a count between two captured points takes the class of the next captured count ABOVE it (15 -> 3 of 16,
 * 17..27 -> 0 of 28): a batch sized for more outputs holds fewer (the safe side; I, not Apple's value for that count, which no capture has: possibly a smaller batch than Apple's) */
int agx_gen1_output_class(uint32_t outputs, uint32_t *cls)
{
    static const int8_t tab[17] = { 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 6, 6, 5, 4, 4, 3, 3 };     /* index = outputs, 0..16 */

    if (outputs > 16) { *cls = 0; return 0; }
    *cls = (uint32_t)tab[outputs];
    return 0;
}

static int g_fail(g1 *g, const char *fmt, ...)
{
    va_list ap;

    if (g->why && g->whycap) {
        va_start(ap, fmt);
        vsnprintf(g->why, g->whycap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* GG3L (spec L.1): a refusal that names draw `d` (the front drops it and rebuilds the pass); the kind is written into the image (zeroed by every build = AGX_G1F_PASS) */
static int g_fail_draw(g1 *g, uint32_t d, const char *fmt, ...)
{
    va_list ap;

    if (g->why && g->whycap) {
        va_start(ap, fmt);
        vsnprintf(g->why, g->whycap, fmt, ap);
        va_end(ap);
    }
    if (g->img) {
        g->img->fail_kind = AGX_G1F_DRAW;
        g->img->fail_draw = d;
    }
    return -1;
}

/* EMPTYCLIP (MISC.md): draw 0 has an empty clip rectangle (an empty viewport or scissor): it draws nothing, so with the bit the front drops that draw (LISTDRAW) and the pass lives on with its other draws or as a
 * clear-only pass (null_draw_passes); without the bit the whole pass, its clear included, is dropped (the driver writes {0x80000000, 0} for it: not captured; py rules.region_clip NotSupported) */
static int g_fail_empty_clip(g1 *g)
{
    if (agx_gg_bits() & AGX_GG_EMPTYCLIP)
        return g_fail_draw(g, 0, "draw 0: empty clip rectangle");
    return g_fail(g, "empty clip rectangle (the driver writes {0x80000000, 0}: not captured; py rules.region_clip NotSupported)");
}

/* GG3L: a count limit of the pass (distinct register sets): the front splits the pass at the first draw over it (agx_scene_build left it in sc->fail_draw) */
/* CAPIMPL2: D0 = head (0x100), the 16-entry table of the D0-table form (to + 0x120), then for a vertex program that samples its texture states (0x20 each) and samplers (0x20 each, the Load sampler last) */
static uint32_t d0_bytes(const agx_progpack *pp)
{
    if (pp->vs_tex)
        return 0x120u + 0x20u * (pp->vs_ntex + pp->vs_nsmp + 1u);
    return pp->vs_d0_table ? 0x120u : 0x100u;
}

static int g_fail_split(g1 *g, const char *fmt, ...)
{
    va_list ap;

    if (g->why && g->whycap) {
        va_start(ap, fmt);
        vsnprintf(g->why, g->whycap, fmt, ap);
        va_end(ap);
    }
    if (g->img) {
        g->img->fail_kind = AGX_G1F_SPLIT;
        g->img->fail_draw = g->sc->fail_draw;
    }
    return -1;
}

/* the first draw of the pass that uses pipeline p (a pipeline refusal names the pipeline, the front drops its draws one by one) */
static uint32_t first_draw_of_pipe(const g1 *g, uint32_t p)
{
    for (uint32_t d = 0; d < g->sc->ndraws; d++)
        if (g->sc->draws[d].pipeline == p)
            return d;
    return 0;
}

static uint64_t rva(const g1 *g, int role) { return g->img->pool[role].va; }

/* py layout.Layout.reserve: bump allocation inside a pool */
static int reserve(g1 *g, int role, uint32_t size, uint32_t align, uint32_t *off, const char *what)
{
    uint32_t o = up32(g->top[role], align ? align : 1);

    if ((uint64_t)o + size > g->psize[role])
        return g_fail(g, "%s: %s of 0x%x bytes at +0x%x does not fit in the pool of 0x%x bytes", role_name[role], what, size, o, g->psize[role]);
    g->top[role] = o + size;
    *off = o;
    return 0;
}

static int fixed(g1 *g, int role, uint32_t off, uint32_t size, const char *what)
{
    if ((uint64_t)off + size > g->psize[role])
        return g_fail(g, "%s: %s at +0x%x does not fit", role_name[role], what, off);
    if (g->top[role] < off + size)
        g->top[role] = off + size;
    return 0;
}

static int g_put_fast = -1;   /* PERF.md section 7: GenFast bit 0, read once */
static int g_gen_tpl = -1;    /* PERF.md section 8: GenFast bit 1, read once */
static int g_gen_memo = -1;   /* PERF.md section 8: GenFast bit 2, read once */

static int g_pool_map = -1;   /* PERF.md section 7: PoolMap, read once */

void agx_gen1_force_poolmap(int v) { g_pool_map = v; }

int agx_gen1_buffer_inplace(uint64_t size) { return size >= AGX_GEN1_BUFFER_INPLACE_MIN; }
uint32_t agx_gen1_hw_colour_mask(uint32_t d3d_mask) { return (d3d_mask & 1u) << 3 | (d3d_mask & 2u) << 1 | (d3d_mask & 4u) >> 1 | (d3d_mask & 8u) >> 3; }

/* P9HANG round 18: the index list names its buffer as 2^40 + VA[39:0] (IndexBuffer lo = VA[31:0], the header's index_buffer_hi8 = VA[39:32], 0 here as in every capture), so the VDM
 * index fetch (requestor 0xaa dVDM_ILD) can only read a buffer inside [2^40, 2^40 + 4 GiB).  A D3D11 buffer at a process VA below 2^40 (0x62.._....) bound in place made it read
 * 0x100_8019_3d00 for 0x62_8019_3d00 (DM3 gate 1: Page Invalid, no stamps, a hang).  Such a buffer is copied into the constants pool like the first one. */
static int xib_inplace(uint32_t j, uint64_t va, uint32_t size)
{
    const uint64_t base = 1ull << 40;

    if (va < base || va - base + size > (1ull << 32))
        return 0;
    return j > 0 || agx_gen1_buffer_inplace(size);
}

void agx_gen1_force_genfast(int bits)
{
    g_put_fast = bits & 1;
    g_gen_tpl = (bits >> 1) & 1;
    g_gen_memo = (bits >> 2) & 1;
}

/* py pack.pool_image put: one write into a pool, refusing a different byte over a written one */
/* the pass has no fragment stage: the zonly class (a no-attachment pass of CAPIMPL3 keeps its pixel program) */
#define G1_NOFS(g) ((g)->nocol && !(g)->noatt)

/* CAPIMPL3 P2 (g4_psuav_noatt C): the extent of a pass without attachments = draw 0's viewport (Metal: renderTargetWidth / Height; D3D11: the viewport bounds the rasterised area) */
static int noatt_extent(const agx_scene *sc, uint32_t *w, uint32_t *h)
{
    const agx_scene_viewport *v = &sc->draws[0].viewport;
    const float r = v->x + v->w, b = v->y + v->h;

    if (sc->ndraws == 0 || !sc->draws[0].has_viewport || !(r >= 1.0f) || !(b >= 1.0f) || r > (float)AGX_GEN1_MAX_DIM || b > (float)AGX_GEN1_MAX_DIM)
        return -1;
    *w = (uint32_t)r + ((float)(uint32_t)r < r);
    *h = (uint32_t)b + ((float)(uint32_t)b < b);
    return 0;
}

/* CAPIMPL P1 (AGX_GG_PSUAV): some pipeline of the pass has a pixel program with side effects (agx3c ps_uav bit 0) */
#define AGX_GEN1_PASS_TYPE_EARLY_SIDE 3u      /* FR2 pass type of Apple's [[early_fragment_tests]] side-effect fragment (g4_psuav_store_e C; Mesa's TRANSLUCENT_PUNCH_THROUGH, I) */
static int psuav_side(const g1 *g)
{
    uint32_t j;

    for (j = 0; j < g->npack; j++)
        if (g->pps[j]->fs_psuav & 1u) {
            const uint32_t f = g->pps[j]->fs_ps_imgf;

            if ((f & AGX3_PSF_ATOMIC) && !(f & AGX3_PSF_PLAIN))      /* G7IMPLB2 P3 (g7_psuav_cmpx C): an atomic-only program leaves user +0x645 at 0 */
                continue;
            return 1;
        }
    return 0;
}

/* MSLOOP4: some pipeline of the pass has a pixel program with the 4x per-sample loop frame */
static int ms_loop_pass(const g1 *g)
{
    uint32_t j;

    for (j = 0; j < g->npack; j++)
        if (g->pps[j]->fs_ms_loop)
            return 1;
    return 0;
}

/* G7IMPLB2: the window form of the pass's RW-texture program */
static uint32_t psf_form(const g1 *g)
{
    return g->pp ? g->pp->fs_ps_imgf : 0u;
}

static int put(g1 *g, int role, uint32_t off, const void *data, size_t len, const char *what)
{
    agx_g1_pool *p = &g->img->pool[role];
    const uint8_t *d = (const uint8_t *)data;
    size_t i;

    if (!p->data && ar_pool(g, role, g->psize[role]))
        return g_fail(g, "out of memory");
    if ((uint64_t)off + len > g->psize[role])
        return g_fail(g, "%s: %s at +0x%x (0x%zx bytes) leaves its pool of 0x%x bytes", role_name[role], what, off, len, g->psize[role]);
    if (g_put_fast < 0)
        g_put_fast = agx_kmt_knob("AGXUMD_GENFAST", "GenFast", AGXUMD_DEF_GENFAST) & 1;
    /* PERF.md section 7 (switch AGXUMD_GENFAST / HKLM\\SOFTWARE\\AgxUmd\\GenFast bit 0, default 0): the byte-wise overlap check ran over every byte of every write (94 % of the image build in a
     * host profile); a range with no written byte (memchr over the write map) cannot conflict, so the loop runs only where something was written before. The same refusals. */
    if (!g_put_fast || memchr(g->wmap[role] + off, 1, len) != NULL)
        for (i = 0; i < len; i++) {
            uint32_t j = off + (uint32_t)i;

            if (g->wmap[role][j] && p->data[j] != d[i])
                return g_fail(g, "%s+0x%x: %s overwrites a different byte", role_name[role], j, what);
        }
    if (len && agx_dump_on()) {   /* M2-PREP 53: the intended content of every placed record: role, pool offset (pool VA is on the POOL line), purpose, bytes (all of a small record, else the first 64) */
        char hex[0x400 + 1];
        size_t n = len <= 0x200 ? len : 64, q;

        for (q = 0; q < n; q++)
            snprintf(hex + 2 * q, 3, "%02x", d[q]);
        agx_dump_note("PUT role=%d off=0x%x len=0x%zx what=\"%s\" bytes=%s%s", role, off, len, what, hex, n < len ? "..." : "");
    }
    if (len) {
        memcpy(p->data + off, d, len);
        memset(g->wmap[role] + off, 1, len);
        if (!p->written || off < p->lo)
            p->lo = off;
        if (!p->written || off + len > p->hi)
            p->hi = off + (uint32_t)len;
        p->written = 1;
    }
    return 0;
}

static void pack_words_to(uint8_t *out, const uint32_t *w, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        out[4 * i] = (uint8_t)w[i];
        out[4 * i + 1] = (uint8_t)(w[i] >> 8);
        out[4 * i + 2] = (uint8_t)(w[i] >> 16);
        out[4 * i + 3] = (uint8_t)(w[i] >> 24);
    }
}

/* the store-role name of the pack -> my role (py layout.py:STORE_ROLES / store_role); -1 for a role this port does not place */
static int role_of_store(const g1 *g, const char *r)
{
    (void)g;
    if (!strcmp(r, "VA0")) return R_VA0;
    if (!strcmp(r, "USC")) return R_USC;
    if (!strcmp(r, "CONST")) return R_CONST;
    if (!strcmp(r, "ETAB")) return R_ETAB;
    if (!strcmp(r, "Z58")) return R_DRV58;
    if (!strcmp(r, "ATT")) return R_ATTACH;
    if (!strcmp(r, "DESC")) return R_DESC;
    if (!strcmp(r, "ESLV")) return R_ESLV;
    if (!strcmp(r, "ESLF")) return R_ESLF;
    if (!strcmp(r, "SCISSOR")) return R_SCISSOR;
    if (!strcmp(r, "DBIAS")) return R_DBIAS;
    if (!strcmp(r, "FDATA") || !strcmp(r, "POOL_D5")) return R_BIND;
    if (!strcmp(r, "RT0")) return R_RT0;
    if (!strcmp(r, "MS0")) return R_MS0;
    if (!strncmp(r, "MS", 2) && r[2] >= '1' && r[2] <= '7' && !r[3]) return ms_role((uint32_t)(r[2] - '0'));
    if (!strncmp(r, "RT", 2) && r[2] >= '1' && r[2] <= '7' && !r[3]) return rt_role((uint32_t)(r[2] - '0'));
    if (!strncmp(r, "HEAP_", 5)) return R_PIPE;
    return -1;
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* the framebuffer / texture storage geometry (py fbc.py:Layout, :92-125, status H "Mesa ail rules, checked against the capture's allocation sizes")                */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

typedef struct fbc_layout { uint32_t tw, th, awidth, data, meta, bpp; } fbc_layout;

static uint32_t npot(uint32_t v)
{
    uint32_t p = 1;

    while (p < v)
        p <<= 1;
    return p;
}

/* the low 16 bits of v in the even bit positions (CPUBURN.md: the magic-number spread, the same value as the old 16-round bit loop, checked for every 16-bit input by bench_cpupath) */
static uint32_t spread16(uint32_t v)
{
    v &= 0xffffu;
    v = (v | (v << 8)) & 0x00ff00ffu;
    v = (v | (v << 4)) & 0x0f0f0f0fu;
    v = (v | (v << 2)) & 0x33333333u;
    v = (v | (v << 1)) & 0x55555555u;
    return v;
}

static uint32_t interleave16(uint32_t x, uint32_t y)
{
    return spread16(x) | spread16(y) << 1;
}

static int fbc_tile(uint32_t bpp, uint32_t *tw, uint32_t *th)
{
    switch (bpp) {
    case 1: *tw = 128; *th = 128; return 0;
    case 2: *tw = 128; *th = 64; return 0;
    case 4: *tw = 64; *th = 64; return 0;
    case 8: *tw = 64; *th = 32; return 0;
    case 16: *tw = 32; *th = 32; return 0;
    }
    return -1;
}

/* samples == 1; levels > 1: the full chain to 1x1 is allocated before the tag plane (py :Layout.__init__, H: 2 textures) */
static void fbc_make(fbc_layout *L, uint32_t w, uint32_t h, uint32_t bpp, uint32_t levels)
{
    uint32_t tw = 64, th = 64;

    (void)fbc_tile(bpp, &tw, &th);
    L->bpp = bpp;
    if (w >= tw && h >= th) {
        L->tw = tw;
        L->th = th;
        L->awidth = (w + tw - 1) / tw * tw;
        L->data = L->awidth * ((h + th - 1) / th) * th * bpp;
    } else {
        uint32_t pw = npot(w), ph = npot(h);

        L->tw = L->th = pw < ph ? pw : ph;
        L->awidth = pw;
        L->data = pw * ph * bpp;
    }
    L->data = (L->data + 127) / 128 * 128;
    if (levels > 1) {
        uint32_t lw = w, lh = h;

        while (lw > 1 || lh > 1) {
            lw = lw / 2 ? lw / 2 : 1u;
            lh = lh / 2 ? lh / 2 : 1u;
            if (lw >= 16 || lh >= 16) {
                fbc_layout sub;

                fbc_make(&sub, lw, lh, bpp, 1);
                L->data += sub.data;
            } else {
                L->data += (npot(lw) * npot(lh) * bpp + 127) / 128 * 128;
            }
        }
    }
    {
        uint32_t mw = npot(w > 16 ? w : 16) / 16, mh = npot(h > 16 ? h : 16) / 16;

        if (bpp == 16)
            mh *= 2;
        L->meta = (mw * mh * 8 + 127) / 128 * 128;
    }
}

static uint32_t fbc_px_off(const fbc_layout *L, uint32_t x, uint32_t y)
{
    uint32_t mx = L->tw - 1, my = L->th - 1;

    return ((y & ~my) * L->awidth + (x & ~mx) * L->th + interleave16(x & mx, y & my)) * L->bpp;
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* the pack resolver: where every site of a pack item points (py build.py:_site_sym)                                                                   */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

static int res_role_va(void *u, const char *role, uint64_t *va)
{
    g1 *g = (g1 *)u;
    int r = role_of_store(g, role);

    if (r < 0)
        return -1;
    *va = rva(g, r);
    return 0;
}

static int res_site_va(void *u, const agx_pp_item *it, const agx_pp_site *s, uint64_t *va)
{
    g1 *g = (g1 *)u;
    const agx_progpack *pp = g->pp;
    uint32_t i;
    int found = -1, count = 0;

    if (g->ov_item >= 0 && it == &pp->items[g->ov_item] && s->offset == 0 && !(s->flags & AGX_PP_SITE_RECORD) && role_of_store(g, s->role) == R_DESC) {
        *va = rva(g, R_DESC) + g->ov_cell;           /* a later launch: its first pair loads the vertex-buffer cell of that launch instead of D0 + 0xa0 */
        return 0;
    }
    if (g->ov_fs_item >= 0 && it == &pp->items[g->ov_fs_item] && !(s->flags & AGX_PP_SITE_RECORD) && (s->flags & AGX_PP_SITE_TARGET)) {
        int r0 = role_of_store(g, s->role);

        if (r0 == R_BIND && g->ov_slot && s->target == 0xb80u) {                 /* a later launch's own D5 slot (self-contained; D.25: its size follows its binding) */
            *va = rva(g, R_BIND) + g->launch[g->ov_slot].slot;
            return 0;
        }
        if (r0 == R_ETAB && g->ov_fs_rec && (s->target >= AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE3_OFF && s->target <= AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE2_OFF)) {     /* the launch's own pixel uniform record (P9HANG round 4: also the 12-word window's second half) */
            *va = rva(g, R_ETAB) + g->ov_fs_rec + (s->target - AGX_PIPE_FS_ETAB_OFF);
            return 0;
        }
    }
    if (g->fs_rec0 && g->fs_rec0 != AGX_PIPE_FS_ETAB_OFF && it->role && !strcmp(it->role, "ESLF") && !(s->flags & AGX_PP_SITE_RECORD) && (s->flags & AGX_PP_SITE_TARGET) &&
        (s->target >= AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE3_OFF && s->target <= AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE2_OFF) && role_of_store(g, s->role) == R_ETAB) {
        *va = rva(g, R_ETAB) + g->fs_rec0 + (s->target - AGX_PIPE_FS_ETAB_OFF);       /* D3D11-PATH D.14: the pass's record was moved behind the pack's ETAB items */
        return 0;
    }
    if (!(s->flags & AGX_PP_SITE_RECORD)) {
        int r = role_of_store(g, s->role);

        if (r < 0 || (s->flags & AGX_PP_SITE_PARAM && r != R_ATTACH && r != R_DESC && r != R_ESLF && r != R_ESLV && r != R_SCISSOR && r != R_BIND && r != R_DBIAS)) {
            g_fail(g, "item %s: a parameter site at +0x%x targets %s, which the builder has no rule for (py build.py:_site_sym 'parameter site into')", it->local, s->offset, s->role);
            return -2;
        }
        return -1;                                   /* the plain rule: base of the role + the pack's target offset */
    }
    /* py build.py:_site_sym, records: the site's target (parameter sites that have one) names the donor record that holds it ... */
    if ((s->flags & AGX_PP_SITE_PARAM) && (s->flags & AGX_PP_SITE_TARGET)) {
        for (i = 0; i < pp->nitems; i++) {
            const agx_pp_item *x = &pp->items[i];

            if (g->esl[i] || g->it_role[i] < 0 || strcmp(x->role, s->role) != 0)
                continue;
            if (x->offset <= s->target && s->target < x->offset + x->donor_length) {   /* the donor's range: a compiled record that grew must not take the next record's targets */
                *va = rva(g, g->it_role[i]) + g->it_off[i] + (s->target - x->offset);
                return 0;
            }
        }
    }
    /* ... else the one record of that name (equal records are separate copies in the capture: refused) */
    for (i = 0; i < pp->nitems; i++)
        if (!g->esl[i] && g->it_role[i] >= 0 && strcmp(pp->items[i].name, s->ref) == 0) {
            found = (int)i;
            count++;
        }
    if (count != 1) {
        g_fail(g, "item %s: pointer to a record item with %d copies and no donor target (py build.py:_site_sym)", it->local, count);
        return -2;
    }
    *va = rva(g, g->it_role[found]) + g->it_off[found] + s->ref_off;
    return 0;
}

/* the generic wrapper: -2 from the callback is an error that agx_pp_place must stop at; it maps -2 to "not used" (-1), so errors are checked through g->err */
static int res_site_va_w(void *u, const agx_pp_item *it, const agx_pp_site *s, uint64_t *va)
{
    g1 *g = (g1 *)u;
    int r = res_site_va(u, it, s, va);

    if (r == 0 && g->site_va) {
        const uint32_t j = (uint32_t)(s - &g->pp->sites[it->first_site]);

        if (j < it->n_sites) {
            g->site_va[j] = *va;
            g->site_set[j] = 1;
        }
    }
    if (r == -2) {
        g->err = 1;
        *va = 0;
        return 0;                                    /* poison value; the build is abandoned by the caller via g->err */
    }
    return r;
}

/* INTEGRATION 016.2 (fmt_fp32): every pixel-side ESL block (the pipeline's fragment block and the pass programs: background, end of tile) loads its program with `18 <b> <class>
 * <addr>` where <b> = the tile bytes per pixel, max(8, colour bytes per pixel of all targets) = the user block's tile_bytes_per_pixel (blobstore corpus 3: 1241 of 1241 single-sample
 * blocks; rgba32f / r_mrt4 0x10, r_mrt4_f16 0x20, every <= 8-byte pass 0x08).  The packs are rgba8 donors (0x08): a 16-byte target kept 8 bytes per pixel of tile memory, so the
 * end-of-tile store wrote only the first 8 bytes (the M5: 33660000 for the clear colour 336699ff).  Only the byte of that instruction shape is written. */
/* the tile bytes per pixel of the pass (user +0x88c, the `18 <b>` byte of the pixel ESL blocks, the pool request): py max(8, colour bytes per pixel of all targets) (Q9, P for one target and
 * for r_mrt4 (16) / r_mrt4_f16 (32)).  CAPTURE-G-GEN 10 (H): several targets whose sum is not a power of two (three rgba8 = 12, five / six = 20 / 24) take the next power of two: the
 * captured values are 8 / 16 / 32 only (agx_user_seen.h word 0x888), Mesa's agx_tilebuffer aligns the per-sample size to 8 (the larger stride only leaves unused tile bytes) */
static uint32_t tile_bpp(const g1 *g)
{
    uint32_t v = g->fmt ? (g->tile_total ? g->tile_total : g->fmt->bpp * (g->ncolor ? g->ncolor : 1u)) : 0u;

    /* G3DEC 2.a (g3_rgba8x6_cs 0x18, g3_f16x8 0x40): the bytes rounded up to a multiple of 8, not a power of two */
    return v < 8 ? 8 : (v + 7u) & ~7u;
}

/* G3FA I4 (AGX_GG_MRT8 + AGX_GG_MRT): a pass of several colour targets of which at least one is Loaded is built from the CLEAR-class pass programs (the uber background 9f58b064 / eot f6d7c9c0, g3_rgba8_l_c and the
 * all-Clear passes carry the per-target action as the masks of the D1 sets), not from the one-target Load pack class.  Returns the Load mask (bit j = target j Loaded), 0 when the pass is not such a pass */
/* PACKS G3 (G4DEC 4, g4_mrt2_d32_ld C): two targets of one Load action and a depth Load are Apple's own 2-target Load programs (89a67f56 / a8ed4026 / ac36a86a), not the uber form with a load mask.
 * Behind AGX_GG_GENGAP with MRT and ZLOAD (the depth Load); one sample; the same size and format */
static int mrt2_allload(const agx_scene *sc)
{

    return sc->num_rt == 2 && sc->depth.present && sc->depth.depth_load == AGX_SCENE_LOAD && sc->rt[0].load_action != AGX_SCENE_CLEAR &&
           sc->rt[1].load_action == sc->rt[0].load_action && sc->rt[0].ms.samples <= 1 && sc->rt[1].ms.samples <= 1 && sc->rt[1].dxgi_format == sc->rt[0].dxgi_format && !sc->rt[0].rtv.on && !sc->rt[1].rtv.on;
}

/* PACKS G3 / R3: the class bit a pass shape adds to the Load pack class (pack_view_class_pp is the pack side): 512 = two Loaded targets + depth Load (g4_mrt2_d32_ld), 1024 = Load into a slice of an
 * array (g5_rtv_slice_load), 2048 = Load into a plane of a 3-D texture (g5_rtv_3d_load); 0 = the plain Load classes.  Behind AGX_GG_GENGAP | MRT | ZLOAD and AGX_GG_RTVIEW */
/* MSAA6 B1 (MSSTORE2, g10_ms4_x3_sar_st C): the 4x pass of three rgba8 targets whose target 0 resolves and targets 1 / 2 are stored only runs Apple's own pass-program unit (pack class 16384).  The
 * scene-side twin of msstore_shape (same conditions, read from the scene: the pack is chosen before the pass state exists) */
/* CSM11 HUDDEPTH: the pipeline tests no depth and no stencil (an explicit depth-stencil state object; the D3D default is depth on) and the class is a plain depth class (no MSAA bits, R11) */
int agx_gen1_hud_depth_off(const agx_scene_pipeline *pi, int cls)
{
    if (!(agx_gg_bits() & AGX_GG_HUDDEPTH) || !(cls & 2) || (cls & (32 | 64 | 128)))
        return 0;
    return pi->state.have_depth && !pi->state.depth_enable && !pi->state.stencil_enable;   /* DepthEnable FALSE: no test and no write whatever the write mask says (the HUD of cascadedshadowmaps11 has enable 0, write mask ALL) */
}

int agx_gen1_x3st_scene(const agx_scene *sc)
{
    if (!sc || !(agx_gg_bits() & AGX_GG_MSSTORE2) || !(agx_gg_bits() & AGX_GG_MSAA) || !(agx_gg_bits() & AGX_GG_MSLATE) || sc->num_rt != 3 || sc->rt[0].ms.samples != 4 || sc->rt[0].load_action != AGX_SCENE_CLEAR)
        return 0;
    if (!sc->rt[0].ms.res_on || sc->rt[1].ms.res_on || sc->rt[2].ms.res_on)
        return 0;
    for (uint32_t i = 0; i < 3; i++)
        if (sc->rt[i].dxgi_format != 28u || sc->rt[i].ms.samples != 4)
            return 0;
    return 1;
}

uint32_t agx_gen1_view_class(const agx_scene *sc)
{
    if (!sc || sc->num_rt == 0 || sc->num_rt > AGX_SCENE_MAX_RT)
        return 0;
    if (mrt2_allload(sc))
        return 512;
    if (sc->num_rt == 1 && sc->rt[0].rtv.on && sc->rt[0].load_action != AGX_SCENE_CLEAR) {
        /* LAYERED4 (LAYERPASS): the slice-load pack (g5_rtv_slice_load) is Apple's program of a pipeline without varyings and has no CF table item, so a pixel program with varyings (the layer varying of a GS pass) cannot be
         * derived onto it.  Under the bit a Load into a slice (or the whole array, whose content the test left at zero) takes the plain Load class with the view-patched read state instead (rtv_patch_r) */
        if (!sc->rt[0].rtv.type3d)
            return 0;
        return sc->rt[0].rtv.type3d ? 2048 : sc->rt[0].rtv.layers > 1 ? 1024 : 0;
    }
    return 0;
}

static uint32_t mixed_load_mask(const agx_scene *sc)
{
    uint32_t j, m = 0;

    if (sc->num_rt < 2 || sc->num_rt > G1_MAX_RT || mrt2_allload(sc))
        return 0;
    for (j = 0; j < sc->num_rt; j++)
        if (sc->rt[j].load_action != AGX_SCENE_CLEAR)
            m |= 1u << j;
    return m;
}

static void tile_bpp_patch(g1 *g, uint32_t idx, uint8_t *buf)
{
    const agx_progpack *pp = g->pp;
    const agx_pp_item *it = &pp->items[idx];
    uint32_t j, v;

    if (!g->fmt || !it->role || strcmp(it->role, "ESLF") || !it->family || strcmp(it->family, "esl"))
        return;
    v = tile_bpp(g);
    for (j = 0; j < it->n_sites; j++) {
        const agx_pp_site *st = &pp->sites[it->first_site + j];

        if (st->form == AGX_PP_FORM_SHDR && st->offset >= 2 && st->offset < it->length && buf[st->offset - 2] == 0x18 &&
            (buf[st->offset - 1] == 0x08 || buf[st->offset - 1] == 0x10 || buf[st->offset - 1] == 0x20))
            buf[st->offset - 1] = (uint8_t)v;
    }
}

/* G7IMPLB1 X1 (AGX_GG_INTRT, removed by GGRETIRE3): the per-format pass-program ESL words of a 32-bit integer target never applied once ALULINK (unconditional now) is on; the table and its patch were dead code (git history before GGRETIRE3). */

/* NV12 N3 (AGX_GG_NV12PLANES): NO pass-program ESL rows for the 8-bit uint targets.  Apple's captured words (g10_rt_r8uint / g10_rt_rg8uint: +0x14 0x0020000a / 0x0020000e, +0x7c 0x2a070818 / 0x2a870818) were
 * written into our block by hand.  RECLASS37 (RE-ANSWER-CLASS37.md): +0x7c / +0x84 are ldshdr ADDRESS bytes (+0x7c = `18 08` of the specLM before it, then bytes 0 / 1 of the ldshdr at +0x7e: VA bits 6..15 of the end-of-tile
 * program record + 0x40; +0x84..+0x87 = VA bits 16..47), the capture's heap address, not a "generation" of the pass program.  Copying them re-pointed the ldshdr to Apple's address, so "the target reads 0" (hardware, nvprobe
 * A1 / A2 / B1 / B2 under the dev lane: +0x14 row alone -> A1 0, +0x7c row alone -> A2 wrong, neither -> all four exact) was the expected result of the +0x7c row, not evidence of an older / newer pass-program generation.
 * The Clear form needs only the integer clear word and the compiler's integer epilogue.  Never patch +0x7c / +0x84 by hand: agx_pp_place writes them and shdr_guard checks them. */


/* MSSTORE (MSAA3, gated by AGX_GG_MSAA + AGX_GG_MSLATE: no bit of its own, the mask is full): the 3-target 4x rgba8 pass whose target 0 resolves and targets 1 / 2 are stored only.  Apple's attachment tail of that pass (raw page, p9diff-checked against our
 * 203 dump): no resolve record (+0x850 / +0x854 / +0xb10 / +0xb14), offset (+0x8a0 / +0x8a4 / +0xb60 / +0xb64) or resolve target state (+0x740.. / +0xa00..) for a store-only target, and +0xb34 = (store mask,
 * resolve mask) = 07 01.  Hardware (hwtry ht1129T111... on package 203, MSAA set + MSLATE): alpha_to_coverage FAIL 6 -> FAIL 3 (targets 0 and 1 resolve right, target 2 still reads 0).
 * NOT done, refuted on hardware: Apple's pass-program ESL words (+0x14 of all five programs, +0x7c / +0x84 / +0x8c: the words that differ between the capture and our donor): with any of them the whole pass
 * stores nothing (all three targets read 0).  RECLASS37 (RE-ANSWER-CLASS37.md): +0x7c / +0x84 are ldshdr address bytes (the capture's heap address of the end-of-tile program, VA bits 6..15 / 16..47), so copying them re-pointed
 * the end-of-tile program to Apple's address: "stores nothing" was the expected result, not a pass-program generation difference (+0x8c: not studied there).  The donor's code and Apple's code are byte-equal; the
 * words that go with Apple's form live in the constant / table blocks (ETAB) the pack places differently. */
static int msstore_shape(const g1 *g)
{
    if (!(agx_gg_bits() & AGX_GG_MSAA) || !(agx_gg_bits() & AGX_GG_MSLATE) || g->ms != 4 || g->ncolor != 3 || g->load || !g->res_j[0] || g->res_j[1] || g->res_j[2])
        return 0;
    for (uint32_t i = 0; i < 3; i++)
        if (g->sc->rt[i].dxgi_format != 28u)
            return 0;
    return 1;
}

/* LOADMX (LOADMX-DECODE.md, AGX_GG_LOADMX): the Load pass's tile programs are specialised per colour format by Apple.  Captures g8_ld_cl_* (./scratch/agxcap-m5-2026-11-29-g8, the Load commit of a
 * target rendered by an earlier command buffer): against the rgba8 donor (g8_ld_cl_rgba8) the background code (USC pass_program.code_2780 + 0x80, 0x79 bytes, ends in 0x0e) differs per channel count /
 * width class, the end-of-tile store code (pass_program.code_8840 + 0x40) in ONE byte (+0x47: 0xe0 rgba8, 0x60 32-bit channels, 0x20 fp16).  Words are Apple's, copied per format; the rgba8 donor
 * bytes are checked first (a pack that is not that donor refuses: no blind patch). */
#include "agxumd_vendor_data.h" /* vendor-compiled byte arrays: not part of the public tree */

static const uint8_t *const loadmx_bg[6] = { loadmx_bg_rgba32, loadmx_bg_rg32, loadmx_bg_r32, loadmx_bg_rgba16f, loadmx_bg_rg16f, loadmx_bg_r16f };
static const uint8_t loadmx_eot47[6] = { 0x60, 0x60, 0x60, 0x20, 0x20, 0x20 };

/* DXGI format -> class: 0 rgba32 (2 3 4), 1 rg32 (16 17 18), 2 r32 (41 42 43), 3 rgba16f (10), 4 rg16f (34), 5 r16f (54); -1 = not captured */
static int loadmx_class(uint32_t f)
{
    if (f >= 2u && f <= 4u)
        return 0;
    if (f >= 16u && f <= 18u)
        return 1;
    if (f >= 41u && f <= 43u)
        return 2;
    return f == 10u ? 3 : f == 34u ? 4 : f == 54u ? 5 : -1;
}

/* NV12 N3 (AGX_GG_NV12PLANES): the Load background code of R8_UINT (0x67 bytes) and R8G8_UINT (0x7b bytes): the donor's first 0x4e bytes + Apple's tail (g10_rt_r8uint d002 iokit-000100b10000-10000 @0xc4c0,
 * g10_rt_rg8uint d002 iokit-0001048f0000-10000 @0xc600); the rest of the donor's 0x79 bytes is zero in Apple's page.  End-of-tile code byte +0x47 = 0xa0 for both */

/* NV12 N3: Apple's end-of-tile code of an 8-bit uint target differs from the rgba8 one in byte +0x47 of the record (0xa0 for R8_UINT and R8G8_UINT, 0xe0 for rgba8): in the Clear form too (g10_rt_r8uint d000 and d002 hold
 * the same page: iokit-000100b10000 @0xc580; g10_rt_rg8uint iokit-0001048f0000 @0xc500).  Our pass program carries the rgba8 record, found by its first 24 bytes wherever the item is */

static void nv12_eot_patch(g1 *g, uint32_t idx, uint8_t *buf)
{
    const agx_pp_item *it = &g->pp->items[idx];
    const uint32_t dxgi = g->sc->rt[0].dxgi_format;

    if ((dxgi != 62u && dxgi != 50u) || g->sc->num_rt != 1 || g->ms || !it->kind || strcmp(it->kind, "pass_program") || !it->local)
        return;
    for (uint32_t o = 0; o + 0x48u <= it->length; o++)
        if (!memcmp(buf + o, nv12_eot_sig, sizeof nv12_eot_sig) && buf[o + 0x47] == 0xe0) {
            buf[o + 0x47] = 0xa0;
        }
}

static int loadmx_patch(g1 *g, uint32_t idx, uint8_t *buf)
{
    const agx_pp_item *it = &g->pp->items[idx];
    int c;

    if (!g->load || g->ms || g->sc->num_rt != 1 || !it->local)
        return 0;
    c = loadmx_class(g->sc->rt[0].dxgi_format);
    if (c < 0 && (g->sc->rt[0].dxgi_format == 62u || g->sc->rt[0].dxgi_format == 50u))
        c = g->sc->rt[0].dxgi_format == 62u ? 6 : 7;
    if (c < 0 && (agx_gg_bits() & AGX_GG_LOADSRGB) && (g->sc->rt[0].dxgi_format == 29u || g->sc->rt[0].dxgi_format == 91u)) {
        /* LOADSRGB (SPRITEFIX, hardware p214w1 vs p214w2NOALPHA, directxtk tk_spritefonttest_img): a Load pass over an sRGB target stored the SAMPLED (decoded, linear) texel with the rgba8 colour pack, so
         * every loaded tile came back darker: cornflower (100,149,237) as (33,77,216) in the tiles of the second pass ALPHASPLIT makes.  The history form's Load program has the sRGB variant of the same two
         * packflt instructions (hist_ld_srgb: flag bytes 0x81,0x40 -> 0x41,0x00 and 0xc1,0x00); the same 24 bytes sit at +0x52 of this background code (loadmx_bg_rgba8) */
        if (!strcmp(it->local, "pass_program.code_2780")) {
            if (it->length < 0x80u + 0x79u || memcmp(buf + 0x80, loadmx_bg_rgba8, 0x50) != 0 || memcmp(buf + 0x80 + 0x52, loadmx_bg_rgba8 + 0x52, 24) != 0)
                return g_fail(g, "LOADSRGB: the Load background code is not the rgba8 donor at +0x80 of %s: no sRGB variant", it->local);
            buf[0x80 + 0x52 + 10] = 0x41; buf[0x80 + 0x52 + 11] = 0x00;
            buf[0x80 + 0x52 + 22] = 0xc1; buf[0x80 + 0x52 + 23] = 0x00;
        }
        return 0;
    }
    if (c < 0)
        return 0;
    if (c >= 6) {
        const uint8_t *tail = c == 6 ? loadmx_tail_r8u : loadmx_tail_rg8u;
        const uint32_t tl = c == 6 ? sizeof loadmx_tail_r8u : sizeof loadmx_tail_rg8u;

        if (!strcmp(it->local, "pass_program.code_2780")) {
            if (it->length < 0x80u + 0x4eu + tl || memcmp(buf + 0x80, loadmx_bg_rgba8, 0x4e) != 0)
                return g_fail(g, "NV12PLANES: the Load background code is not the rgba8 donor at +0x80 of %s: no format variant", it->local);
            memset(buf + 0x80 + 0x4e, 0, 0x79 - 0x4e);
            memcpy(buf + 0x80 + 0x4e, tail, tl);
        } else if (!strcmp(it->local, "pass_program.code_8840")) {
            if (it->length < 0x40u + 0x48u || (buf[0x40 + 0x47] != 0xe0 && buf[0x40 + 0x47] != 0xa0))
                return g_fail(g, "NV12PLANES: the Load end-of-tile code is not the rgba8 donor at +0x40 of %s: no format variant", it->local);
            buf[0x40 + 0x47] = 0xa0;
        }
        return 0;
    }
    if (!strcmp(it->local, "pass_program.code_2780")) {
        if (it->length < 0x80u + 0x79u || memcmp(buf + 0x80, loadmx_bg_rgba8, 0x50) != 0)
            return g_fail(g, "LOADMX: the Load background code is not the rgba8 donor at +0x80 of %s: no format variant", it->local);
        memcpy(buf + 0x80, loadmx_bg[c], 0x79);
    } else if (!strcmp(it->local, "pass_program.code_8840")) {
        if (it->length < 0x40u + 0x48u || buf[0x40 + 0x47] != 0xe0)
            return g_fail(g, "LOADMX: the Load end-of-tile code is not the rgba8 donor at +0x40 of %s: no format variant", it->local);
        buf[0x40 + 0x47] = loadmx_eot47[c];
    }
    return 0;
}

static int place_item(g1 *g, uint32_t idx, uint8_t *buf, size_t cap)
{
    agx_pp_resolver rs;
    char w[300];

    memset(&rs, 0, sizeof rs);
    rs.user = g;
    rs.role_va = res_role_va;
    rs.site_va = res_site_va_w;
    g->err = 0;
    if (agx_pp_place(g->pp, idx, &rs, buf, cap, w, sizeof w) != 0)
        return g_fail(g, "%s", w);
    if (g->err)
        return -1;                                   /* g->why was set by the resolver */
    tile_bpp_patch(g, idx, buf);
    nv12_eot_patch(g, idx, buf);
    return loadmx_patch(g, idx, buf);
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* the pass stream                                                                                                                                    */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

/* The control stream is one contiguous buffer, grown as the draws need it (P-3: many_draws_10k is ~1 MiB).  No stream-link record is used: the corpus has no stream longer than 90 words and no link block
 * (agx3corpus inventory, rb_* / g_* decoded: 14-27 blocks), so the form of a link on the M5 is not captured; the stream pool is sized for the whole stream instead (grow_pools). */
typedef struct stream {
    uint8_t *buf;
    uint32_t n, cap;
} stream;

static int st_put(g1 *g, stream *s, const uint32_t *w, size_t nwords)
{
    if (s->n + 4 * nwords > s->cap) {
        size_t ncap = s->cap ? s->cap : 0x1000u;
        uint8_t *nb;

        while (s->n + 4 * nwords > ncap)
            ncap *= 2;
        if (ncap > 0x10000000u)
            return g_fail(g, "control stream longer than %u bytes", 0x10000000u);
        nb = (uint8_t *)realloc(s->buf, ncap);
        if (!nb)
            return g_fail(g, "out of memory growing the control stream to %zu bytes", ncap);
        s->buf = nb;
        s->cap = (uint32_t)ncap;
    }
    pack_words_to(s->buf + s->n, w, nwords);
    s->n += (uint32_t)(4 * nwords);
    return 0;
}

typedef struct va0rec { uint32_t off, len; uint8_t b[64]; } va0rec;
#define VA0_HAS(x, p) ((int)((x)->va0_mask[(p) >> 5] >> ((p) & 31u) & 1u))
#define VA0_SET(x, p) ((x)->va0_mask[(p) >> 5] |= 1u << ((p) & 31u))

/* PERF.md section 8 (GenFast bit 1): the records of one later launch group, kept to emit the next group of the same shape without packing them again (byte for byte the same words) */
#define G1_TPL_PPP 8u
typedef struct g1_tpl {
    int valid;
    uint32_t pack, prev_pipe, pipe, scissor, outputs;
    uint32_t object;         /* LINES.md: the draw's object type (FR / FR2 depend on the primitive class) */
    uint32_t vdm[1 + AGX3_VDM_VERTEX_SHADER_LENGTH / 4];   /* state header + vertex shader words, shader field (word 3 bits 0..27) cleared */
    uint32_t nppp;
    struct { uint32_t w[16], bytes, fixed_off; int where, fs; const char *name; } ppp[G1_TPL_PPP];
} g1_tpl;

typedef struct sg {      /* stream generation state */
    stream st;
    va0rec va0[G1_MAX_PACKS];
    uint32_t nva0;
    uint32_t va0_mask[(G1_MAX_PACKS + 31) / 32];   /* bit j: the VA-0 entry of pack j was written (launch groups of the same pack re-use it); D.24: one per pack of the pass */
    g1_tpl *rec;             /* GenFast bit 1: the template being recorded by ppp(), NULL none */
    int rec_bad;             /* a record did not fit the template: it is not kept */
    g1_tpl tpl;              /* the last kept template */
} sg;

/* one PPP block: the record into its pool (state: STATE bump; va0: a slot of the VA-0 table; ctxsw: the fixed viewport slot; drawrec: DRAWREC bump) and the pair into the stream
 * (py build.py:_stream ppp()).  where: 0 state, 1 va0 (fixed_off), 2 ctxsw (0x1e80), 3 drawrec, 4 va0 pair only */
static int ppp(g1 *g, sg *x, const uint32_t *rec, uint32_t rec_bytes, int where, uint32_t fixed_off, const char *name)
{
    struct agx3_ppp_pair pair;
    uint32_t w[2], o = 0, role;
    uint8_t b[256];

    if (where == 0) {
        if (reserve(g, R_STATE, rec_bytes, 1, &o, name))
            return -1;
        role = R_STATE;
    } else if (where == 1 || where == 4) {
        o = fixed_off;                              /* py: C entry of pipeline 0 in the VA-0 table; the bytes belong to the table region */
        role = R_VA0;
        if (where == 1) {                           /* 4: the pair of a later launch of the same pipeline (r2_t_2pso_aba launch 2 reuses the entry of launch 0), no new record */
            if (x->nva0 >= G1_MAX_PACKS)
                return g_fail(g, "too many VA-0 records");
            x->va0[x->nva0].off = o;
            x->va0[x->nva0].len = rec_bytes;
            pack_words_to(x->va0[x->nva0].b, rec, rec_bytes / 4);
            x->nva0++;
        }
    } else if (where == 2) {
        o = 0x1e80;                                 /* py: C fixed offset in the context-switch pool */
        if (fixed(g, R_CTXSW, o, rec_bytes, name))
            return -1;
        role = R_CTXSW;
    } else {
        if (reserve(g, R_DRAWREC, rec_bytes, 1, &o, name))
            return -1;
        role = R_DRAWREC;
    }
    if (x->rec) {   /* PERF.md section 8: note the record for the launch-group template */
        if (x->rec->nppp >= G1_TPL_PPP || rec_bytes > sizeof x->rec->ppp[0].w || (rec_bytes & 3u)) {
            x->rec_bad = 1;
        } else {
            uint32_t q = x->rec->nppp++;

            memcpy(x->rec->ppp[q].w, rec, rec_bytes);
            x->rec->ppp[q].bytes = rec_bytes;
            x->rec->ppp[q].where = where;
            x->rec->ppp[q].fixed_off = fixed_off;
            x->rec->ppp[q].name = name;
            x->rec->ppp[q].fs = 0;
        }
    }
    if (where != 1) {
        pack_words_to(b, rec, rec_bytes / 4);
        if (put(g, (int)role, o, b, rec_bytes, name))
            return -1;
    }
    memset(&pair, 0, sizeof pair);
    pair.size_words = rec_bytes / 4;
    pair.record = rva(g, (int)role) + o;
    agx3_ppp_pair_pack(w, &pair);
    return st_put(g, &x->st, w, 2);
}

/* GG4SPEC S0: the scissor rectangle narrows a draw only when the draw's pipeline has ScissorEnable (D3D11: a recorded RSSetScissorRects does nothing with ScissorEnable FALSE; the runtime default state has it FALSE).
 * Returns 1 and the rectangle when it applies.  A pipeline-less draw (cannot reach here) has no scissor. */
static int eff_scissor(const g1 *g, const agx_scene_draw *d, agx_scene_rect *out)
{
    if (!d->has_scissor || d->pipeline >= AGX_SCENE_MAX_PIPES || !g->sc->pipes[d->pipeline].state.scissor_enable)
        return 0;
    if (out)
        *out = d->scissor;
    return 1;
}

/* py rules.py:clip_rect (P) with one viewport; the scissor (an optional rectangle) narrows it */
static void clip_rect(const g1 *g, const agx_scene_draw *d, int32_t r[4])
{
    agx_scene_rect scr;

    const agx_scene_viewport *v = &d->viewport;
    int64_t x0 = (int64_t)(double)v->x, y0 = (int64_t)(double)v->y, x1 = (int64_t)((double)v->x + (double)v->w), y1 = (int64_t)((double)v->y + (double)v->h);

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int64_t)g->width) x1 = g->width;
    if (y1 > (int64_t)g->height) y1 = g->height;
    if (eff_scissor(g, d, &scr)) {
        const agx_scene_rect *s = &scr;
        int64_t sx = s->left, sy = s->top, sw = (int64_t)s->right - s->left, sh = (int64_t)s->bottom - s->top;

        if (sx > x0) x0 = sx;
        if (sy > y0) y0 = sy;
        if (sx + sw < x1) x1 = sx + sw;
        if (sy + sh < y1) y1 = sy + sh;
    }
    r[0] = (int32_t)x0; r[1] = (int32_t)y0; r[2] = (int32_t)x1; r[3] = (int32_t)y1;
}

static void viewport_record(const agx_scene_viewport *v, const int32_t clip[4], struct agx3_ppp_viewport *vpr, float zbias);


/* GSPOINT (POINTS): the pipeline's vertex program exports the point size (agx_pp_pipe.vc_psize) */
static int pipe_psize(const g1 *g, uint32_t pipeline)
{
    return pipeline < AGX_SCENE_MAX_PIPES && g->pipe_pack[pipeline] < G1_MAX_PACKS && g->pps[g->pipe_pack[pipeline]] && g->pps[g->pipe_pack[pipeline]]->pipes[0].vc_psize;
}

/* GEO4 (VPARRAY): a draw of a pipeline whose vertex program exports the hardware viewport select (agx_pp_pipe.vs_vpslot) takes a viewport array (PppViewportArray2) and a scissor entry pair */
static int draw_vp(const g1 *g, uint32_t i)
{
    const agx_scene_draw *d = &g->sc->draws[i];

    return d->pipeline < AGX_SCENE_MAX_PIPES && g->pipe_pack[d->pipeline] < G1_MAX_PACKS && g->pps[g->pipe_pack[d->pipeline]] && g->pps[g->pipe_pack[d->pipeline]]->pipes[0].vs_vpslot;
}

static const agx_scene_viewport *vp_k(const agx_scene_draw *d, uint32_t k) { return k == 0 ? &d->viewport : &d->vp[k]; }

/* the region of viewport v on the target (no scissor): {min_x, min_y, max_x, max_y} */
static void vp_clip(const g1 *g, const agx_scene_viewport *v, int32_t r[4])
{
    int64_t x0 = (int64_t)(double)v->x, y0 = (int64_t)(double)v->y, x1 = (int64_t)((double)v->x + (double)v->w), y1 = (int64_t)((double)v->y + (double)v->h);

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int64_t)g->width) x1 = g->width;
    if (y1 > (int64_t)g->height) y1 = g->height;
    r[0] = (int32_t)x0; r[1] = (int32_t)y0; r[2] = (int32_t)x1; r[3] = (int32_t)y1;
}

/* GEO4: the two scissor entries of a viewport-array draw (g10_vp_psread / scis_one / scis_two, GEO4-DECODE.md 2.4), {min_x, min_y, max_x, max_y} each.  Entry k per axis: min = max(rect_k.min, vp_k.min), max = max(min, min(rect_k.max, vp_k.max)),
 * rect_k = the whole target without ScissorEnable, the bound rectangle k with it, EMPTY (0 0 0 0: D3D11 clears the unset rectangle slots) when k >= the bound count; a viewport slot >= the bound count is EMPTY too (SetViewports clears the rest).
 * scis_one: rect[1] unset gives entry words 0x00100010 0x00000000 (min = max = the viewport's min), hardware proof: Metal draws nothing there */
static void vp_scis_pair(const g1 *g, const agx_scene_draw *d, int32_t ent[2][4])
{
    const int sen = d->pipeline < AGX_SCENE_MAX_PIPES && g->sc->pipes[d->pipeline].state.scissor_enable;
    uint32_t k, a;

    for (k = 0; k < 2; k++) {
        int32_t v[4], r[4];

        if (k >= d->nvp) {
            memset(ent[k], 0, 4 * sizeof ent[k][0]);
            continue;
        }
        vp_clip(g, vp_k(d, k), v);
        if (!sen) {
            r[0] = 0; r[1] = 0; r[2] = (int32_t)g->width; r[3] = (int32_t)g->height;
        } else if (k < d->nsc) {
            const agx_scene_rect *q = k == 0 ? &d->scissor : &d->sc[k];

            r[0] = (int32_t)q->left; r[1] = (int32_t)q->top; r[2] = (int32_t)q->right; r[3] = (int32_t)q->bottom;
        } else {
            r[0] = r[1] = r[2] = r[3] = 0;
        }
        for (a = 0; a < 2; a++) {
            int32_t mn = r[a] > v[a] ? r[a] : v[a], hi = r[a + 2] < v[a + 2] ? r[a + 2] : v[a + 2];

            ent[k][a] = mn;
            ent[k][a + 2] = hi > mn ? hi : mn;
        }
    }
}

/* the PppViewportArray2 record of a draw (GEO4): viewports 0 and 1 (a slot >= the bound count repeats slot 0: its scissor entry is empty), each with its own region clip; g10_vp_psread: TwoViewports, region clips enabled */
static void viewport_array_record(const g1 *g, const agx_scene_draw *d, float zbias, struct agx3_ppp_viewport_array2 *va)
{
    uint32_t k;

    agx3_rule_default_ppp_viewport_array2(va);
    for (k = 0; k < 2; k++) {
        struct agx3_ppp_viewport t;
        int32_t c[4];
        const agx_scene_viewport *v = vp_k(d, k < d->nvp ? k : 0);

        vp_clip(g, v, c);
        if (c[2] <= c[0]) c[2] = c[0] + 1;
        if (c[3] <= c[1]) c[3] = c[1] + 1;
        viewport_record(v, c, &t, zbias);
        va->region_clip[k] = t.region_clip;
        va->viewport[k] = t.viewport;
    }
}

/* py rules.py:tile_aligned (H) */
static int tile_aligned(const g1 *g, const int32_t c[4])
{
    const int32_t lim[4] = { 0, 0, (int32_t)g->width, (int32_t)g->height };

    for (int i = 0; i < 4; i++)
        if (c[i] % 32 != 0 && c[i] != lim[i])
            return 0;
    return 1;
}

/* S1-W1 D24BIAS (Wine test_depth_bias, Format D24_UNORM_S8_UINT): the plane is a D32F plane, whose hardware bias entry scales the constant by the float unit 2^(e - 23) of the depth's own exponent, while
 * D3D's D24 unit is the flat 2^-24 (observed: the shift is bias * 2 z, 0.25x at z 0.125, 1x at z 0.5, 2x at z 1.0).  A constant-only bias (no slope term) of a D24 pass is therefore added to the window depth
 * through the viewport's translate_z (flat), clamped by DepthBiasClamp; a slope term stays in the hardware entry.  Returns 1 and the window-depth offset when the draw's bias is handled that way */
static int d24_zbias(const agx_scene *sc, const agx_scene_draw *d, float *zb)
{
    const agx_pso_state *st;
    double b;

    *zb = 0.0f;
    if (!sc->depth.present || sc->depth.dxgi_format != 45u || d->pipeline == 0xffffffffu)
        return 0;
    st = &sc->pipes[d->pipeline].state;
    if (!st->have_raster || st->depth_bias == 0)
        return 0;
    b = (double)st->depth_bias / 16777216.0;
    if (st->depth_bias_clamp > 0.0f && b > (double)st->depth_bias_clamp)
        b = (double)st->depth_bias_clamp;
    else if (st->depth_bias_clamp < 0.0f && b < (double)st->depth_bias_clamp)
        b = (double)st->depth_bias_clamp;
    *zb = (float)b;
    return 1;
}

/* GG4SPEC P.1 / R.2: the clip rectangle and depth-bias entry of every draw.  Identical entries share one (linear search).  With the bits clear every draw of a pass has draw 0's clip (plan() checked it) and
 * no bias, so the arrays are 183's: entry 0 + one clip entry when draw 0's clip is not tile aligned.  The empty-clip refusal names the draw (LISTDRAW then drops it, as GG4SPEC P.1 asks of the front) */
static int g4_plan(g1 *g)
{
    const agx_scene *sc = g->sc;
    uint32_t i, k;

    g->nsce = g->ndbe = 0;
    for (i = 0; i < sc->ndraws; i++) {
        const agx_scene_draw *d = &sc->draws[i];
        const agx_pso_state *st = &sc->pipes[d->pipeline].state;
        float zbk;
        int32_t clip[4];

        g->draw_sce[i] = 0;
        if (draw_vp(g, i)) {      /* GEO4 VPARRAY: two adjacent scissor entries (viewport 0 / 1), the draw's IPF points at the first (the hardware adds 16 * the viewport index) */
            int32_t pr[2][4];
            const float zr0[2] = { 0.0f, 1.0f };

            if (d->nvp < 1)
                return g_fail_draw(g, i, "draw %u: no viewport bound (a viewport-array draw needs RSSetViewports)", i);
            vp_scis_pair(g, d, pr);
            for (k = 0; k + 1 < g->nsce; k++)
                if (!memcmp(g->sce[k], pr[0], sizeof pr[0]) && !memcmp(g->sce[k + 1], pr[1], sizeof pr[1]) && !memcmp(g->sce_z[k], zr0, sizeof zr0) && !memcmp(g->sce_z[k + 1], zr0, sizeof zr0))
                    break;
            if (k + 1 >= g->nsce) {
                if (g->nsce + 2 > G1_MAX_SCE)
                    return g_fail_draw(g, i, "draw %u: more than %u distinct scissor rectangles in one pass", i, G1_MAX_SCE);
                k = g->nsce;
                memcpy(g->sce[k], pr[0], sizeof pr[0]); memcpy(g->sce[k + 1], pr[1], sizeof pr[1]);
                memcpy(g->sce_z[k], zr0, sizeof zr0); memcpy(g->sce_z[k + 1], zr0, sizeof zr0);
                g->nsce += 2;
            }
            g->draw_sce[i] = (uint16_t)(k + 1u);
        } else {
        clip_rect(g, d, clip);
        if (clip[2] <= clip[0] || clip[3] <= clip[1]) {
            if (i == 0)
                return g_fail_empty_clip(g);
            return g_fail_draw(g, i, "draw %u: empty clip rectangle", i);
        }
        /* ZVALCLAMP (ZVAL-DECODE.md 8, C g8_depthclip_clamp vs g8_depthclip_clip): Metal depthClipMode Clamp (D3D DepthClipEnable FALSE) adds a scissor entry holding the viewport's sorted z range (min_z / max_z), with the
         * fragment-control scissor bit and the per-draw scissor_valid / entry address; the rectangle is the clip rectangle, also when it is tile aligned */
        float zr[2] = { 0.0f, 1.0f };
        const int zclamp = st->have_raster && !st->depth_clip_enable;

        if (zclamp) {
            zr[0] = d->viewport.zmin < d->viewport.zmax ? d->viewport.zmin : d->viewport.zmax;
            zr[1] = d->viewport.zmin < d->viewport.zmax ? d->viewport.zmax : d->viewport.zmin;
        }
        if (zclamp || !tile_aligned(g, clip)) {
            for (k = 0; k < g->nsce; k++)
                if (!memcmp(g->sce[k], clip, sizeof clip) && !memcmp(g->sce_z[k], zr, sizeof zr))
                    break;
            if (k == g->nsce) {
                if (k == G1_MAX_SCE)
                    return g_fail_draw(g, i, "draw %u: more than %u distinct scissor rectangles in one pass", i, G1_MAX_SCE);
                memcpy(g->sce[k], clip, sizeof clip);
                memcpy(g->sce_z[k], zr, sizeof zr);
                g->nsce++;
            }
            g->draw_sce[i] = (uint16_t)(k + 1u);
        }
        }
        g->draw_dbe[i] = 0;
        const int zbm = d24_zbias(g->sc, &g->sc->draws[i], &zbk);      /* D24BIAS: the constant part moved to the viewport (the slope part, if any, stays in the entry) */

        if (st->have_raster && (st->depth_bias != 0 || st->slope_scaled_depth_bias != 0.0f) && !(zbm && st->slope_scaled_depth_bias == 0.0f)) {
            const float e[3] = { zbm ? 0.0f : (float)st->depth_bias, st->slope_scaled_depth_bias, st->depth_bias_clamp };   /* R.2: copied unscaled, as Apple copies Metal's setDepthBias */

            for (k = 0; k < g->ndbe; k++)
                if (!memcmp(g->dbe[k], e, sizeof e))
                    break;
            if (k == g->ndbe) {
                if (k == G1_MAX_DBE)
                    return g_fail_draw(g, i, "draw %u: more than %u distinct depth biases in one pass", i, G1_MAX_DBE);
                memcpy(g->dbe[k], e, sizeof e);
                g->ndbe++;
            }
            g->draw_dbe[i] = (uint16_t)(k + 1u);
        }
    }
    return 0;
}

/* py rules.stencil_active: a face with a compare other than Always or an op other than Keep (D3D12: only with StencilEnable) */
static int stencil_active(const agx_pso_state *st)
{
    const struct agx_stencil_face *f[2] = { &st->stencil_front, &st->stencil_back };

    if (!st->stencil_enable)
        return 0;
    for (int k = 0; k < 2; k++)
        if (f[k]->func != 8 || f[k]->fail_op != 1 || f[k]->depth_fail_op != 1 || f[k]->pass_op != 1)
            return 1;
    return 0;
}

/* py rules.stencil_face: D3D12DDI_STENCIL_OP 1..8 = agx3_stencil_op 0..7 (KEEP ZERO REPLACE INCR_SAT DECR_SAT INVERT INCR DECR = Keep Zero Replace IncrClamp DecrClamp Invert IncrWrap DecrWrap) */
static void stencil_face(const struct agx_stencil_face *f, uint32_t rmask, uint32_t wmask, struct agx3_stencil_face *o)
{
    static const enum agx3_z_func map[9] = { 0, AGX3_Z_FUNC_NEVER, AGX3_Z_FUNC_LESS, AGX3_Z_FUNC_EQUAL, AGX3_Z_FUNC_LESS_EQUAL, AGX3_Z_FUNC_GREATER, AGX3_Z_FUNC_NOT_EQUAL,
                                             AGX3_Z_FUNC_GREATER_EQUAL, AGX3_Z_FUNC_ALWAYS };

    o->write_mask = wmask & 0xffu;
    o->read_mask = rmask & 0xffu;
    o->depth_pass_op = (enum agx3_stencil_op)(f->pass_op - 1);
    o->depth_fail_op = (enum agx3_stencil_op)(f->depth_fail_op - 1);
    o->stencil_fail_op = (enum agx3_stencil_op)(f->fail_op - 1);
    o->compare = map[f->func];
}

/* LINES.md: the primitive class of a draw (py rules.PRIMITIVE_ENUM / OBJECT_TYPE / is_triangle_class / draw_primitives; rule primitive_class, H: r_tri against r_points / r_lines /
 * r_lstrip / r_tstrip; tests/test_build_m3.py builds those captures from the rules) */
static int topo_is_triangle(uint32_t t) { return t == AGX_TOPO_TRIANGLELIST || t == AGX_TOPO_TRIANGLESTRIP; }
static int topo_is_strip(uint32_t t) { return t == AGX_TOPO_TRIANGLESTRIP || t == AGX_TOPO_LINESTRIP; }
static enum agx3_primitive topo_primitive(uint32_t t)
{
    switch (t) {
    case AGX_TOPO_TRIANGLESTRIP: return AGX3_PRIMITIVE_TRIANGLE_STRIP;
    case AGX_TOPO_LINELIST: return AGX3_PRIMITIVE_LINES;
    case AGX_TOPO_LINESTRIP: return AGX3_PRIMITIVE_LINE_STRIP;
    case AGX_TOPO_POINTLIST: return AGX3_PRIMITIVE_POINTS;
    default: return AGX3_PRIMITIVE_TRIANGLES;
    }
}
static enum agx3_object_type topo_object(uint32_t t)
{
    return t == AGX_TOPO_POINTLIST ? AGX3_OBJECT_TYPE_POINT_SPRITE : (t == AGX_TOPO_LINELIST || t == AGX_TOPO_LINESTRIP) ? AGX3_OBJECT_TYPE_LINE : AGX3_OBJECT_TYPE_TRIANGLE;
}
/* py rules.primitives: triangles n / 3, triangle strip n - 2, lines n / 2, line strip n - 1, points n (never below 0; instances not multiplied) */
static uint64_t topo_primitives(uint32_t t, uint32_t n)
{
    switch (t) {
    case AGX_TOPO_TRIANGLESTRIP: return n >= 2 ? n - 2u : 0u;
    case AGX_TOPO_LINELIST: return n / 2u;
    case AGX_TOPO_LINESTRIP: return n >= 1 ? n - 1u : 0u;
    case AGX_TOPO_POINTLIST: return n;
    default: return n / 3u;
    }
}
const char *agx_gen1_topology_name(uint32_t t)
{
    static const char *const nm[] = { "undefined", "triangle list", "triangle strip", "line list", "line strip", "point list" };
    return t < sizeof nm / sizeof nm[0] ? nm[t] : "unknown";
}

/* py rules.py:fragment_record + fragment_record2 for one draw (H / P) */
static void fragment_records(const g1 *g, uint32_t pipe_idx, int scissor_needed, struct agx3_ppp_fr *fr, struct agx3_ppp_fr2 *fr2)
{
    const agx_pso_state *st = &g->sc->pipes[pipe_idx].state;
    const agx_progpack *fp = g->pps[g->pipe_pack[pipe_idx < AGX_SCENE_MAX_PIPES ? pipe_idx : 0]];   /* D.24: the pipeline's own pack (write mask, pass type, discard / depth frame) */
    const int has_st = g->has_stencil && stencil_active(st);
    int depth = g->has_depth;
    int write = depth && st->depth_enable && st->depth_write;
    enum agx3_z_func zf = AGX3_Z_FUNC_ALWAYS;

    if (depth && st->depth_enable) {
        static const enum agx3_z_func map[9] = { 0, AGX3_Z_FUNC_NEVER, AGX3_Z_FUNC_LESS, AGX3_Z_FUNC_EQUAL, AGX3_Z_FUNC_LESS_EQUAL, AGX3_Z_FUNC_GREATER, AGX3_Z_FUNC_NOT_EQUAL,
                                                 AGX3_Z_FUNC_GREATER_EQUAL, AGX3_Z_FUNC_ALWAYS };

        zf = map[st->depth_func];                    /* py COMPARE_TO_ZFUNC; the numbers of D3D12DDI_COMPARISON_FUNC are 1..8 (checked by the caller) */
    }
    agx3_rule_default_ppp_fr(fr);
    /* py rules.py:fragment_record (H): without depth / stencil attachment the driver programs depth Always / no write and stencil test ON whatever the state says (184 of 184);
     * with a depth-only attachment the depth function and write come from the state and the stencil test is off (r2_t_depth0 against r2_t0) */
    const uint32_t topo = g->sc->draws[g->cur_draw].topology;
    const int wire = st->have_raster && st->fill_mode == 2 && topo_is_triangle(topo);   /* GG4SPEC R.3: FillMode WIREFRAME of a triangle draw */
    fr->fragment_control.disable_tri_merging = !topo_is_triangle(topo) || wire;     /* py fragment_record: (not triangle class) or wire */
    fr->fragment_control.stencil_test_enable = !depth || has_st;
    fr->fragment_control.depth_bias_enable = st->have_raster && (st->depth_bias != 0 || st->slope_scaled_depth_bias != 0.0f);   /* GG4SPEC R.2 */
    fr->fragment_control.scissor_enable = scissor_needed != 0;
    if (g->sc->vis_va && g->sc->draws[g->cur_draw].vis) {       /* GG4U2 Q.2 (C #1316, #1689): counting = FragmentControl visibility mode 2, the slot index of the OcclusionWord is relative to D0 +0x0 (the pass's slot: 0) */
        fr->fragment_control.visibility_mode = AGX3_VISIBILITY_MODE_COUNTING;
        fr->occlusion.query_index = g->sc->draws[g->cur_draw].vis_slot & 0x7fffu;      /* G7IMPLA2 (G7DECA 6, g7_q_occl_slots C): the draw's own slot; 15 bits at bit 17 */
    }
    fr->front_stencil.compare = AGX3_Z_FUNC_ALWAYS;
    fr->back_stencil.compare = AGX3_Z_FUNC_ALWAYS;
    fr->front_face.polygon_mode = fr->back_face.polygon_mode = wire ? AGX3_POLYGON_MODE_LINE : AGX3_POLYGON_MODE_FILL;
    fr->front_face.depth_write_disable = fr->back_face.depth_write_disable = depth ? !write : 1;
    fr->front_face.depth_function = fr->back_face.depth_function = depth ? zf : AGX3_Z_FUNC_ALWAYS;
    fr->front_face.stencil_ref = fr->back_face.stencil_ref = 0;
    if (has_st) {
        /* py rules.fragment_record with a stencil attachment and an active test (P: r_st_invert, r_st_inc_eq, r_st_repl_ne, r_st_twosided; r3_st_*_store): two-sided always (also for equal faces),
         * the reference of the draw in both faces, each face's compare / ops with the pipeline's masks */
        fr->fragment_control.two_sided_stencil = 1;
        fr->front_face.stencil_ref = fr->back_face.stencil_ref = g->sc->draws[g->cur_draw].stencil_ref & 0xffu;
        stencil_face(&st->stencil_front, st->stencil_read_mask, st->stencil_write_mask, &fr->front_stencil);
        stencil_face(&st->stencil_back, st->stencil_read_mask, st->stencil_write_mask, &fr->back_stencil);
    }
    /* py rules.py:fragment_record2 (P): colour mask of RT0 from the write mask (rgba = 15), written-extension 0x1fff for a non-zero mask, pass type Opaque, flag_26 false for
     * opaque triangles, object type Triangle */
    agx3_rule_default_ppp_fr2(fr2);
    /* BLEND.md (P: r_bl_mask 9 = r + a, 0x1fff stays).  P9HANG round 20: the field takes Metal's channel order (MTLColorWriteMask red 8, green 4, blue 2, alpha 1), D3D's write mask is
     * r 1, g 2, b 4, a 8: the four bits are reversed (agx_gen1_hw_colour_mask).  The only captured masks (15, 9) are the same in both orders; the maintainer's DM3 photos of 168 (every affected element lost
     * its red channel, an RGB-only D3D mask 0x7 written as Metal g + b + a) are the evidence for the order (I) */
    fr2->colour_mask.rt0_mask = agx_gen1_hw_colour_mask(fp->fs_write_mask ? fp->fs_write_mask & 15u : 15u);
    fr2->colour_mask.rt0_written_ext = 0x1fff;
    if (fp->fs_rt0_unwritten) {      /* MSAADEC203 (MSWM0): target 0 is bound but the program writes none of it: Apple's pipeline has write mask 0 for it (oracle wm0_s1 / wm0_s4; rules.py nocol: mask 0 -> written ext 0) */
        fr2->colour_mask.rt0_mask = 0;
        fr2->colour_mask.rt0_written_ext = 0;
    }
    if (fp->fs_rt_cmask && !fp->fs_rt0_unwritten) {      /* MRT4U (CLIPMAT): bound targets the program leaves unwritten clear their tile slots (g13_mrt4_unwritten3 0x3f, g13_mrt3_gap1 0x1fffd) */
        fr2->colour_mask.rt0_mask = fp->fs_rt_cmask & 0xfu;
        fr2->colour_mask.rt0_written_ext = fp->fs_rt_cmask >> 4;
    }
    if (g->nocol) {    /* rule nocolour_attach (py rules.fragment_record2): no colour target: colour mask 0, no tag writes */
        fr2->colour_mask.rt0_mask = 0;
        fr2->colour_mask.rt0_written_ext = 0;
        fr2->fragment_control.tag_write_disable = !g->noatt;      /* CAPIMPL3 P2 (g4_psuav_noatt C: FR2 44000200): a pass without attachments leaves it 0 */
    }
    fr2->fragment_control.pass_type = fp->fs_blend_tile ? AGX3_PASS_TYPE_TRANSLUCENT : AGX3_PASS_TYPE_OPAQUE;      /* BLEND.md (P: every r_bl_* family with a tile read: 0x20000200) */
    fr2->fragment_control.flag_26 = 0;
    if (fp->fs_discard || fp->fs_depth_out) {      /* INTEGRATION 016.3 (P: g_c_discard, g_c_discard_vary against g_c_fsbytes, g_r_flat: the only stream difference); depth out: hardware fact */
        fr2->fragment_control.pass_type = AGX3_PASS_TYPE_PUNCH_THROUGH;
        fr2->fragment_control.flag_26 = 1;
    }
    if ((fp->fs_psuav & 2u)) {      /* CAPIMPL P1 (g4_psuav_store_e C): Apple's early-test side-effect frame is pass type 3, flag_26 0, conservative depth 3 (the default) */
        fr2->fragment_control.pass_type = (enum agx3_pass_type)AGX_GEN1_PASS_TYPE_EARLY_SIDE;
        fr2->fragment_control.flag_26 = 0;
    }
    if (fp->fs_depth_out)      /* CAPTURE-G-COMPILER 19 (P: r_depth_out against r_dep_d32, hardware fact; hardware replay b2-23 PASS): conservative depth 0 in both faces */
        fr2->front_face.conservative_depth = fr2->back_face.conservative_depth = 0;
    fr2->front_face.polygon_mode_2 = fr2->back_face.polygon_mode_2 = wire;
    fr2->front_face.object_type = fr2->back_face.object_type = wire ? AGX3_OBJECT_TYPE_LINE_FILLED_TRIANGLE : topo_object(topo);     /* py OBJECT_TYPE: PointSprite / Line / Triangle (strips: their class); R.3: wire = 5 */
    if (!topo_is_triangle(topo) || wire)
        fr2->fragment_control.flag_26 = 1;      /* py fragment_record2: flag_26 = (not triangle class) or punch-through or wire or barycentric */
}

uint32_t agx_gen1_mrt_cmask(unsigned n, const uint32_t *dxgi, unsigned tmask)
{
    uint32_t word = 0x1ffffu;
    unsigned slot = 0, t, first_un = 0, trailing = 1, any = 0;

    for (t = 0; t < n && t < 8; t++) {
        const agx_gen1_rtfmt *f;
        unsigned ns, k;

        if (!dxgi[t])
            continue;
        f = agx_gen1_rt_format(dxgi[t]);
        if (!f || !f->bpp || (f->bpp & 3u))
            return 0;
        ns = f->bpp / 4u;
        if (slot + ns > 17u)
            return 0;
        if (!(tmask >> t & 1u)) {
            for (k = 0; k < ns; k++)
                word &= ~(1u << (slot + k));
            if (!any)
                first_un = slot;
            any = 1;
        } else if (any)
            trailing = 0;
        slot += ns;
    }
    if (!any)
        return 0;
    if (trailing)
        word &= (1u << first_un) - 1u;
    return word;
}

static int emit_fr_fr2(g1 *g, sg *x, uint32_t pipe_idx, int scissor_needed)
{
    struct agx3_ppp_fr fr;
    struct agx3_ppp_fr2 fr2;
    uint32_t w[16];

    fragment_records(g, pipe_idx, scissor_needed, &fr, &fr2);
    agx3_ppp_fr_pack(w, &fr);
    if (ppp(g, x, w, AGX3_PPP_FR_LENGTH, 0, 0, "fragment control"))
        return -1;
    agx3_ppp_fr2_pack(w, &fr2);
    return ppp(g, x, w, AGX3_PPP_FR2_LENGTH, 0, 0, "fragment control 2");
}

/* the draw being written has another stencil reference than the one before it (py :1129: (raster, depth_stencil, stencil_ref) differ) */
static int sref_changed(const g1 *g)
{
    return g->cur_draw > 0 && g->sc->draws[g->cur_draw].stencil_ref != g->sc->draws[g->cur_draw - 1].stencil_ref;
}

/* G7IMPLA2: the occlusion mode / slot of the draw differs from the previous draw's (QUERYSTAT: a mode or index change mid-pass is a new FR record, G7DECA 6) */
static int vis_differs(const agx_scene_draw *a, const agx_scene_draw *b)
{
    return (a->vis != b->vis || (b->vis && a->vis_slot != b->vis_slot));
}

static int vis_changed(const g1 *g)
{
    return g->cur_draw > 0 && vis_differs(&g->sc->draws[g->cur_draw - 1], &g->sc->draws[g->cur_draw]);
}

/* the cull record of a pipeline (the same record the first launch writes) */
static int emit_cull(g1 *g, sg *x, uint32_t pipe_idx)
{
    const agx_pso_state *st = &g->sc->pipes[pipe_idx].state;
    struct agx3_ppp_cull cull;
    uint32_t w[16];

    agx3_rule_default_ppp_cull(&cull);
    cull.cull.cull_front = st->cull_mode == 2;
    cull.cull.cull_back = st->cull_mode == 3;
    cull.cull.front_face_ccw = st->front_ccw != 0;
    cull.cull.depth_clip = st->depth_clip_enable != 0;
    cull.cull.depth_clamp = !st->depth_clip_enable;
    agx3_ppp_cull_pack(w, &cull);
    return ppp(g, x, w, AGX3_PPP_CULL_LENGTH, 0, 0, "cull");
}

static int raster_differs(const agx_scene *sc, uint32_t a, uint32_t b)
{
    const agx_pso_state *x = &sc->pipes[a].state, *y = &sc->pipes[b].state;

    return x->cull_mode != y->cull_mode || x->front_ccw != y->front_ccw || x->depth_clip_enable != y->depth_clip_enable;
}

/* a later launch (r2_t_2pso_same / _aba: vertex launch with its own ESL block, varying counts at the pipeline's VA-0 entry, fragment record with its own ESL block, output select,
 * fragment control 1 + 2; no pass init / viewport / cull / per-draw record again) */
/* the index trailer's buffer extent in words minus one (P: g_e_multidraw_idx): words from the 4-byte word of the draw's index address to the buffer end, one more when the address is not
 * 4-byte aligned (the captured 26-byte and 14-byte extents give 8 and 5 words: 7 / 4 as m1 with the 32-byte buffer at 0, 6, 12, 18 bytes) */
uint32_t agx_g1_index_trailer_m1(uint32_t buffer_bytes, uint32_t offset_bytes)
{
    uint32_t end_words = (buffer_bytes + 3) / 4, words;

    if (offset_bytes >= buffer_bytes)
        return 0;
    words = end_words - offset_bytes / 4 + ((offset_bytes & 3) ? 1u : 0u);
    return words ? words - 1 : 0;
}

/* the PppFs record of launch k of a pack (py :1112-1127): the seven words of the pack, the cf binding count from the varyings (rules.cf_binding_count, P Q4), the launch's own fragment ESL block */
static int emit_fs_record(g1 *g, sg *x, uint32_t k, uint32_t outputs)
{
    const agx_progpack *pk = g->pps[g->launch[k].pack];
    const agx_pp_pipe *pl = &pk->pipes[0];
    uint32_t pidx = g->launch[k].pack, cf_off = 0, cnt, j, w[64], fsw[7], flat = pl->vc_flat, nop = pl->vc_nop, smooth;
    struct agx3_ppp_fs fs;

    if (outputs < 4)
        return g_fail(g, "the pipeline's vertex outputs word says %u outputs (fewer than 4)", outputs);
    if (flat + nop + pl->vc_hwlayer + pl->vc_psize + pl->vs_vpslot > outputs - 4)
        return g_fail(g, "the pipeline has %u flat + %u noperspective varying components, the vertex program writes %u", flat, nop, outputs - 4 - pl->vc_hwlayer - pl->vc_psize - pl->vs_vpslot);
    smooth = outputs - 4 - pl->vc_hwlayer - pl->vc_psize - pl->vs_vpslot - flat - nop;           /* LAYERED4 GSLAYERHW / GEO4: the hardware select slot (layer or viewport) is no varying */
    if (!(pl->flags & 1))
        return 0;
    if (pl->cf_table >= 0 && pidx) {
        use_pack(g, pidx);
        cf_off = g->it_off[pl->cf_table];
        use_pack(g, 0);
    } else if (pl->cf_table >= 0) {
        cf_off = g->it_off[pl->cf_table];
    }
    for (j = 0; j < 7; j++)
        fsw[j] = pl->fs_words[j];
    agx3_rule_default_ppp_fs(&fs);
    agx3_ppp_fs_unpack(&fs, fsw);
    if (pl->flags & 2)
        fs.cf_bindings = pl->cf_table >= 0 ? rva(g, R_USC) + cf_off + 0x40 : rva(g, R_USC) + pl->fs_cf_va_low;
    cnt = (smooth + 3) / 4 + (flat + 3) / 4 + (nop + 3) / 4 + (smooth ? 1u : 0u);
    if (pl->vc_wfrag)      /* FRAGW: the table has the W entry without a smooth varying; the record counts entries + W (g13_fragpos_zw: PPP word 1 00020100) */
        cnt = pl->fs_cf_count;
    fs.cf_binding_count = cnt;
    fs.has_cf_bindings = cnt > 0;
    fs.shader = rva(g, R_ESLF) + g->launch[k].fs_esl_off;
    agx3_ppp_fs_pack(w, &fs);
    if (ppp(g, x, w, AGX3_PPP_FS_LENGTH, 0, 0, "fs record"))
        return -1;
    if (x->rec && !x->rec_bad && x->rec->nppp)
        x->rec->ppp[x->rec->nppp - 1].fs = 1;   /* PERF.md section 8: its shader field (word 5 bits 0..27) is the launch's own */
    return 0;
}

/* the 28-bit shader field of a vertex-shader / PppFs word: (va - 2^40) >> 6 (agx3_vdm_vertex_shader_pack bit 64, agx3_ppp_fs_pack bit 160) */
static uint32_t shader_field(uint32_t word, uint64_t va) { return (word & ~0x0fffffffu) | (uint32_t)(((va - UINT64_C(0x10000000000)) >> 6) & 0x0fffffffu); }

/* GenFast bit 1: a later launch group (not fragment-only) of the same pack, pipelines and scissor as the kept template, emitted from the template: the same stream words and records as
 * emit_relaunch writes, with the launch's own vertex / fragment ESL addresses.  1 = emitted, 0 = no template fits, -1 = failed. */
static int relaunch_from_tpl(g1 *g, sg *x, uint32_t k, uint32_t prev_pipe, uint32_t pipe_idx, int scissor_needed)
{
    const g1_tpl *t = &x->tpl;
    uint32_t vdm[1 + AGX3_VDM_VERTEX_SHADER_LENGTH / 4], q;

    if (!t->valid || t->pack != g->launch[k].pack || t->prev_pipe != prev_pipe || t->pipe != pipe_idx || t->scissor != (uint32_t)(scissor_needed != 0) || t->object != (uint32_t)topo_object(g->sc->draws[g->cur_draw].topology) || !VA0_HAS(x, t->pack))
        return 0;
    memcpy(vdm, t->vdm, sizeof vdm);
    vdm[3] = shader_field(vdm[3], rva(g, R_ESLV) + g->launch[k].vs_esl_off);
    if (st_put(g, &x->st, vdm, sizeof vdm / 4))
        return -1;
    g->launch[k].outputs = t->outputs;
    for (q = 0; q < t->nppp; q++) {
        uint32_t w[16];

        memcpy(w, t->ppp[q].w, t->ppp[q].bytes);
        if (t->ppp[q].fs)
            w[5] = shader_field(w[5], rva(g, R_ESLF) + g->launch[k].fs_esl_off);
        if (ppp(g, x, w, t->ppp[q].bytes, t->ppp[q].where, t->ppp[q].fixed_off, t->ppp[q].name))
            return -1;
    }
    return 1;
}

static int emit_relaunch_full(g1 *g, sg *x, uint32_t k, uint32_t prev_pipe, uint32_t pipe_idx, int scissor_needed);

/* a later launch group: from the template when one fits (GenFast bit 1), else built (and, when the switch is on, kept as the template for the next) */
static int emit_relaunch(g1 *g, sg *x, uint32_t k, uint32_t prev_pipe, uint32_t pipe_idx, int scissor_needed)
{
    g1_tpl t;
    int r, va0_was;

    if (g_gen_tpl < 0)
        g_gen_tpl = (agx_kmt_knob("AGXUMD_GENFAST", "GenFast", AGXUMD_DEF_GENFAST) >> 1) & 1;
    if (!g_gen_tpl || g->launch[k].frag_only)
        return emit_relaunch_full(g, x, k, prev_pipe, pipe_idx, scissor_needed);
    r = relaunch_from_tpl(g, x, k, prev_pipe, pipe_idx, scissor_needed);
    if (r)
        return r < 0 ? -1 : 0;
    memset(&t, 0, sizeof t);
    va0_was = VA0_HAS(x, g->launch[k].pack);
    x->rec = &t;
    x->rec_bad = 0;
    r = emit_relaunch_full(g, x, k, prev_pipe, pipe_idx, scissor_needed);
    x->rec = NULL;
    if (r)
        return -1;
    if (!x->rec_bad && va0_was && x->st.n >= sizeof t.vdm) {   /* keep it: the VA-0 entry was already written (the template's varying counts are the pair only) */
        uint32_t q, nfs = 0, vpos;

        for (q = 0; q < t.nppp; q++)
            nfs += (uint32_t)t.ppp[q].fs;
        vpos = x->st.n - 8u * t.nppp - (uint32_t)sizeof t.vdm;     /* the group's stream: the vertex words, then one pair per record */
        if (nfs <= 1 && x->st.n >= 8u * t.nppp + sizeof t.vdm) {
            for (q = 0; q < sizeof t.vdm / 4; q++)
                t.vdm[q] = (uint32_t)x->st.buf[vpos + 4 * q] | (uint32_t)x->st.buf[vpos + 4 * q + 1] << 8 | (uint32_t)x->st.buf[vpos + 4 * q + 2] << 16 | (uint32_t)x->st.buf[vpos + 4 * q + 3] << 24;
            t.vdm[3] &= ~0x0fffffffu;
            t.pack = g->launch[k].pack;
            t.prev_pipe = prev_pipe;
            t.pipe = pipe_idx;
            t.scissor = scissor_needed != 0;
            t.outputs = g->launch[k].outputs;
            t.object = (uint32_t)topo_object(g->sc->draws[g->cur_draw].topology);
            t.valid = 1;
            x->tpl = t;
        }
    }
    return 0;
}

static int emit_relaunch_full(g1 *g, sg *x, uint32_t k, uint32_t prev_pipe, uint32_t pipe_idx, int scissor_needed)
{
    const agx_progpack *pk = g->pps[g->launch[k].pack];
    const agx_pp_pipe *pl = &pk->pipes[0];
    uint32_t pidx = g->launch[k].pack;
    struct agx3_vdm_state_header vh;
    struct agx3_vdm_vertex_shader vs;
    struct agx3_ppp_varying_counts vc;
    struct agx3_ppp_os os;
    uint32_t w[64], vsw[6], outputs = pl->vs_outputs_word & 0xff;

    if (g->launch[k].frag_only) {
        /* CAPTURE-G-GEN items 2 / 3 (P: g_e_fsbuf_offs, g_e_2pso_tex): the fragment group alone, one PppFs with the launch's own fragment ESL block; the vertex stage, varying counts and output select stay.
         * A draw that also changes the pipeline's fragment state re-emits the control records like a same-launch pipeline change. */
        g->launch[k].outputs = g->launch[k - 1].outputs;
        if (emit_fs_record(g, x, k, g->launch[k].outputs))
            return -1;
        if (prev_pipe != pipe_idx || sref_changed(g) || vis_changed(g) || (g->cur_draw > 0 && topo_object(g->sc->draws[g->cur_draw].topology) != topo_object(g->sc->draws[g->cur_draw - 1].topology))) {
            if (emit_fr_fr2(g, x, pipe_idx, scissor_needed))
                return -1;
            if (raster_differs(g->sc, prev_pipe, pipe_idx) && emit_cull(g, x, pipe_idx))
                return -1;
        }
        return 0;
    }
    agx3_rule_default_vdm_state_header(&vh);
    vh.vs_b1 = vh.vs_b2 = vh.vs_b3 = vh.vs_b5 = 1;
    agx3_vdm_state_header_pack(w, &vh);
    vsw[0] = pl->vs_flag_word; vsw[1] = pl->vs_word2; vsw[2] = 0; vsw[3] = pl->vs_outputs_word; vsw[4] = pl->vs_tail_word; vsw[5] = 0;
    agx3_rule_default_vdm_vertex_shader(&vs);
    agx3_vdm_vertex_shader_unpack(&vs, vsw);
    vs.shader = rva(g, R_ESLV) + g->launch[k].vs_esl_off;
    agx3_vdm_vertex_shader_pack(w + 1, &vs);
    if (st_put(g, &x->st, w, 1 + AGX3_VDM_VERTEX_SHADER_LENGTH / 4))
        return -1;
    g->launch[k].outputs = outputs;
    if (outputs < 4)
        return g_fail(g, "the pipeline's vertex outputs word says %u outputs (fewer than 4)", outputs);
    agx3_rule_default_ppp_varying_counts(&vc);
    if (pl->vc_flat + pl->vc_nop + pl->vc_hwlayer + pl->vc_psize + pl->vs_vpslot > outputs - 4)
        return g_fail(g, "the pipeline has %u flat + %u noperspective varying components, the vertex program writes %u", pl->vc_flat, pl->vc_nop, outputs - 4 - pl->vc_hwlayer - pl->vc_psize - pl->vs_vpslot);
    vc.flat = pl->vc_flat;
    vc.noperspective = pl->vc_nop;
    vc.smooth = outputs - 4 - pl->vc_hwlayer - pl->vc_psize - pl->vs_vpslot - pl->vc_flat - pl->vc_nop;      /* LAYERED4 GSLAYERHW / GEO4 VPARRAY */
    agx3_ppp_varying_counts_pack(w, &vc);
    if (ppp(g, x, w, AGX3_PPP_VARYING_COUNTS_LENGTH, VA0_HAS(x, pidx) ? 4 : 1, g->va0_base + 0x80 * pidx, "varying counts"))
        return -1;
    VA0_SET(x, pidx);
    if (emit_fs_record(g, x, k, outputs))
        return -1;
    agx3_rule_default_ppp_os(&os);
    os.vertex_outputs = outputs;
    os.output_select.varyings = outputs - pl->vc_hwlayer - pl->vc_psize > 4;
    os.output_select.barycentric = 0;
    os.output_select.point_size = pl->vc_psize ? 1u : 0u;   /* GSPOINT POINTS: r_points (rule primitive_class) */
    os.output_select.unk_19 = pl->vc_hwlayer ? 3u : pl->vs_vpslot ? 1u : pk->fs_ms_loop ? 4u : 0u;       /* LAYERED4 GSLAYERHW (g8_layer_vs_rgba32f: unk_19 = 3, word 0x00190000 with a varying, 0x00180000 without); GEO4 VPARRAY (g10_vp_psread PppOs 0x0c280000: 1, viewport target) */
    agx3_ppp_os_pack(w, &os);
    if (ppp(g, x, w, AGX3_PPP_OS_LENGTH, 0, 0, "output select"))
        return -1;
    if (emit_fr_fr2(g, x, pipe_idx, scissor_needed))
        return -1;
    return prev_pipe != pipe_idx && raster_differs(g->sc, prev_pipe, pipe_idx) ? emit_cull(g, x, pipe_idx) : 0;
}

/* the PppViewport record of a draw (py rules.viewport_record, P ref 5.5): region clip over the clip rectangle in 32-pixel tiles, transform tx = x + w/2 ... */
static void viewport_record(const agx_scene_viewport *v, const int32_t clip[4], struct agx3_ppp_viewport *vpr, float zbias)
{
    agx3_rule_default_ppp_viewport(vpr);
    vpr->region_clip.min_x = (uint32_t)clip[0] / 32;
    vpr->region_clip.min_y = (uint32_t)clip[1] / 32;
    vpr->region_clip.max_x = ((uint32_t)clip[2] - 1) / 32;
    vpr->region_clip.max_y = ((uint32_t)clip[3] - 1) / 32;
    vpr->viewport.translate_x = (float)((double)v->x + (double)v->w / 2.0);
    vpr->viewport.scale_x = (float)((double)v->w / 2.0);
    vpr->viewport.translate_y = (float)((double)v->y + (double)v->h / 2.0);
    vpr->viewport.scale_y = (float)(-(double)v->h / 2.0);
    vpr->viewport.translate_z = (float)((double)v->zmin + (double)zbias);
    vpr->viewport.scale_z = (float)((double)v->zmax - (double)v->zmin);
}

/* the per-draw record (PppIpf): the draw's depth-bias entry (D10 entry n at 12 n) and, when its clip rectangle is not tile aligned, its scissor entry (D4 entry n at 16 n) */
static int emit_ipf(g1 *g, sg *x, uint32_t draw)
{
    struct agx3_ppp_ipf ipf;
    uint32_t w[16];

    agx3_rule_default_ppp_ipf(&ipf);
    ipf.depth_bias_valid = 1;
    ipf.depth_bias_entry = rva(g, R_DBIAS) + 12u * g->draw_dbe[draw];
    if (g->draw_sce[draw]) {
        ipf.scissor_valid = 1;
        ipf.scissor_entry = rva(g, R_SCISSOR) + 16u * g->draw_sce[draw];
    }
    agx3_ppp_ipf_pack(w, &ipf);
    return ppp(g, x, w, AGX3_PPP_IPF_LENGTH, 3, 0, "per-draw record");
}

/* the stream, VA-0 record, PPP records, per-draw records (py build.py:_stream, 1004-1168) */
static int build_stream(g1 *g, sg *x, uint32_t vs_esl_off, uint32_t fs_esl_off, uint32_t *stream_off)
{
    const agx_progpack *pp = g->pp;
    const agx_pp_pipe *pl = &pp->pipes[0];
    const agx_scene *sc = g->sc;
    uint32_t w[64], i, outputs, nvary, cnt;
    int32_t clip[4];
    struct agx3_ppp_pass_init pi;
    struct agx3_ppp_full_state fs1, fs2;

    /* 0..2: pass init and two zero full-state records (py :1060-1066, Q2 / Q6 P) */
    agx3_rule_default_ppp_pass_init(&pi);
    agx3_ppp_pass_init_pack(w, &pi);
    if (ppp(g, x, w, AGX3_PPP_PASS_INIT_LENGTH, 0, 0, "pass init 1"))
        return -1;
    agx3_rule_default_ppp_full_state(&fs1);
    fs1.header = AGX3_FULL_STATE_TOKEN_FIRST;
    agx3_ppp_full_state_pack(w, &fs1);
    if (ppp(g, x, w, AGX3_PPP_FULL_STATE_LENGTH, 0, 0, "full state 1"))
        return -1;
    agx3_rule_default_ppp_full_state(&fs2);
    agx3_ppp_full_state_pack(w, &fs2);
    if (ppp(g, x, w, AGX3_PPP_FULL_STATE_LENGTH, 0, 0, "full state 2"))
        return -1;

    outputs = pl->vs_outputs_word & 0xff;            /* the launch's output count (py: set at the launch, used by every draw's IndexExtra) */
    nvary = 0;
    cnt = 0;
    for (i = 0; i < sc->ndraws; i++) {
        g->cur_draw = i;
        const agx_scene_draw *d = &sc->draws[i];
        int first = i == 0, fr_done = 0;
        const int scissor_needed = g->draw_sce[i] != 0;      /* the draw's own clip is not tile aligned (GG4SPEC P.1; with the bits clear every draw of the pass has draw 0's) */

        clip_rect(g, d, clip);
        if (first) {
            struct agx3_vdm_state_header vh;
            struct agx3_vdm_vertex_shader vs;
            struct agx3_ppp_varying_counts vc;
            struct agx3_ppp_fs fs;
            struct agx3_ppp_os os;
            struct agx3_ppp_viewport vpr;
            struct agx3_ppp_rec00840002 r840;
            struct agx3_ppp_cull cull;
            struct agx3_ppp_rec00000400 r400;
            uint32_t vsw[6], fsw[7];
            const agx_scene_viewport *v = &d->viewport;
            const agx_scene_pipeline *pipe0 = &sc->pipes[d->pipeline];
            const agx_pso_state *st = &pipe0->state;

            /* vertex launch (py :1084-1098, P): state 0x4000002e with the presence bits 1, 2, 3, 5; the words of the pipeline come from the pack */
            agx3_rule_default_vdm_state_header(&vh);
            vh.vs_b1 = vh.vs_b2 = vh.vs_b3 = vh.vs_b5 = 1;
            agx3_vdm_state_header_pack(w, &vh);
            vsw[0] = pl->vs_flag_word; vsw[1] = pl->vs_word2; vsw[2] = 0; vsw[3] = pl->vs_outputs_word; vsw[4] = pl->vs_tail_word; vsw[5] = 0;
            agx3_rule_default_vdm_vertex_shader(&vs);
            agx3_vdm_vertex_shader_unpack(&vs, vsw);
            vs.shader = rva(g, R_ESLV) + vs_esl_off;
            agx3_vdm_vertex_shader_pack(w + 1, &vs);
            if (st_put(g, &x->st, w, 1 + AGX3_VDM_VERTEX_SHADER_LENGTH / 4))
                return -1;
            /* varying counts (VA-0 table record of the pipeline's slot; py :1100-1110, P Q6): components = outputs - 4, all smooth (AGX UNRESOLVED(shader-flags)) */
            outputs = pl->vs_outputs_word & 0xff;
            if (outputs < 4)
                return g_fail(g, "the pipeline's vertex outputs word says %u outputs (fewer than 4)", outputs);
            nvary = outputs - 4 - (pl->vc_hwlayer ? 1u : 0u) - pl->vc_psize - pl->vs_vpslot;       /* LAYERED4 / GEO4: the hardware select slot is no varying */
            g->launch[0].outputs = outputs;
            VA0_SET(x, 0u);
            agx3_rule_default_ppp_varying_counts(&vc);
            if (pl->vc_flat + pl->vc_nop > nvary)
                return g_fail(g, "the pipeline has %u flat + %u noperspective varying components, the vertex program writes %u", pl->vc_flat, pl->vc_nop, nvary);
            vc.flat = pl->vc_flat;
            vc.noperspective = pl->vc_nop;
            vc.smooth = nvary - pl->vc_flat - pl->vc_nop;
            agx3_ppp_varying_counts_pack(w, &vc);
            if (ppp(g, x, w, AGX3_PPP_VARYING_COUNTS_LENGTH, 1, g->va0_base + 0x80 * 0u, "varying counts"))
                return -1;
            /* fragment shader record (py :1112-1127): the seven words of the pack, the cf binding count from the varyings (rules.cf_binding_count, P Q4) */
            if (pl->flags & 1) {
                for (int k = 0; k < 7; k++)
                    fsw[k] = pl->fs_words[k];
                agx3_rule_default_ppp_fs(&fs);
                agx3_ppp_fs_unpack(&fs, fsw);
                if (pl->flags & 2)       /* the CF table record's entries start 0x40 behind its header (hardware fact: heap + w2); the item may have been moved by the USC chain rule */
                    fs.cf_bindings = pl->cf_table >= 0 ? rva(g, R_USC) + g->it_off[pl->cf_table] + 0x40 : rva(g, R_USC) + pl->fs_cf_va_low;
                cnt = (vc.smooth + 3) / 4 + (vc.flat + 3) / 4 + (vc.noperspective + 3) / 4 + (vc.smooth ? 1u : 0u);
                if (pl->vc_wfrag)      /* FRAGW: entries + W from the pack's table (g13_fragpos_zw) */
                    cnt = pl->fs_cf_count;
                if ((cnt > 0) != ((pl->flags & 2) != 0))
                    return g_fail(g, "the pipeline has varyings that give %u cf bindings but the pack's record says %s (py :1119 NeedsRule)", cnt, (pl->flags & 2) ? "some" : "none");
                fs.cf_binding_count = cnt;
                fs.has_cf_bindings = cnt > 0;
                fs.shader = rva(g, R_ESLF) + fs_esl_off;
                agx3_ppp_fs_pack(w, &fs);
                if (ppp(g, x, w, AGX3_PPP_FS_LENGTH, 0, 0, "fs record"))
                    return -1;
            }
            agx3_rule_default_ppp_pass_init(&pi);
            agx3_ppp_pass_init_pack(w, &pi);
            if (ppp(g, x, w, AGX3_PPP_PASS_INIT_LENGTH, 0, 0, "pass init 2"))
                return -1;
            /* output select (py :1131, P Q8 / H): varyings flag = outputs > 4; no barycentric / point size / viewport array */
            agx3_rule_default_ppp_os(&os);
            os.vertex_outputs = outputs;
            os.output_select.varyings = nvary > 0;
            os.output_select.barycentric = 0;
            os.output_select.point_size = pl->vc_psize ? 1u : 0u;   /* GSPOINT POINTS: r_points (rule primitive_class) */
            os.output_select.unk_19 = pl->vc_hwlayer ? 3u : pl->vs_vpslot ? 1u : pp->fs_ms_loop ? 4u : 0u;      /* LAYERED4 GSLAYERHW (g8_layer_vs_rgba32f) / GEO4 VPARRAY */
            agx3_ppp_os_pack(w, &os);
            if (ppp(g, x, w, AGX3_PPP_OS_LENGTH, 0, 0, "output select"))
                return -1;
            if (emit_fr_fr2(g, x, d->pipeline, scissor_needed))
                return -1;
            if (draw_vp(g, 0)) {      /* GEO4 VPARRAY: g10_vp_psread's PppViewportArray2 (18 words) in the context-switch viewport slot */
                struct agx3_ppp_viewport_array2 va;
                float zb1;

                (void)d24_zbias(sc, d, &zb1);
                viewport_array_record(g, d, zb1, &va);
                agx3_ppp_viewport_array2_pack(w, &va);
                if (ppp(g, x, w, AGX3_PPP_VIEWPORT_ARRAY2_LENGTH, 2, 0, "viewport array"))
                    return -1;
            } else {
            if (clip[2] <= clip[0] || clip[3] <= clip[1])
                return g_fail_empty_clip(g);
            { float zb1; (void)d24_zbias(sc, d, &zb1); viewport_record(v, clip, &vpr, zb1); }
            agx3_ppp_viewport_pack(w, &vpr);
            if (ppp(g, x, w, AGX3_PPP_VIEWPORT_LENGTH, 2, 0, "viewport"))
                return -1;
            }
            agx3_rule_default_ppp_rec00840002(&r840);
            agx3_ppp_rec00840002_pack(w, &r840);
            if (ppp(g, x, w, AGX3_PPP_REC00840002_LENGTH, 0, 0, "record 0x00840002"))
                return -1;
            /* cull (py rules.cull_record, P ref 5.4) */
            agx3_rule_default_ppp_cull(&cull);
            cull.cull.cull_front = st->cull_mode == 2;
            cull.cull.cull_back = st->cull_mode == 3;
            cull.cull.front_face_ccw = st->front_ccw != 0;
            cull.cull.depth_clip = st->depth_clip_enable != 0;
            cull.cull.depth_clamp = !st->depth_clip_enable;
            agx3_ppp_cull_pack(w, &cull);
            if (ppp(g, x, w, AGX3_PPP_CULL_LENGTH, 0, 0, "cull"))
                return -1;
            /* per-draw record (py :1137-1148, Q3 H): depth-bias entry 0 (GG4SPEC R.2: the draw's bias entry), a scissor entry when the clip rectangle is not tile-aligned */
            if (emit_ipf(g, x, 0))
                return -1;
            agx3_rule_default_ppp_rec00000400(&r400);
            agx3_ppp_rec00000400_pack(w, &r400);
            if (ppp(g, x, w, AGX3_PPP_REC00000400_LENGTH, 0, 0, "record 0x00000400"))
                return -1;
        } else if (g->draw_launch[i] != g->draw_launch[i - 1]) {
            if (emit_relaunch(g, x, g->draw_launch[i], sc->draws[i - 1].pipeline, d->pipeline, scissor_needed))
                return -1;
            fr_done = 1;
        } else if (d->pipeline != sc->draws[i - 1].pipeline || d->stencil_ref != sc->draws[i - 1].stencil_ref || vis_differs(&sc->draws[i - 1], d) ||
                   topo_is_triangle(d->topology) != topo_is_triangle(sc->draws[i - 1].topology) || topo_object(d->topology) != topo_object(sc->draws[i - 1].topology)) {
            /* LINES.md: a change of primitive class (triangles / lines) also re-emits FR / FR2 (disable_tri_merging, flag_26, object type). py refuses "several draws with
             * different primitive types" (answer Q20 D: U, no capture); this is the natural rule (re-emit the changed records), UNPROVEN on hardware: scene lines_mixed */
            /* py :1150-1171: a change of depth-stencil state (or of the stencil reference) between draws re-emits the fragment control records (r_dep_d32, r_depth_*, r_st_*; raster state is
             * equal: checked by the caller) */
            if (emit_fr_fr2(g, x, d->pipeline, scissor_needed))
                return -1;
            fr_done = 1;
            if (raster_differs(sc, sc->draws[i - 1].pipeline, d->pipeline) && emit_cull(g, x, d->pipeline))
                return -1;
        }
        if (i > 0) {
            /* GG4SPEC P.1: state that differs from the previous draw's is re-emitted before the draw (only reachable with AGX_GG_PERDRAW / AGX_GG_RASTER: plan() refuses a pass whose draws differ in
             * effective viewport / scissor without the first, and a bias needs the second).  A viewport or clip change: PppViewport (its region clip is this draw's); a scissor_enable change: FR / FR2; a
             * depth-bias change: the r_depth_bias group (pass init, FR, FR2, IPF, C #1783); a scissor / bias entry change: IPF */
            const agx_scene_draw *pd = &sc->draws[i - 1];
            int32_t pclip[4];
            float zbc, zbp;
            const int vpd = draw_vp(g, i), pvpd = draw_vp(g, i - 1);
            const int vp_changed = memcmp(&d->viewport, &pd->viewport, sizeof d->viewport) != 0 || (clip_rect(g, pd, pclip), memcmp(clip, pclip, sizeof clip) != 0) || (d24_zbias(sc, d, &zbc), d24_zbias(sc, pd, &zbp), zbc != zbp) ||
                                   vpd != pvpd || (vpd && (d->nvp != pd->nvp || (d->nvp > 1 && memcmp(&d->vp[1], &pd->vp[1], sizeof d->vp[1]) != 0)));      /* GEO4: a viewport-array draw re-emits the array when its slots changed */
            const int dbe_changed = g->draw_dbe[i] != g->draw_dbe[i - 1];
            const int sce_changed = g->draw_sce[i] != g->draw_sce[i - 1];

            if (vp_changed && vpd) {      /* GEO4 VPARRAY */
                struct agx3_ppp_viewport_array2 va;
                float zb2;

                (void)d24_zbias(sc, d, &zb2);
                viewport_array_record(g, d, zb2, &va);
                agx3_ppp_viewport_array2_pack(w, &va);
                if (ppp(g, x, w, AGX3_PPP_VIEWPORT_ARRAY2_LENGTH, 0, 0, "viewport array"))
                    return -1;
            } else if (vp_changed) {
                struct agx3_ppp_viewport vpr;

                { float zb2; (void)d24_zbias(sc, d, &zb2); viewport_record(&d->viewport, clip, &vpr, zb2); }
                agx3_ppp_viewport_pack(w, &vpr);
                if (ppp(g, x, w, AGX3_PPP_VIEWPORT_LENGTH, 0, 0, "viewport"))
                    return -1;
            }
            if (dbe_changed) {
                agx3_rule_default_ppp_pass_init(&pi);
                agx3_ppp_pass_init_pack(w, &pi);
                if (ppp(g, x, w, AGX3_PPP_PASS_INIT_LENGTH, 0, 0, "pass init (depth bias change)"))
                    return -1;
            }
            if (!fr_done && ((g->draw_sce[i] != 0) != (g->draw_sce[i - 1] != 0) || dbe_changed) && emit_fr_fr2(g, x, d->pipeline, scissor_needed))
                return -1;
            if ((vp_changed || sce_changed || dbe_changed) && emit_ipf(g, x, i))
                return -1;
        }
        outputs = g->launch[g->draw_launch[i]].outputs;      /* the index list of a draw carries the output class of ITS launch */
        /* draw (py :1173-1207, P ref 5.3) */
        {
            struct agx3_index_list_header ih;
            struct agx3_index_count ic;
            struct agx3_index_instances ii;
            struct agx3_index_start is;
            struct agx3_index_extra ie;
            uint32_t n = 0;

            if (d->indexed) {
                struct agx3_vdm_state_header rh;
                struct agx3_vdm_restart_index ri;

                agx3_rule_default_vdm_state_header(&rh);
                rh.restart_index = 1;
                agx3_vdm_state_header_pack(w, &rh);
                ri.index = d->ib.format == AGX_INDEX_U16 ? 0xffffu : 0xffffffffu;
                agx3_vdm_restart_index_pack(w + 1, &ri);
                if (st_put(g, &x->st, w, 2))
                    return -1;
            }
            agx3_rule_default_index_list_header(&ih);
            ih.primitive = topo_primitive(d->topology);         /* py :1153 rules.PRIMITIVE_ENUM (rule primitive_class) */
            ih.has_count = ih.has_instances = ih.has_start = 1;
            if (d->indexed) {
                ih.index_size = d->ib.format == AGX_INDEX_U16 ? AGX3_INDEX_SIZE_U16 : AGX3_INDEX_SIZE_U32;
                ih.has_index_trailer = ih.has_index_buffer = 1;
                ih.restart_enable = topo_is_strip(d->topology);      /* strips only (py :1158; r3_restart16 / r3_restart32) */
            }
            agx3_index_list_header_pack(w + n, &ih);
            n += AGX3_INDEX_LIST_HEADER_LENGTH / 4;
            if (d->indexed) {
                struct agx3_index_buffer ib;
                uint32_t isz = d->ib.format == AGX_INDEX_U16 ? 2u : 4u;

                const struct g1_xib *xi = &g->xib[g->draw_ib[i]];

                memset(&ib, 0, sizeof ib);
                ib.lo = (xi->inplace ? d->ib.gpu_va : rva(g, R_CONST) + xi->off) + d->first * isz;     /* py :1196: Sym(CONST_TABLE, index_off); index_off = off + ix.offset (the draw's first index); D.27: in place = the draw's buffer; the draw's OWN buffer (per-draw index buffers) */
                agx3_index_buffer_pack(w + n, &ib);
                n += AGX3_INDEX_BUFFER_LENGTH / 4;
            }
            agx3_rule_default_index_extra(&ie);
            if (agx_gen1_output_class(outputs, &ie.output_class) != 0)
                return g_fail(g, "index-list output class of %u vertex outputs unknown: no capture has it (captured: <= 14, 16, >= 28; agx_gen1_output_class)", outputs);
            ic.count = d->count;
            agx3_index_count_pack(w + n, &ic);
            n += 1;
            ii.instances = d->instance_count;
            agx3_index_instances_pack(w + n, &ii);
            n += 1;
            is.start = d->indexed ? (uint32_t)d->base_vertex : d->first;
            agx3_index_start_pack(w + n, &is);
            n += 1;
            agx3_index_extra_pack(w + n, &ie);
            n += 1;
            if (d->indexed) {
                struct agx3_index_trailer tr;
                uint32_t isz2 = d->ib.format == AGX_INDEX_U16 ? 2u : 4u;

                /* CAPTURE-G-GEN item 2 (P, g_e_multidraw_idx, 4 draws of count 3 over one 32-byte U16 buffer at index offsets 0 / 6 / 12 / 18 bytes -> trailer m1 = 7 / 7 / 4 / 4):
                 * the extent is the rest of the BUFFER from the draw's index address, not count * size */
                agx3_rule_default_index_trailer(&tr);
                tr.buffer_words_m1 = agx_g1_index_trailer_m1(d->ib.size_bytes, d->first * isz2);       /* the draw's own buffer: its declared size (a copy has the same size) */
                tr.unk_1 = 1;
                agx3_index_trailer_pack(w + n, &tr);
                n += 2;
            }
            if (st_put(g, &x->st, w, n))
                return -1;
        }
    }
    {
        struct agx3_terminator t;

        agx3_rule_default_terminator(&t);
        agx3_terminator_pack(w, &t);
        if (st_put(g, &x->st, w, 1))
            return -1;
    }
    return reserve(g, R_STREAM, x->st.n, 1, stream_off, "control stream");
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* the build                                                                                                                                          */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

/* the render-target format table (render-target-size task): the six 8-bit formats the generator builds.  Python (formats.py FORMATS / TILE_FORMAT_WORD / rules.write_state) builds the same six
 * from the rgba8 pack by words in the texture states, the tile-format word and the attach tail only (checked: ./scratch/agx-rtsize-build, 64x64 and 256x256 containers of s2_r6_both_own) */
static const agx_gen1_rtfmt rt_formats[AGX_GEN1_NRTFMT] = {
    { AGX_DXGI_R8G8B8A8_UNORM, AGX_FMT_RGBA8_UNORM, "rgba8_unorm", 4, 0x7f },
    { AGX_DXGI_B8G8R8A8_UNORM, AGX_FMT_BGRA8_UNORM, "bgra8_unorm", 4, 0x7f },
    { AGX_DXGI_R8G8B8A8_UNORM_SRGB, AGX_FMT_RGBA8_SRGB, "rgba8_unorm_srgb", 4, 0x7f },
    { AGX_DXGI_R8G8B8A8_SNORM, AGX_FMT_RGBA8_SNORM, "rgba8_snorm", 4, 0x7f },
    { AGX_DXGI_R8_UNORM, AGX_FMT_R8_UNORM, "r8_unorm", 1, 0x1f },
    { AGX_DXGI_R8G8_UNORM, AGX_FMT_RG8_UNORM, "rg8_unorm", 2, 0x3f },
    /* formats beyond 8 bits: names of the agxgen rules rows (gen/agx3_rules_gen.h; formats.py FORMATS, r_fmt_* / r2_clrfmt_* captures, Apple's code replays PASS on hardware: b2_*, g12_*) */
    { AGX_DXGI_R16G16B16A16_FLOAT, AGX_FMT_RGBA16_FLOAT, "rgba16_float", 8, 0xff },
    { AGX_DXGI_R16G16_FLOAT, AGX_FMT_RG16_FLOAT, "rg16_float", 4, 0x7f },
    { AGX_DXGI_R16_FLOAT, AGX_FMT_R16_FLOAT, "r16_float", 2, 0x3f },
    { AGX_DXGI_R32_FLOAT, AGX_FMT_R32_FLOAT, "r32_float", 4, 0x7f },
    { AGX_DXGI_R32G32B32A32_FLOAT, AGX_FMT_RGBA32_FLOAT, "rgba32_float", 16, 0xff },
    { AGX_DXGI_R10G10B10A2_UNORM, AGX_FMT_RGB10A2_UNORM, "rgb10a2_unorm", 4, 0x7f },
    { AGX_DXGI_B8G8R8A8_UNORM_SRGB, AGX_FMT_BGRA8_SRGB, "bgra8_unorm_srgb", 4, 0x7f },
    { AGX_DXGI_B8G8R8X8_UNORM, AGX_FMT_BGRX8_UNORM, "bgra8_unorm", 4, 0x7f },       /* the bgra8 storage; the X channel is simply never read as alpha (texture swizzle one) */
    /* P9HANG round 21a: A8_UNORM (D2D / DComp glyph masks) is the r8 storage; the compiler stores the pixel's alpha into the single channel (AGX3_RTF_A8_UNORM), the sampler reads (0, 0, 0, R) */
    { AGX_DXGI_A8_UNORM, AGX_FMT_R8_UNORM, "r8_unorm", 1, 0x1f },
};

/* GG3R R.3 (AGX_GG_RTFMT): the render formats of Apple's TextureFormatTable beyond the table above.  Rows come from agx_fmt_hw (generated from tft.tsv: texture code, swizzle, rt_w8 = the tile-buffer pixel
 * format, bytes): tile word = ncomp << 5 | w8 (| 0x100 sRGB), tag fill by bytes.  Only the formats the compiler has an epilogue for (agx3c AGX3_RTF_R8_SNORM .. RGB10A2_UINT and R32_UINT). */
#define EXT_MAX 32u
#define EXT_INTRT 20u                   /* the ext_list names from this index on (the INTRT integer formats) need AGX_GG_INTRT as well */
static agx_gen1_rtfmt ext_rtf[EXT_MAX];
static struct agx3_rule_format ext_rule[EXT_MAX];
static char ext_name[EXT_MAX][32];
static uint8_t ext_intrt[EXT_MAX];
static unsigned ext_n;

static const char *const ext_list[] = {
    "R32G32B32A32_UINT", "R32G32B32A32_SINT", "R16G16B16A16_UNORM", "R16G16B16A16_SNORM", "R32G32_FLOAT", "R32G32_UINT", "R32G32_SINT", "R11G11B10_FLOAT", "R16G16_UNORM", "R16G16_SNORM",
    "R32_UINT", "R32_SINT", "R16_UNORM", "R16_SNORM", "R16_UINT", "R16_SINT", "R8_SNORM", "R8_UINT", "R8_SINT", "R8G8_SNORM",
    /* INTRT: the 8 / 16-bit integer targets of several channels (agx3c AGX3_RTF_RGBA8_UINT .. RGB10A2_UINT) */
    "R8G8B8A8_UINT", "R8G8B8A8_SINT", "R8G8_UINT", "R8G8_SINT", "R16G16_UINT", "R16G16_SINT", "R16G16B16A16_UINT", "R16G16B16A16_SINT", "R10G10B10A2_UINT"
};

/* the rule row (the fields of agx3_rule_formats) of a hardware row: GG3R R.3.  Everything but the name; tile word = ncomp << 5 | w8 | srgb << 8 (19 of 19 captured formats: test_gen1 gg3r_rule_rows_equal_the_captured_formats) */
void agx_gen1_rule_from_hw(const agx_fmt_hw *h, struct agx3_rule_format *u)
{
    u->bpp = h->bytes;
    u->tex_code = h->texcode;
    u->read_swz = (uint32_t)h->swz[0] | (uint32_t)h->swz[1] << 3 | (uint32_t)h->swz[2] << 6 | (uint32_t)h->swz[3] << 9;
    u->write_swz = 0;                               /* GG2C1 write rule: ZERO / ONE of a format with 3 or more components keep their own index, else R */
    for (unsigned c = 0; c < 4; c++) {
        unsigned v = h->swz[c];

        if (v > 3)
            v = h->ncomp >= 3 ? c : 0;
        u->write_swz |= v << (2 * c);
    }
    u->srgb = h->srgb;
    u->tag_fill = h->bytes == 1 ? 0x1f : h->bytes == 2 ? 0x3f : h->bytes == 4 ? 0x7f : 0xff;
    u->tile_word = (uint32_t)h->ncomp << 5 | h->rt_w8 | (uint32_t)h->srgb << 8;
    u->ncomp = h->ncomp;
}

static void ext_build(void)
{
    unsigned n = 0;

    if (ext_n)
        return;
    for (unsigned k = 0; k < sizeof ext_list / sizeof ext_list[0] && n < EXT_MAX; k++)
        for (unsigned r = 0; r < agx_fmt_hw_count(); r++) {
            const agx_fmt_hw *h = agx_fmt_hw_row(r);
            struct agx3_rule_format *u = &ext_rule[n];

            if (!h || !h->valid || !h->rt_w8 || strcmp(h->name, ext_list[k]))
                continue;
            snprintf(ext_name[n], sizeof ext_name[n], "ext_%s", h->name);
            u->name = ext_name[n];
            agx_gen1_rule_from_hw(h, u);
            ext_rtf[n].dxgi = h->dxgi;
            ext_rtf[n].abi = 0;
            ext_rtf[n].name = u->name;
            ext_rtf[n].bpp = h->bytes;
            ext_rtf[n].tag_fill = u->tag_fill;
            ext_intrt[n] = k >= EXT_INTRT;
            n++;
            break;
        }
    ext_n = n;
}

unsigned agx_gen1_ext_format_count(void)
{
    ext_build();
    return ext_n;
}

const agx_gen1_rtfmt *agx_gen1_ext_format(unsigned i, struct agx3_rule_format *rule)
{
    ext_build();
    if (i >= ext_n)
        return NULL;
    if (rule)
        *rule = ext_rule[i];
    return &ext_rtf[i];
}

const agx_gen1_rtfmt *agx_gen1_rt_format(uint32_t dxgi)
{
    for (uint32_t i = 0; i < AGX_GEN1_NRTFMT; i++)
        if (rt_formats[i].dxgi == dxgi)
            return &rt_formats[i];
    ext_build();
    for (uint32_t i = 0; i < ext_n; i++)
        if (ext_rtf[i].dxgi == dxgi && (!ext_intrt[i] || (agx_gg_bits() & AGX_GG_INTRT) || (dxgi == 50u)))
            return &ext_rtf[i];
    return NULL;
}

/* FMTALLOC: the allocation / submit format id (AGX_FMT_*) of a render row.  The ext rows (RTFMT / INTRT) have abi 0, and the KMD refuses a target allocation whose id has no bytes per pixel
 * (agx_m2_alloc_priv_check: "bad texture description", E_INVALIDARG), so every FMTALL format failed both the CPU-visible and the GPU-only attempt.  The id of an ext row is the one of the proven
 * member of its class (bytes, channels; the same classes as agx_front_fmtall_codec): the KMD and the submit validator use it for the bytes per pixel only.  rf->abi stays 0 (the history-program
 * switch and agx_gen1_rt_format_abi do not see it).  0 for a row without a class (R32G32_*, R11G11B10) */
uint32_t agx_gen1_rt_abi(const agx_gen1_rtfmt *f)
{
    const agx_fmt_hw *h;

    if (!f)
        return 0;
    if (f->abi)
        return f->abi;
    if (!(h = agx_fmt_hw_get(f->dxgi)) || !h->valid)
        return 0;
    switch ((unsigned)h->bytes << 4 | h->ncomp) {
    case 1 << 4 | 1: return AGX_FMT_R8_UNORM;
    case 2 << 4 | 2: return AGX_FMT_RG8_UNORM;
    case 2 << 4 | 1: return AGX_FMT_R16_FLOAT;
    case 4 << 4 | 4: return h->rt_w8 == 0x12 || h->rt_w8 == 0x13 ? AGX_FMT_RGB10A2_UNORM : AGX_FMT_RGBA8_UNORM;
    case 4 << 4 | 2: return AGX_FMT_RG16_FLOAT;
    case 4 << 4 | 1: return AGX_FMT_R32_FLOAT;
    case 8 << 4 | 4: return AGX_FMT_RGBA16_FLOAT;
    case 16 << 4 | 4: return AGX_FMT_RGBA32_FLOAT;
    default: return 0;
    }
}

const agx_gen1_rtfmt *agx_gen1_rt_format_abi(uint32_t abi)
{
    for (uint32_t i = 0; i < AGX_GEN1_NRTFMT; i++)
        if (rt_formats[i].abi == abi)
            return &rt_formats[i];
    return NULL;
}

/* py formats.rt_layout(fmt, w, h) (compressed, one level, one layer): data plane = fbc.Layout.data, tag plane = fbc.Layout.meta, allocation = data + tag rounded up to 0x4000.  The tiling
 * (64x64 px at 4 B/px, 128x64 at 2, 128x128 at 1; a level smaller than one tile is the next powers of two) is fbc_make above.  subrange: py formats.is_subrange (data + tag below 0x4000:
 * macOS puts such a target inside the constants pool at +0x5000; generator v1 gives it a pool of its own, see agx_gen1_rt_size) */
int agx_gen1_rt_size(const agx_gen1_rtfmt *f, uint32_t w, uint32_t h, agx_gen1_rtsize *out)
{
    fbc_layout L;

    if (!f || w == 0 || h == 0 || w > AGX_GEN1_MAX_DIM || h > AGX_GEN1_MAX_DIM)
        return -1;
    fbc_make(&L, w, h, f->bpp, 1);
    out->data = L.data;
    out->tag = L.meta;
    out->alloc = up32(L.data + L.meta, 0x4000);
    out->subrange = L.data + L.meta < 0x4000;
    return 0;
}

/* GG3M, py formats.ms_layout: the private multisample surface of a w x h colour target of s samples is stored stretched (w * sx, h * sy: 2x 1x2, 4x 2x2, 8x 4x2) with the tiles of agx_gen1_rt_size, the tag plane right
 * behind the data, the allocation (the container's segment) both rounded up to 0x4000.  0, or -1 for a size / count the stretched surface does not allow */
int agx_gen1_ms_size(const agx_gen1_rtfmt *f, uint32_t w, uint32_t h, uint32_t samples, agx_gen1_rtsize *out)
{
    uint32_t sx, sy;

    if (!f || !agx_msaa_count_ok(samples))
        return -1;
    agx_msaa_stretch(samples, &sx, &sy);
    if (w == 0 || h == 0 || w > AGX_GEN1_MAX_DIM / sx || h > AGX_GEN1_MAX_DIM / sy)
        return -1;
    return agx_gen1_rt_size(f, w * sx, h * sy, out);
}

int agx_gen1_linrt_size(const agx_gen1_rtfmt *f, uint32_t w, uint32_t h, uint32_t *pitch, uint64_t *alloc)
{
    agx_gen1_rtsize rs;
    uint64_t rows;

    if (!f || agx_gen1_rt_size(f, w, h, &rs) != 0)
        return -1;
    *pitch = up32(w * f->bpp, 64);
    rows = ((uint64_t)*pitch * h + 0x3fffu) & ~(uint64_t)0x3fffu;
    *alloc = rows > rs.alloc ? rows : rs.alloc;
    return 0;
}

/* the linear form of a read / store state (agx_gen1_linrt_size): dimension 2-D with layout 0, no compression marks, no tag plane, the row pitch in 16-byte units minus one where depth_m1 is */
static void linear_read_state(struct agx3_tex_state_read *t, uint32_t pitch)
{
    t->type = (enum agx3_tex_type)AGX_GEN1_TEX_TYPE_TEX2D_LINEAR;
    t->compressed_w1 = 0;
    t->compressed_w3 = 0;
    t->depth_m1 = pitch / 16u - 1u;
    t->tag = 0;
}

static void linear_write_state(struct agx3_tex_state_write *t, uint32_t pitch)
{
    t->type = (enum agx3_tex_type)AGX_GEN1_TEX_TYPE_TEX2D_LINEAR;
    t->compressed_w1 = 0;
    t->compressed_w3 = 0;
    t->depth_m1 = pitch / 16u - 1u;
    t->tag = 0;
}

int agx_gen1_rt_in_swap_window(uint64_t va, uint64_t bytes)
{
    return va >= AGX_GEN1_SWAP_VA_BASE && va < AGX_GEN1_SWAP_VA_END && bytes <= AGX_GEN1_SWAP_VA_END - va && (va & 0xffffull) == 0;
}

/* F6FIX.md Q2: a colour target at a VA of its own outside the layout VA and the swapchain window (VidMm chose it: agx-int-118 dwm's 0x6285c10000, the ladder's last step).  The pass builds with the
 * target where it is, as for the swapchain window: the PBE / tile store takes the raw 48-bit VA (the swapchain-window targets 0x1000eb80000 and the in-place buffers at 0x628.. of D.27 ran on the M5),
 * and the pools behind keep the layout's VAs, moved off any live resource by POOLFIX. 64 KB-aligned (a placed or committed resource always is). */
int agx_gen1_rt_at_own_va(uint64_t va, uint64_t bytes)
{
    return va != 0 && (va & 0xffffull) == 0 && va != AGX_GEN1_RT_VA && bytes != 0 && va + bytes > va && va + bytes <= (1ull << 48) && !agx_gen1_rt_in_swap_window(va, bytes);
}

/* depth32_float: the plane of a 4-byte colour target (py formats.zls_layout) */
int agx_gen1_depth_size(uint32_t w, uint32_t h, agx_gen1_rtsize *out)
{
    static const agx_gen1_rtfmt d32 = { AGX_DXGI_D32_FLOAT, 0, "depth32_float", 4, 0x7f };

    return agx_gen1_rt_size(&d32, w, h, out);
}

int agx_gen1_zs_class(uint32_t dxgi)
{
    switch (dxgi) {
    case AGX_DXGI_D32_FLOAT: return 1;
    case 39u:                                        /* DXGI_FORMAT_R32_TYPELESS: a D32 depth texture with an SRV (DEPTHSRV.md); bit clear: no depth class (memory-only), as before */
        return 1;
    case AGX_DXGI_D32_FLOAT_S8X24:
    case AGX_DXGI_D24_UNORM_S8_UINT:
    case 19u:                                        /* DXGI_FORMAT_R32G8X24_TYPELESS */
    case 44u:                                        /* DXGI_FORMAT_R24G8_TYPELESS */
        return 2;
    case AGX_DXGI_D16_UNORM:                         /* CAPTURE-G-GEN 10: depth16_unorm, as Metal maps D3D's D16 (MTLPixelFormatDepth16Unorm; py r_dep_d16 / r3_d16_only, rule d16_pass) */
    case 53u:                                        /* DXGI_FORMAT_R16_TYPELESS */
        return 3;
    default: return 0;
    }
}

int agx_gen1_zls_size(uint32_t dxgi, uint32_t w, uint32_t h, agx_gen1_zls *out)
{
    agx_gen1_rtsize ds, ss;
    int cls = agx_gen1_zs_class(dxgi);

    memset(out, 0, sizeof *out);
    if (cls == 3) {                                  /* py formats.zls_layout depth16_unorm: the plane of a 2-byte target (64x64: data 0x2000 + tag 0x80); py puts a plane under 16 KiB inside the
                                                      * constants pool (rule zls_subrange), the generator keeps its own allocation (as for small colour targets) */
        if (agx_gen1_rt_size(agx_gen1_rt_format(AGX_DXGI_R16_FLOAT), w, h, &ds) != 0)
            return -1;
        out->depth_data = ds.data;
        out->depth_tag = ds.tag;
        out->alloc = ds.alloc;
        return 0;
    }
    if (!cls || agx_gen1_depth_size(w, h, &ds) != 0)
        return -1;
    out->depth_data = ds.data;
    out->depth_tag = ds.tag;
    out->alloc = ds.alloc;
    if (cls == 2) {
        if (agx_gen1_rt_size(agx_gen1_rt_format(AGX_DXGI_R8_UNORM), w, h, &ss) != 0)     /* py rt_layout('stencil8'): the plane of a 1-byte target */
            return -1;
        out->stencil = 1;
        out->stencil_off = ds.alloc;
        out->stencil_data = ss.data;
        out->stencil_tag = ss.tag;
        out->alloc = up32(ds.alloc + ss.data + ss.tag, 0x4000);
    }
    return 0;
}

/* where the layout puts the depth plane when the colour target has `rt_alloc` bytes (py layout.next_va after RT_COLOR0) */
uint64_t agx_gen1_depth_va(uint32_t rt_alloc)
{
    return next_va(AGX_GEN1_RT_VA, rt_alloc);
}

/* bgra8 sRGB: no capture of the pair.  Composite of two rows that are each captured: the swizzle (read 0x60a, write 0xc6) and the code of bgra8_unorm, the sRGB tile word 0x183 and sRGB state bit of rgba8_unorm_srgb */
static const struct agx3_rule_format bgra8_srgb_rule = { "bgra8_unorm_srgb", 4, 0x00a, 0x60a, 0xc6, 1, 0x7f, 0x183, 4 };

static const struct agx3_rule_format *format_of(const agx_gen1_rtfmt *f)
{
    if (!f)
        return NULL;
    if (!strcmp(f->name, bgra8_srgb_rule.name))
        return &bgra8_srgb_rule;
    for (uint32_t i = 0; i < ext_n; i++)            /* GG3R R.3: the generated rows */
        if (f == &ext_rtf[i])
            return &ext_rule[i];
    for (uint32_t i = 0; i < AGX3_RULE_NFORMATS; i++)
        if (!strcmp(agx3_rule_formats[i].name, f->name))
            return &agx3_rule_formats[i];
    return NULL;
}

/* the four constant blocks of the attachment pool tail (py rules.py:81 attach_tail, H "copied template", Q9; one colour target, rgba8 / bgra8) */
static void fill_tex_state_write(struct agx3_tex_state_write *t, const struct agx3_rule_format *f, uint32_t w, uint32_t h, uint32_t lin_pitch, int plain);

/* GG3SPEC M.1, py rules.msaa_attach_tail (rule msaa_surface, H: r_ms2 / r_ms4 / r_ms8, r3_ms*_sr): the end-of-tile blocks of a pass that resolves: constants, 0x80 | samples at +0x878 / +0xb38, two PBE write
 * states (the multisample surface at +0x8e0, the resolve target at +0x720 / +0x9e0), their pointers, and at +0xb30 either a pointer to the start of the USC heap (resolve) or the literal 0x10100000000
 * (store and resolve: this port always stores the surface too, the data of the multisample texture stays valid for the application) */
static int sc_res_nocomp(const g1 *g)
{
    return g->sc->rt[0].ms.res_nocomp != 0;
}

/* MSTYPE: the resolve's own sRGB-ness.  A typeless resolve reads and writes the storage as ResolveSubresource's Format, which can differ from the pass's view (sRGB RTV over a UNORM texture and the reverse);
 * the pass keeps its tile format, the destination's write state (w3 b29) and the resolve record groups (+0x84c bit 24) follow the resolve format (ms.res_dxgi).  Without AGX_GG_TYPELESS, or with
 * res_dxgi 0 / not a colour format of the generator: the pass format's own */
static int res_srgb(const g1 *g, uint32_t j, const struct agx3_rule_format *fj)
{
    const agx_gen1_rtfmt *rf;
    const struct agx3_rule_format *fm;

    if (!g->sc->rt[j].ms.res_dxgi)
        return fj->srgb ? 1 : 0;
    rf = agx_gen1_rt_format(g->sc->rt[j].ms.res_dxgi);
    fm = rf ? format_of(rf) : NULL;
    return fm ? (fm->srgb ? 1 : 0) : (fj->srgb ? 1 : 0);
}

/* MSTYPE: the resolve destination's write state of target j.  A plain destination (ms.res_nocomp, a PixelFormatView-usage texture under TYPELESS2) is Apple's uncompressed write-state form (G6DEC 4 / g6_view_*):
 * w1 b29 / w3 b31 clear and no tag, the PBE resolve block unchanged; the data plane keeps the compressed allocation's size (the tag plane is unused) */
static void fill_res_state(const g1 *g, uint32_t j, const struct agx3_rule_format *fj, struct agx3_tex_state_write *srs)
{
    const int plain = (agx_gg_bits() & AGX_GG_TYPELESS2) != 0 && g->sc->rt[j].ms.res_nocomp != 0;

    fill_tex_state_write(srs, fj, g->width, g->height, 0, plain);
    srs->srgb = res_srgb(g, j, fj);
    srs->base = rva(g, rt_role(j));
    srs->tag = plain ? 0 : rva(g, rt_role(j)) + (j ? g->data_j[j] : g->data_bytes);
}

static int put_attach_tail_ms(g1 *g)
{
    static const struct { uint32_t off; const char *hex; } blk[] = {
        { 0x8bc, "ffffffff" }, { 0x8c8, "ffffffffffffffffffffffffffffffffffffffffffffffff" },
        { 0xb7c, "ffffffff000000000000000000000000" }, { 0xe49, "800600008006000000006000000000008006" } };
    uint8_t b[64], ms_state[32], rs_state[32];
    uint32_t w[8], k, j, hw;
    uint64_t q;
    const uint32_t n = g->ncolor;
    const int stonly = msstore_shape(g);
    static const uint32_t rec_base[4] = { 0x82c, 0x84c, 0xaec, 0xb0c };   /* the record groups: (MS, resolve) of the first and of the second block, 4 bytes per target (G3DEC 5) */
    static const uint32_t off_base[4] = { 0x880, 0x8a0, 0xb40, 0xb60 };     /* the byte offsets of targets 1..n-1 in the tile, one list per group */

    for (k = 0; k < sizeof blk / sizeof blk[0]; k++) {
        const size_t len = strlen(blk[k].hex) / 2;

        for (j = 0; j < len; j++) {                 /* hex digits, no scanf (cl's CRT warning is an error) */
            const char c1 = blk[k].hex[2 * j], c2 = blk[k].hex[2 * j + 1];

            b[j] = (uint8_t)(((c1 <= '9' ? c1 - '0' : c1 - 'a' + 10) << 4) | (c2 <= '9' ? c2 - '0' : c2 - 'a' + 10));
        }
        if (put(g, R_ATTACH, blk[k].off, b, len, "MSAA attachment tail block") || fixed(g, R_ATTACH, blk[k].off, (uint32_t)len, "MSAA attach tail"))
            return -1;
    }
    for (k = 0; k < 4; k++) {                       /* (0, tile word & 0x1f, texture type 4 = Tex2DMS for the MS groups / 2 = Tex2D for the resolve groups, 4 * components) per target; 1x rgba8: 00 03 04 10 / 00 03 02 10 */
        for (j = 0; j < n; j++) {
            const struct agx3_rule_format *fj = j ? g->fmtj[j] : g->fmt;
            uint8_t rec[4];

            if (stonly && (k & 1) && !g->res_j[j])   /* MSSTORE (g10_ms4_x3_sar_st +0x850 / +0x854 / +0xb10 / +0xb14 = 0): a store-only target has no resolve record */
                continue;

            rec[0] = 0;
            rec[1] = (uint8_t)(fj->tile_word & 0x1f);
            rec[2] = (k & 1) ? 0x02 : 0x04;
            rec[3] = (uint8_t)(4 * fj->ncomp);
            if ((k & 1) && res_srgb(g, j, fj))       /* MSAAFIX5 (G6DEC M2, g6_ms4_res640_srgb): the resolve groups of an sRGB target: 0x10020300 -> 0x11020300 (bit 24) */
                rec[3] |= 1u;
            if (put(g, R_ATTACH, rec_base[k] + 4 * j, rec, 4, "MSAA attachment tail record") || fixed(g, R_ATTACH, rec_base[k] + 4 * j, 4, "MSAA attach tail"))
                return -1;
        }
        for (j = 1; j < n; j++) {
            uint8_t o[4];

            if (stonly && (k & 1) && !g->res_j[j])   /* MSSTORE (+0x8a0 / +0x8a4 / +0xb60 / +0xb64 = 0) */
                continue;
            o[0] = (uint8_t)g->toff[j]; o[1] = o[2] = o[3] = 0;
            if (put(g, R_ATTACH, off_base[k] + 4 * (j - 1), o, 4, "MSAA attachment tail offset") || fixed(g, R_ATTACH, off_base[k] + 4 * (j - 1), 4, "MSAA attach tail"))
                return -1;
        }
    }
    memset(b, 0, 16);
    q = rva(g, R_ATTACH) + 0x828;                   /* +0x820: a pointer to ATTACH + 0x828, +0x8c0: to +0x8e0, +0xae0: to +0xae8 */
    for (j = 0; j < 8; j++)
        b[j] = (uint8_t)(q >> (8 * j));
    if (put(g, R_ATTACH, 0x820, b, 8, "MSAA attachment tail pointer") || fixed(g, R_ATTACH, 0x820, 8, "MSAA attach tail"))
        return -1;
    q = rva(g, R_ATTACH) + 0x8e0;
    for (j = 0; j < 8; j++)
        b[j] = (uint8_t)(q >> (8 * j));
    if (put(g, R_ATTACH, 0x8c0, b, 8, "MSAA attachment tail pointer") || fixed(g, R_ATTACH, 0x8c0, 8, "MSAA attach tail"))
        return -1;
    q = rva(g, R_ATTACH) + 0xae8;
    for (j = 0; j < 8; j++)
        b[j] = (uint8_t)(q >> (8 * j));
    if (put(g, R_ATTACH, 0xae0, b, 8, "MSAA attachment tail pointer") || fixed(g, R_ATTACH, 0xae0, 8, "MSAA attach tail"))
        return -1;
    memset(b, 0, 8);
    /* +0x874: (target mask, 0, 0, 0, the halfword (tile bytes / 8) << 7 | samples, 0x40); 2 x rgba8 4x: 03 .. 84 00 40; G4A M1 (g4_f16x2_ms4_cr C): 2 x rgba16f 4x: 03 .. 04 01 40 (the MRT8 halfword rule;
     * 0x80 | samples up to 8 bytes) */
    hw = (tile_bpp(g) / 8u) << 7 | g->ms;
    b[0] = (uint8_t)((1u << n) - 1u); b[4] = (uint8_t)hw; b[5] = (uint8_t)(hw >> 8); b[6] = 0x40;
    if (put(g, R_ATTACH, 0x874, b, 7, "MSAA attachment tail") || fixed(g, R_ATTACH, 0x874, 7, "MSAA attach tail"))
        return -1;
    b[0] = (uint8_t)hw; b[1] = (uint8_t)(hw >> 8); b[2] = 0x40;                       /* +0xb38 */
    if (put(g, R_ATTACH, 0xb38, b, 3, "MSAA attachment tail") || fixed(g, R_ATTACH, 0xb38, 3, "MSAA attach tail"))
        return -1;
    memset(b, 0, 8);
    if (g->msres) {                                  /* store-and-resolve: the literal (+0xb34 the store flag 1, +0xb35 the target mask); resolve only would be a q64 to the USC heap base (r_ms4; not built here) */
        b[4] = 0x01; b[5] = (uint8_t)((1u << n) - 1u);
        if (stonly) {                                /* MSSTORE (g10_ms4_x3_sar_st +0xb34 = 07 01): the store mask (all targets), then the resolve mask (the resolving targets) */
            uint32_t rm = 0;

            for (j = 0; j < n; j++)
                rm |= g->res_j[j] ? 1u << j : 0u;
            b[4] = (uint8_t)((1u << n) - 1u); b[5] = (uint8_t)rm;
        }
    }
    if (put(g, R_ATTACH, 0xb30, b, 8, "MSAA attachment tail") || fixed(g, R_ATTACH, 0xb30, 8, "MSAA attach tail"))
        return -1;
    for (j = 0; j < n; j++) {                       /* the PBE write states: target j's multisample surface at +0x8e0 + 0x20 j, its resolve target at +0x720 + 0x20 j and +0x9e0 + 0x20 j */
        const struct agx3_rule_format *fj = j ? g->fmtj[j] : g->fmt;
        struct agx3_tex_state_write sms, srs;

        memset(&sms, 0, sizeof sms);
        memset(&srs, 0, sizeof srs);
        fill_tex_state_write(&sms, fj, g->width, g->height, 0, 0);
        sms.type = AGX3_TEX_TYPE_TEX2_DMS;
        sms.sample_code = agx_msaa_code(g->ms);
        sms.base = rva(g, ms_role(j));
        sms.tag = rva(g, ms_role(j)) + g->ms_data_j[j];
        fill_res_state(g, j, fj, &srs);              /* MSAAFIX5 (G6DEC M2): the resolve destination's write state has the sRGB bit (w3 bit 29: 0xa0000010); the multisample surface's has none.  MSTYPE: by the resolve format, plain when uncompressed */
        for (k = 0; k < 8; k++)
            w[k] = 0;
        agx3_tex_state_write_pack(w, &sms);
        pack_words_to(ms_state, w, 8);
        agx3_tex_state_write_pack(w, &srs);
        pack_words_to(rs_state, w, 8);
        if (put(g, R_ATTACH, 0x8e0 + 0x20 * j, ms_state, 32, "MSAA multisample surface state") || fixed(g, R_ATTACH, 0x8e0 + 0x20 * j, 32, "MSAA attach tail"))
            return -1;
        if (stonly && !g->res_j[j])                  /* MSSTORE (+0x740.. / +0xa00.. = 0 in g10_ms4_x3_sar_st): no resolve target state for a store-only target */
            continue;
        if (put(g, R_ATTACH, 0x720 + 0x20 * j, rs_state, 32, "MSAA resolve target state") || fixed(g, R_ATTACH, 0x720 + 0x20 * j, 32, "MSAA attach tail") ||
            put(g, R_ATTACH, 0x9e0 + 0x20 * j, rs_state, 32, "MSAA resolve target state") || fixed(g, R_ATTACH, 0x9e0 + 0x20 * j, 32, "MSAA attach tail"))
            return -1;
    }
    return 0;
}

static int put_attach_tail(g1 *g)
{
    uint8_t b1[16], b2[16] = { 0x01, 0x00, 0x00, 0x00, 0x81, 0x00, 0x40, 0x00, 0, 0, 0, 0, 0, 0, 0, 0 };
    static const uint8_t b3[16] = { 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    static const uint8_t b4[18] = { 0x80, 0x06, 0x00, 0x00, 0x80, 0x06, 0x00, 0x00, 0x00, 0x00, 0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x06 };
    uint64_t q;
    static const uint8_t b1t[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x03, 0x02, 0x10 };

    /* py: b1 = 8 zero bytes + 00 00 00 00 00 03 02 10, byte 13 = tile format word & 0x1f, byte 15 = 4 * components; the first 8 bytes = a q64 site to ATTACH+0x828 */
    memcpy(b1, b1t, sizeof b1);
    b1[13] = (uint8_t)(g->fmt->tile_word & 0x1f);
    b1[15] = (uint8_t)(4 * g->fmt->ncomp);
    if (g->rtv && g->rtv->layered_n > 1u)           /* LAYERED4 LAYERPASS (g8_layer_vs_rgba32f attach +0x82e = 3: the low nibble of the Tex2DArray type 0x23; 2 = Tex2D, 4 = Tex2DMS) */
        b1[14] = 0x03;
    q = rva(g, R_ATTACH) + 0x828;
    for (int k = 0; k < 8; k++)
        b1[k] = (uint8_t)(q >> (8 * k));
    if (g->fmt->bpp == 16) {                        /* py: 16-byte formats carry 01 01 at +4 / +5 of the second block; not reachable here (rgba8 / bgra8 only) */
        b2[4] = 1;
        b2[5] = 1;
    }
    if (g->ms && g->msres)                          /* G3FB I7: the MSAA tail covers 1..n targets (G3DEC 5) */
        return put_attach_tail_ms(g);
    if (g->ncolor > 1) {
        /* py rules.attach_tail, rule mrt_attachments (H, r_mrt4, r_mrt4_f16): one 4-byte record (word, 02, 4 * components, 00) per target from +0x82d, the target mask at +0x874,
         * (01, log2(total bytes / 8), 40) at +0x878 instead of (0x81, 00, 40), the byte offset i * bpp of target i at +0x880 + 4 * (i - 1).  CAPTURE-G-GEN 10: any count 2..8 (H beyond four:
         * the second block grows past its 0x18 bytes for five or more targets; total = the tile bytes per pixel, a power of two) */
        uint8_t m1[16 + 4 * G1_MAX_RT], m2[12 + 4 * G1_MAX_RT];
        const uint32_t n = g->ncolor, l1 = 16 + 4 * n, l2 = 12 + 4 * (n - 1) > 0x18 ? 12 + 4 * (n - 1) : 0x18;
        uint32_t ti, tot = tile_bpp(g) / 8, lg = 0;

        while ((2u << lg) <= tot)
            lg++;
        memset(m1, 0, sizeof m1);
        memset(m2, 0, sizeof m2);
        for (int k = 0; k < 8; k++)
            m1[k] = (uint8_t)(q >> (8 * k));
        for (ti = 0; ti < n; ti++) {
            m1[13 + 4 * ti] = (uint8_t)(g->fmtj[ti]->tile_word & 0x1f);
            m1[14 + 4 * ti] = 0x02;
            m1[15 + 4 * ti] = (uint8_t)(4 * g->fmtj[ti]->ncomp);
        }
        m2[0] = (uint8_t)((1u << n) - 1u);
        m2[4] = 0x01;
        m2[5] = (uint8_t)lg;
        const uint32_t hw = (tile_bpp(g) / 8u) << 7 | 1u;

        m2[4] = (uint8_t)hw;
        m2[5] = (uint8_t)(hw >> 8);
        m2[6] = 0x40;
        for (ti = 1; ti < n; ti++)
            m2[12 + 4 * (ti - 1)] = (uint8_t)g->toff[ti];
        if (put(g, R_ATTACH, 0x820, m1, l1, "attachment descriptor template (several targets)") || put(g, R_ATTACH, 0x874, m2, l2, "attachment descriptor template (several targets)") ||
            put(g, R_ATTACH, 0x8bc, b3, 16, "attachment descriptor template") || put(g, R_ATTACH, 0xb89, b4, 18, "attachment descriptor template"))
            return -1;
        return fixed(g, R_ATTACH, 0x820, l1, "attach tail") || fixed(g, R_ATTACH, 0x874, l2, "attach tail") || fixed(g, R_ATTACH, 0x8bc, 0x10, "attach tail") ||
               fixed(g, R_ATTACH, 0xb89, 0x12, "attach tail");
    }
    if (g->ms && !g->msres) {                       /* GG3M rule msaa_store_only (r3_ms4_store): the one-target tail with the texture type 4 (Tex2DMS) at +0x82e and 0x80 | samples at +0x878 */
        b1[14] = 0x04;
        b2[4] = (uint8_t)(0x80u | g->ms);
    }
    if (g->ms && g->msres)
        return put_attach_tail_ms(g);
    if (put(g, R_ATTACH, 0x820, b1, 16, "attachment descriptor template") || put(g, R_ATTACH, 0x874, b2, 16, "attachment descriptor template") ||
        put(g, R_ATTACH, 0x8bc, b3, 16, "attachment descriptor template") || put(g, R_ATTACH, 0xb89, b4, 18, "attachment descriptor template"))
        return -1;
    return fixed(g, R_ATTACH, 0x820, 0x10, "attach tail") || fixed(g, R_ATTACH, 0x874, 0x10, "attach tail") || fixed(g, R_ATTACH, 0x8bc, 0x10, "attach tail") ||
           fixed(g, R_ATTACH, 0xb89, 0x12, "attach tail");
}

/* GG3SPEC R.1 / 1.3: the fields of a subresource view (agx_rtview_wstate: the five r3_rt_* captures).  The read state of the attach sets and the Load pass takes the same fields (r3_rt_mip1's compact read state:
 * level 1 in bits 172..175, multi_level, levels_m1 = the level); the read state has no slice_view field (bit 122 lies inside its depth_m1): UNPROVEN, probe P-R1 */
static void rtv_patch_w(const agx_rtview *v, struct agx3_tex_state_write *t)
{
    agx_rtview_wstate ws;

    if (!v || !v->on)
        return;
    agx_rtview_wfields(v, &ws);
    /* LAYERED2 (RTV3DTYPE2D, retired): a 3-D plane RTV keeps the 2-D state type (the Tex3D type writes nothing on hardware) */
    t->multi_level = ws.multi_level != 0;
    t->zero_014_b12 = ws.level;
    t->levels_m1 = ws.levels_m1;
    t->unk_00c_b26 = ws.slice_view;
    t->depth_m1 = ws.depth_m1;
    t->width_m1 = ws.width_m1;
    t->height_m1 = ws.height_m1;
    if (v->layered_n > 1u) {   /* LAYERED4 LAYERPASS (g8_layer_vs_rgba32f / g9_layer_vs_level1: type 0x23, depth_m1 = n - 1; hardware stage 0 proved the state lands slice 0) */
        t->type = AGX3_TEX_TYPE_TEX2_D_ARRAY;
        t->depth_m1 = v->layered_n - 1u;
    }
}

static void rtv_patch_r(const agx_rtview *v, struct agx3_tex_state_read *t)
{
    agx_rtview_wstate ws;

    if (!v || !v->on)
        return;
    agx_rtview_wfields(v, &ws);
    /* LAYERED2 (RTV3DTYPE2D, retired): a 3-D plane RTV keeps the 2-D state type (the Tex3D type writes nothing on hardware) */
    t->multi_level = ws.multi_level != 0;
    t->unk_014_b12 = ws.level;
    t->levels_m1 = ws.level;
    t->depth_m1 = ws.depth_m1;
    t->width_m1 = ws.width_m1;
    t->height_m1 = ws.height_m1;
}

/* the base / tag addresses of target 0's states: the allocation base (+ the slice) and the tag plane (+ the slice's tag) */
static void rt0_addrs(const g1 *g, uint64_t *base, uint64_t *tag)
{
    if (g->ms) {                                    /* GG3M rule msaa_surface: the D1 sets and the PBE store state describe the private multisample surface (data, then its tag plane) */
        *base = rva(g, R_MS0);
        *tag = *base + g->ms_data;
        return;
    }
    *base = rva(g, R_RT0) + (g->rtv ? g->rtv->base_off : 0);
    *tag = g->rt_pitch || g->rt_plain ? 0 : rva(g, R_RT0) + (g->rtv ? g->rtv->tag_off : g->data_bytes);   /* DISPLAY.md 12.9 / D.29: a linear or plain target has no tag plane */
}

static int rtv_whole_state(const struct agx3_rule_format *f, const agx_rtview *v, uint32_t first, uint32_t last, uint64_t alloc_va, struct agx3_tex_state_read *rs);

/* MRTVIEW: the base / tag addresses of colour target j >= 1 (a view: the slice's base and tag, like rt0_addrs) */
static void rtj_addrs(const g1 *g, uint32_t j, uint64_t *base, uint64_t *tag)
{
    const agx_rtview *v = g->rtv_j[j];

    *base = rva(g, rt_role(j)) + (v ? v->base_off : 0);
    *tag = g->rt_plain ? 0 : rva(g, rt_role(j)) + (v ? v->tag_off : g->data_j[j]);
}

static void fill_tex_state_read(struct agx3_tex_state_read *t, const struct agx3_rule_format *f, uint32_t w, uint32_t h, uint32_t lin_pitch, int plain)
{
    /* py rules.read_state (P ref 5.9) of a 2-D, 1-level, 1-sample compressed render-target texture, the D1 sets' form (sRGB = word 3 bit 12) */
    t->type = AGX3_TEX_TYPE_TEX2_D;
    t->format_hi = f->tex_code >> 8;
    t->format_lo = f->tex_code & 0xff;
    t->width_m1 = w - 1;
    t->height_m1 = h - 1;
    t->compressed_w1 = 1;
    t->compressed_w3 = 1;
    t->swz_r = (enum agx3_swizzle3)(f->read_swz & 7);
    t->swz_g = (enum agx3_swizzle3)((f->read_swz >> 3) & 7);
    t->swz_b = (enum agx3_swizzle3)((f->read_swz >> 6) & 7);
    t->swz_a = (enum agx3_swizzle3)((f->read_swz >> 9) & 7);
    if (f->srgb)
        t->unk_00c_b12 = 1;
    if (plain)                                       /* D3D11-PATH D.29: a target under 16 px a side is plain twiddled (FBC_UNCOMP's form, hardware fact: the marks cleared, no tag) */
        t->compressed_w1 = t->compressed_w3 = 0;
    if (lin_pitch)                                   /* DISPLAY.md 12.9: the linear target (LinearRT) */
        linear_read_state(t, lin_pitch);
}

static void fill_tex_state_write(struct agx3_tex_state_write *t, const struct agx3_rule_format *f, uint32_t w, uint32_t h, uint32_t lin_pitch, int plain)
{
    /* py rules.write_state (P): the PBE store state, 8-bit write swizzle, no sRGB bit */
    t->type = AGX3_TEX_TYPE_TEX2_D;
    t->format_hi = f->tex_code >> 8;
    t->format_lo = f->tex_code & 0xff;
    t->width_m1 = w - 1;
    t->height_m1 = h - 1;
    t->srgb = 0;
    t->compressed_w1 = 1;
    t->compressed_w3 = 1;
    t->swz_r = (enum agx3_swizzle2)(f->write_swz & 3);
    t->swz_g = (enum agx3_swizzle2)((f->write_swz >> 2) & 3);
    t->swz_b = (enum agx3_swizzle2)((f->write_swz >> 4) & 3);
    t->swz_a = (enum agx3_swizzle2)((f->write_swz >> 6) & 3);
    if (plain)                                       /* D3D11-PATH D.29: plain twiddled store (hardware fact: the PBE stores plain Morton pixels with the marks cleared) */
        t->compressed_w1 = t->compressed_w3 = 0;
    if (lin_pitch)                                   /* DISPLAY.md 12.9: the linear target (LinearRT) */
        linear_write_state(t, lin_pitch);
}

/* GG2SPEC A.2 item 4 (rule nocolour_attach, py build.py _attach_sets_nocolour): ONE attachment set (AttachSet0, no texture state) at D1 +0, no second set, no store set, the one tail block at +0x301 */
static int build_attach_nocolour(g1 *g, uint32_t *d0_off_out)
{
    static const uint8_t tail[18] = { 0x80, 0x06, 0x00, 0x00, 0x80, 0x06, 0x00, 0x00, 0x00, 0x00, 0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x06 };   /* rules.nocolour_attach_tail */
    struct agx3_attach_set0 s;
    uint32_t w[AGX3_ATTACH_SET0_LENGTH / 4], set_off, d0_off;
    uint8_t buf[AGX3_ATTACH_SET0_LENGTH];

    if (reserve(g, R_ATTACH, 0x300, 1, &set_off, "attach set") || set_off != 0)
        return g_fail(g, "attach set 0 is not at +0");
    agx3_rule_default_attach_set0(&s);
    s.tex_list_va = rva(g, R_ATTACH) + 0x20;
    s.second_list_va = rva(g, R_ATTACH) + 0x120;
    s.sampler_0.max_lod = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_MAX_LOD;       /* rules.ATTACH_SAMPLERS */
    s.sampler_0.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_PIXEL_COORDS;
    s.sampler_0.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_COMPARE_UNK;
    s.sampler_1.wrap_s = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_S;
    s.sampler_1.wrap_t = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_T;
    s.sampler_1.wrap_r = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_R;
    s.sampler_1.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_PIXEL_COORDS;
    s.sampler_1.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_COMPARE_UNK;
    s.unk_160 = rva(g, R_ATTACH) + 0x168;
    s.target_mask_word.size_class = AGX3_RULE_NOCOLOUR_ATTACH_SET_TARGET_MASK_WORD_SIZE_CLASS;
    s.target_mask_word.unk_000_b19 = AGX3_RULE_NOCOLOUR_ATTACH_SET_TARGET_MASK_WORD_UNK_000_B19;
    agx3_attach_set0_pack(w, &s);
    pack_words_to(buf, w, AGX3_ATTACH_SET0_LENGTH / 4);
    if (put(g, R_ATTACH, 0, buf, AGX3_ATTACH_SET0_LENGTH, "D1 set (no colour)") || put(g, R_ATTACH, 0x301, tail, sizeof tail, "attachment descriptor template (no colour)") ||
        fixed(g, R_ATTACH, 0x301, sizeof tail, "attach tail"))
        return -1;
    if (reserve(g, R_DESC, d0_bytes(g->pp), 1, &d0_off, "D0 descriptor pool"))   /* CAPIMPL: the D0 table reaches D0 + 0x120; CAPIMPL2: the vertex arrays behind it */
        return -1;
    *d0_off_out = d0_off;
    return 0;
}

/* G7IMPLB1 I1 (AGX_GG_INTRT): Apple stores the clear colour of a 32-bit integer target as the raw u32 / i32 (g7_rt_rgba32uint: 70 90 110 130 = 0x46 0x5a 0x6e 0x82; rgba32sint: -70 = 0xffffffba),
 * not as float bits.  The scene carries ClearRenderTargetView's floats: converted by truncation, clamped to the u32 / i32 range, NaN = 0.  Any other target keeps the float bits */
static uint32_t clear_word(const g1 *g, uint32_t j, uint32_t c)
{
    const float f = g->sc->rt[j].clear_rgba[c];
    const agx_fmt *fm = NULL;   /* MSAADEC203 experiment X (INTRT without ALULINK): dead once ALULINK is unconditional (GGRETIRE3) */
    uint32_t b;

    /* FEATURES N2 (nvprobe A1 / nv2 S13): an 8-bit unsigned integer target takes the clear value as float -> uint by truncation, saturated to 255 (100.0 -> 100; the float bits saturated to 0xff before) */
    const agx_fmt *f8 = agx_fmt_get(g->sc->rt[j].dxgi_format);

    if (f8 && (!strcmp(f8->name, "R8_UINT") || !strcmp(f8->name, "R8G8_UINT") || !strcmp(f8->name, "R8G8B8A8_UINT")))
        return f != f || f <= 0.0f ? 0u : f >= 255.0f ? 255u : (uint32_t)f;
    if (fm && !strncmp(fm->name, "R32", 3)) {
        if (strstr(fm->name, "_UINT"))
            return f != f || f <= 0.0f ? 0u : f >= 4294967296.0f ? 0xffffffffu : (uint32_t)f;
        if (strstr(fm->name, "_SINT"))
            return f != f ? 0u : f <= -2147483648.0f ? 0x80000000u : f >= 2147483648.0f ? 0x7fffffffu : (uint32_t)(int32_t)f;
    }
    memcpy(&b, &f, 4);
    return b;
}

static int build_attach_and_desc(g1 *g, uint32_t *d0_off_out)
{
    uint8_t buf[0x300];
    uint32_t w[256], off, i, j, set_off[2], store_off, d0_off;
    uint64_t rt_base, rt_tag;
    float clr[4];

    rt0_addrs(g, &rt_base, &rt_tag);
    for (j = 0; j < 4; j++) {
        const uint32_t cbits = g->ld_mask & 1u ? 0u : clear_word(g, 0, j);   /* G7IMPLB1 I1: raw integer bits of a 32-bit uint / sint target (INTRT), else the float bits as before */

        memcpy(&clr[j], &cbits, 4);
    }
    /* G3FA I4: a loaded target has no clear colour (g3_rgba8_l_c: target 0's is zero) */            /* py rules.attach_clear: the colour as given (non-integer formats) */
    /* py :1224-1229 attach sets at +0 and +0x300, the store set at +0x600 (P / C) */
    for (i = 0; i < 2; i++) {
        if (reserve(g, R_ATTACH, 0x300, 1, &set_off[i], "attach set"))
            return -1;
        if (set_off[i] != i * 0x300)
            return g_fail(g, "attach set %u is not at +0x%x", i, i * 0x300);
    }
    if (reserve(g, R_ATTACH, 0x20 + 0x20 * g->ncolor, 1, &store_off, "store set") || store_off != 0x600)
        return g_fail(g, "store set not at +0x600");
    if (put_attach_tail(g))
        return -1;
    for (i = 0; i < 2; i++) {
        struct agx3_attach_set1 s;
        uint32_t base = set_off[i];

        agx3_rule_default_attach_set1(&s);
        s.tex_list_va = rva(g, R_ATTACH) + base + 0x20;
        s.second_list_va = rva(g, R_ATTACH) + base + 0x120;
        fill_tex_state_read(&s.tex[0], g->fmt, g->width, g->height, g->rt_pitch, g->rt_plain);
        rtv_patch_r(g->rtv, &s.tex[0]);
        if (g->rtv && g->rtv->layered_n > 1u && rtv_whole_state(g->fmt, g->rtv, g->rtv->level, g->rtv->level, rva(g, R_RT0), &s.tex[0]))   /* LAYERED4: Apple's layered pass reads the whole-array state (f6888e23 ...) */
            return g_fail(g, "the whole-array read state of the layered view is not built");
        s.tex[0].base = rt_base;
        s.tex[0].tag = rt_tag;
        if (g->ms) {                                  /* GG3M rule msaa_surface: the D1 sets describe the multisample surface (Tex2DMS, sample code) */
            s.tex[0].type = AGX3_TEX_TYPE_TEX2_DMS;
            s.tex[0].sample_code = agx_msaa_code(g->ms);
        }
        /* py rules.ATTACH_SAMPLERS (P / H / U) */
        s.sampler_0.max_lod = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_MAX_LOD;
        s.sampler_0.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_PIXEL_COORDS;
        s.sampler_0.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_COMPARE_UNK;
        s.sampler_1.wrap_s = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_S;
        s.sampler_1.wrap_t = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_T;
        s.sampler_1.wrap_r = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_R;
        s.sampler_1.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_PIXEL_COORDS;
        s.sampler_1.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_COMPARE_UNK;
        s.unk_160 = rva(g, R_ATTACH) + base + 0x168;
        s.unk_168 = i == 0 ? AGX3_RULE_ATTACH_SET0_UNK_168 : AGX3_RULE_ATTACH_SET1_UNK_168;   /* py :1262-1267: 2 per target; set 1 adds the target mask at bit 24 */
        if (g->rtv && g->rtv->layered_n > 1u)          /* LAYERED5: +0x168 / +0x468 bit 16 + target = the target's array flag (C: 0x10002 in g8_layer_vs_rgba32f / g8_layer_vs_rgba8 / g9_layer_vs_level1 / g8_layer_slice, 0x2 in every Tex2D pass, 0x2000a = bit 17 for the array view on target 1 of g8_mrt_view1, 0x3 Tex3D) */
            s.unk_168 |= 1u << 16;
        if (i == 0)
            s.target_mask_copy = AGX3_RULE_ATTACH_SET0_TARGET_MASK_COPY;
        for (j = 0; j < 4; j++)
            s.clear_colour[j] = clr[j];              /* py :1272-1275 rule clear_colour (P) */
        s.target_mask_word.target_mask = 1;          /* py ATTACH_COMMON, skipping unk_1f0 (set below) */
        s.target_mask_word.size_class = AGX3_RULE_ATTACH_COMMON_TARGET_MASK_WORD_SIZE_CLASS;
        if (g->fmt->bpp >= 16)                       /* py build.py:835 rule ta_clear_formats: size class of the colour bytes per pixel, 16 bytes -> 2 (<= 8 bytes: the common 1) */
            s.target_mask_word.size_class = g->fmt->bpp / 8;
        s.unk_1f0[0] = AGX3_RULE_ATTACH_COMMON_UNK_1F0_0;
        s.unk_1f0[3] = AGX3_RULE_ATTACH_COMMON_UNK_1F0_3;
        s.tile_format[0].tile_format = g->fmt->tile_word & 0xff;     /* py :1283-1288 rule ta_clear_formats / mrt_attachments */
        s.tile_format[0].tile_slot = 0x40u + g->toff[0] / 4;
        if (g->fmt->tile_word >> 8)
            s.tile_format[0].unk_000_b8 = g->fmt->tile_word >> 8;
        if (g->ncolor > 1) {
            /* rule mrt_attachments (H, r_mrt4, py build.py _attach_sets_colour): target mask (1 << n) - 1 in the mask word and (set 0) its copy, 2 per target in 2-bit fields of +0x168 (set 1 adds the
             * mask at bit 24), the size class of the tile bytes per pixel */
            const uint32_t mask = (1u << g->ncolor) - 1u;

            s.target_mask_word.target_mask = mask;
            if (i == 0)
                s.target_mask_copy = mask;
            s.unk_168 = i == 1 ? (mask & ~g->ld_mask) << 24 : 0u;
            for (j = 0; j < g->ncolor; j++)
                s.unk_168 |= 2u << (2 * j);
            if (g->mixed && i == 1)
                s.target_mask_copy = g->ld_mask;     /* G3FA I4 (g3_rgba8_l_c): +0x16c of the background set = the load mask, bits 24.. of +0x168 = the clear mask; the partial set (above) reloads every target */
            if (tile_bpp(g) >= 16)
                s.target_mask_word.size_class = tile_bpp(g) / 8;   /* a 4-bit field since G3FA (8 at 64 B) */
        }
        if (g->ms)
            s.target_mask_word.msaa_code = agx_msaa_target_mask(g->ms);
        agx3_attach_set1_pack(w, &s);
        for (j = 1; j < g->ncolor; j++) {
            /* CAPTURE-G-GEN 10: target j's pieces at the places the AttachSet4 layout has for target 0..3, continued with the same stride to eight targets (H beyond four: the 0x300-byte set
             * holds exactly eight: texture states +0x20 + 0x20 j up to +0x120, clear colours +0x170 + 0x10 j up to +0x1f0, the 1.0 pair at +0x1f0 + 0x18 j up to +0x2b0, tile formats
             * +0x2d0 + 4 j up to the mask word at +0x2f0) */
            struct agx3_tex_state_read t;
            struct agx3_tile_format tf;
            const float one = 1.0f;
            const int r = rt_role(j);

            memset(&t, 0, sizeof t);
            fill_tex_state_read(&t, g->fmtj[j], g->width, g->height, 0, g->rt_plain);
            rtj_addrs(g, j, &t.base, &t.tag);
            if (g->rtv_j[j]) {                        /* MRTVIEW (g8_mrt_view1 C): an array / 3-D view reads the whole allocation (Tex2DArray over every layer), a plain 2-D one carries the level fields */
                const agx_rtview *vj = g->rtv_j[j];

                if (vj->type3d || vj->layers > 1) {
                    if (rtv_whole_state(g->fmtj[j], vj, vj->level, vj->level, rva(g, r), &t))
                        return g_fail(g, "the whole-allocation read state of colour target %u's view is not built", j);
                } else
                    rtv_patch_r(vj, &t);
            }
            if (g->ms) {                              /* G3FB I7: the multisample surface of target j (Tex2DMS, sample code) */
                t.base = rva(g, ms_role(j));
                t.tag = t.base + g->ms_data_j[j];
                t.type = AGX3_TEX_TYPE_TEX2_DMS;
                t.sample_code = agx_msaa_code(g->ms);
            }
            agx3_tex_state_read_pack(w + (0x20 + 0x20 * j) / 4, &t);
            for (uint32_t c = 0; c < 4; c++) {
                const uint32_t cc = (g->ld_mask >> j) & 1u ? 0u : clear_word(g, j, c);

                memcpy(&w[(0x170 + 0x10 * j) / 4 + c], &cc, 4);
            }
            memcpy(&w[(0x1f0 + 0x18 * j) / 4], &one, 4);
            memcpy(&w[(0x1f0 + 0x18 * j) / 4 + 3], &one, 4);
            memset(&tf, 0, sizeof tf);
            tf.tile_format = g->fmtj[j]->tile_word & 0xff;
            tf.tile_slot = 0x40u + g->toff[j] / 4;
            if (g->fmtj[j]->tile_word >> 8)
                tf.unk_000_b8 = g->fmtj[j]->tile_word >> 8;
            agx3_tile_format_pack(w + (0x2d0 + 4 * j) / 4, &tf);
        }
        pack_words_to(buf, w, AGX3_ATTACH_SET1_LENGTH / 4);
        if (put(g, R_ATTACH, base, buf, AGX3_ATTACH_SET1_LENGTH, "D1 set"))
            return -1;
    }
    {
        struct agx3_store_set1 ss;

        agx3_rule_default_store_set1(&ss);
        ss.write_list_va = rva(g, R_ATTACH) + store_off + 0x20;
        fill_tex_state_write(&ss.write_state[0], g->fmt, g->width, g->height, g->rt_pitch, g->rt_plain);
        rtv_patch_w(g->rtv, &ss.write_state[0]);
        ss.write_state[0].base = rt_base;
        ss.write_state[0].tag = rt_tag;
        if (g->ms) {
            ss.write_state[0].type = AGX3_TEX_TYPE_TEX2_DMS;
            ss.write_state[0].sample_code = agx_msaa_code(g->ms);
        }
        agx3_store_set1_pack(w, &ss);
        for (j = 1; j < g->ncolor; j++) {   /* rule mrt_attachments: the PBE store state of target j at +0x20 + 0x20 j (StoreSet4) */
            struct agx3_tex_state_write ws;

            memset(&ws, 0, sizeof ws);
            fill_tex_state_write(&ws, g->fmtj[j], g->width, g->height, 0, g->rt_plain);
            rtv_patch_w(g->rtv_j[j], &ws);            /* MRTVIEW: the view fields of target j (NULL: none) */
            rtj_addrs(g, j, &ws.base, &ws.tag);
            if (g->ms) {                              /* G3FB I7: the store state describes target j's multisample surface */
                ws.base = rva(g, ms_role(j));
                ws.tag = ws.base + g->ms_data_j[j];
                ws.type = AGX3_TEX_TYPE_TEX2_DMS;
                ws.sample_code = agx_msaa_code(g->ms);
            }
            agx3_tex_state_write_pack(w + (0x20 + 0x20 * j) / 4, &ws);
        }
        pack_words_to(buf, w, (0x20 + 0x20 * g->ncolor) / 4);
        if (put(g, R_ATTACH, store_off, buf, 0x20 + 0x20 * g->ncolor, "D1 store set"))
            return -1;
    }
    /* D0 (py :1303-1330) */
    if (reserve(g, R_DESC, d0_bytes(g->pp), 1, &d0_off, "D0 descriptor pool"))   /* CAPIMPL: the D0 table reaches D0 + 0x120; CAPIMPL2: the vertex arrays behind it */
        return -1;
    *d0_off_out = d0_off;
    (void)off;
    return 0;
}

/* G3FB I3 (G3DEC 3, g3_ms4_lr): the argument block of the generic (uber) 4x end-of-tile program of a Load / Resolve pass, 0x2c0 bytes at B: the pointer to the write states, the multisample surface's PBE write
 * state at +0x20, the resolve target's at +0x120, the tail (the one of put_attach_tail_ms shifted to B + 0x220: pointer, the (MS, resolve) record of the target, the mask, 0x80 | samples, 0x40, ffffffff).
 * kind 0 = the first block (partial_eot_a: the mask byte at +0x274), kind 1 = the second (eot_a: +0x274 the store flag, 0 here = resolve only, the mask at +0x275): as the two tail blocks of the Clear pass
 * (+0x820 / +0xb30).  The third generic block (partial_eot_b) is written like the first: UNPROVEN (the capture's bytes there are the setup pass's residue) */
static int put_ms_eot_block(g1 *g, uint32_t B, int kind)
{
    uint8_t blk[0x2c0];
    uint32_t w[8], k;
    uint64_t q;
    struct agx3_tex_state_write sms, srs;
    uint64_t rt_base, rt_tag;

    rt0_addrs(g, &rt_base, &rt_tag);
    memset(blk, 0, sizeof blk);
    q = rva(g, R_ATTACH) + B + 0x20;
    for (k = 0; k < 8; k++)
        blk[k] = (uint8_t)(q >> (8 * k));
    memset(blk + 8, 0xff, 24);
    memset(&sms, 0, sizeof sms);
    memset(&srs, 0, sizeof srs);
    fill_tex_state_write(&sms, g->fmt, g->width, g->height, 0, 0);
    fill_tex_state_write(&srs, g->fmt, g->width, g->height, 0, 0);
    sms.type = AGX3_TEX_TYPE_TEX2_DMS;
    sms.sample_code = agx_msaa_code(g->ms);
    sms.base = rt_base;
    sms.tag = rt_tag;
    srs.base = rva(g, R_RT0);
    srs.tag = rva(g, R_RT0) + g->data_bytes;
    if ((agx_gg_bits() & AGX_GG_TYPELESS2) && sc_res_nocomp(g)) {      /* MSTYPE: a plain resolve destination: marks cleared, no tag */
        srs.compressed_w1 = srs.compressed_w3 = 0;
        srs.tag = 0;
    }
    for (k = 0; k < 8; k++)
        w[k] = 0;
    agx3_tex_state_write_pack(w, &sms);
    pack_words_to(blk + 0x20, w, 8);
    agx3_tex_state_write_pack(w, &srs);
    pack_words_to(blk + 0x120, w, 8);
    q = rva(g, R_ATTACH) + B + 0x228;
    for (k = 0; k < 8; k++)
        blk[0x220 + k] = (uint8_t)(q >> (8 * k));
    blk[0x22d] = blk[0x24d] = (uint8_t)(g->fmt->tile_word & 0x1f);
    blk[0x22e] = 0x04;
    blk[0x24e] = 0x02;
    blk[0x22f] = blk[0x24f] = (uint8_t)(4 * g->fmt->ncomp);
    if (kind == 0)
        blk[0x274] = 1;
    else
        blk[0x275] = 1;
    blk[0x278] = (uint8_t)(0x80u | g->ms);
    blk[0x27a] = 0x40;
    memset(blk + 0x2bc, 0xff, 4);
    return put(g, R_ATTACH, B, blk, sizeof blk, "MSAA Load / Resolve end-of-tile argument block");
}

/* ---- loadAction = Load (agx-load, LOAD.md): the argument blocks of the pass programs of a pass that follows an earlier pass (py prefill.compact_blocks, rules prefill_compact_sets /
 * prefill_eot_args, H: r2_clrdraw_L_S, r2_f_fbfetch, g_a_load_1cb pass 2).  One block per program in the order of the programs in the ESL pool, a bump allocation from D1 +0: the background
 * program gets the kernel argument set A (0xa0: the read state of the target, the two samplers), a specialised end-of-tile program A the store set (+ a zero word behind it), an end-of-tile
 * program B a 0x60 block that holds a copy of the D0 header words when the target is stored (the "extra" region).  The sites of the programs name these offsets (the pack keeps the donor's). */
static int key_has(const agx_progpack *pp, const char *text);

/* PACKS R3 / G4B R4: the whole-allocation read state of a view (a Tex2DArray / Tex3D over every layer, tag plane at data_total, the view's level) as the fields of a TexStateRead */
static int rtv_whole_state(const struct agx3_rule_format *f, const agx_rtview *v, uint32_t first, uint32_t last, uint64_t alloc_va, struct agx3_tex_state_read *rs)
{
    const int plain = !agx_gen1_rt_compressed(v->w0, v->h0);

    if (!f || !v->on || first > last || last >= v->levels)
        return -1;
    memset(rs, 0, sizeof *rs);
    fill_tex_state_read(rs, f, v->w0, v->h0, 0, plain);
    if (v->type3d || v->layers > 1) {
        rs->type = v->type3d ? AGX3_TEX_TYPE_TEX3_D : AGX3_TEX_TYPE_TEX2_D_ARRAY;
        rs->depth_m1 = v->layers - 1u;
        rs->unk_00c_b30 = v->page_layers;
    }
    rs->multi_level = v->levels > 1;
    rs->unk_014_b12 = first;
    rs->levels_m1 = last;
    rs->base = alloc_va;
    rs->tag = plain ? 0 : alloc_va + v->data_total;
    return 0;
}

static int build_attach_load(g1 *g, uint32_t *d0_off_out)
{
    const agx_progpack *pp = g->pp;
    static const char *const tn[6] = { "partial_background", "background_args", "eot_a", "eot_b", "partial_eot_a", "partial_eot_b" };
    int ord[6], n = 0, a, b, seen_bg = 0;
    uint64_t rt_base, rt_tag;
    uint32_t w[256], off, d0_off, k;
    uint8_t buf[0xa0];

    rt0_addrs(g, &rt_base, &rt_tag);
    g->vload = g->rtv && (key_has(pp, "\"view\":\"slice\"") || key_has(pp, "\"view\":\"3d\""));
    for (k = 0; k < 6; k++)
        if (g->esl_tags[k] >= 0)
            ord[n++] = (int)k;
    for (a = 0; a < n; a++)
        for (b = a + 1; b < n; b++)
            if (pp->items[g->esl_tags[ord[b]]].offset < pp->items[g->esl_tags[ord[a]]].offset) {
                int t = ord[a];

                ord[a] = ord[b];
                ord[b] = t;
            }
    for (a = 0; a < n; a++) {
        const char *tag = tn[ord[a]];
        const agx_pp_item *it = &pp->items[g->esl_tags[ord[a]]];

        if (ord[a] == 0 || ord[a] == 1) {                       /* partial_background / background_args */
            struct agx3_compact_set_a ca;

            if (seen_bg++) {
                struct agx3_compact_set_b cb;
                uint8_t bb[AGX3_COMPACT_SET_B_LENGTH];

                if (g->load)
                    return g_fail(g, "a second background program after an earlier pass: only the Load pack's one is built (py prefill.compact_blocks NotSupported)");
                /* a Clear pass in the history form (PERF.md 11): the clear-colour program's arguments, py prefill.compact_set_b (head {+0x20, 0}, the default sampler, the clear colour) */
                if (reserve(g, R_ATTACH, 0x60, 1, &off, "compact set B"))
                    return -1;
                memset(&cb, 0, sizeof cb);
                cb.tex_list_va = rva(g, R_ATTACH) + off + 0x20;
                cb.sampler_0.wrap_s = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_S;
                cb.sampler_0.wrap_t = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_T;
                cb.sampler_0.wrap_r = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_R;
                cb.sampler_0.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_PIXEL_COORDS;
                cb.sampler_0.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_COMPARE_UNK;
                for (k = 0; k < 4; k++) {
                    const uint32_t cbits = clear_word(g, 0, k);

                    memcpy(&cb.clear_colour[k], &cbits, 4);
                }
                agx3_compact_set_b_pack(w, &cb);
                pack_words_to(bb, w, AGX3_COMPACT_SET_B_LENGTH / 4);
                if (put(g, R_ATTACH, off, bb, AGX3_COMPACT_SET_B_LENGTH, "D1 compact set B"))
                    return -1;
                continue;
            }
            if (reserve(g, R_ATTACH, g->mrt2ld ? 0xe0 : 0xa0, 1, &off, "compact set A"))   /* PACKS G3: two read states, the samplers and the pattern follow them (0xd0 bytes, the next block at +0xe0) */
                return -1;
            memset(&ca, 0, sizeof ca);
            ca.tex_list_va = rva(g, R_ATTACH) + off + 0x20;
            ca.second_list_va = rva(g, R_ATTACH) + off + (g->mrt2ld ? 0x60 : 0x40);
            fill_tex_state_read(&ca.tex[0], g->fmt, g->width, g->height, g->rt_pitch, g->rt_plain);
            rtv_patch_r(g->rtv, &ca.tex[0]);
            if (g->rtv && g->rtv->layered_n > 1u && rtv_whole_state(g->fmt, g->rtv, g->rtv->level, g->rtv->level, rva(g, R_RT0), &ca.tex[0]))   /* LAYERED4 */
                return g_fail(g, "the whole-array read state of the layered view is not built");
            ca.tex[0].base = rt_base;
            ca.tex[0].tag = rt_tag;
            if (g->vload && rtv_whole_state(g->fmt, g->rtv, g->rtv->level, g->rtv->level, rva(g, R_RT0), &ca.tex[0]))   /* PACKS R3 (g5_rtv_slice_load / _3d_load C): Apple's read state is the whole allocation's */
                return g_fail(g, "the whole-allocation read state of the view is not built");
            if (g->ms) {                                        /* G3FB I3 (G3DEC 3): the read state of the multisample surface (Tex2DMS, sample code) */
                ca.tex[0].type = AGX3_TEX_TYPE_TEX2_DMS;
                ca.tex[0].sample_code = agx_msaa_code(g->ms);
            }
            ca.sampler_0.max_lod = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_MAX_LOD;
            ca.sampler_0.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_PIXEL_COORDS;
            ca.sampler_0.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_COMPARE_UNK;
            ca.sampler_1.wrap_s = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_S;       /* rules.DEFAULT_SAMPLER = the sampler_1 words of ATTACH_SAMPLERS */
            ca.sampler_1.wrap_t = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_T;
            ca.sampler_1.wrap_r = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_R;
            ca.sampler_1.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_PIXEL_COORDS;
            ca.sampler_1.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_COMPARE_UNK;
            ca.unit_pattern[0] = 1.0f;
            ca.unit_pattern[3] = 1.0f;
            agx3_compact_set_a_pack(w, &ca);
            pack_words_to(buf, w, AGX3_COMPACT_SET_A_LENGTH / 4);
            if (g->mrt2ld) {   /* PACKS G3 (g4_mrt2_d32_ld C): the 0xa0-byte set of one target with target 1's read state at +0x40, the samplers at +0x60 / +0x80, the unit pattern of both targets at +0xa0 (1.0 pair stride 0x18) */
                uint8_t b2[0xd0];
                struct agx3_tex_state_read t1;
                uint32_t t1w[8];

                memset(b2, 0, sizeof b2);
                memcpy(b2, buf, 0x40);
                memcpy(b2 + 0x60, buf + 0x40, 0x60);
                memset(&t1, 0, sizeof t1);
                fill_tex_state_read(&t1, g->fmtj[1], g->width, g->height, 0, g->rt_plain);
                t1.base = rva(g, rt_role(1));
                t1.tag = g->rt_plain ? 0 : rva(g, rt_role(1)) + g->data_j[1];
                agx3_tex_state_read_pack(t1w, &t1);
                pack_words_to(b2 + 0x40, t1w, 8);
                {
                    const float one = 1.0f;

                    memcpy(b2 + 0xa0 + 0x18, &one, 4);
                    memcpy(b2 + 0xa0 + 0x18 + 0xc, &one, 4);
                }
                if (put(g, R_ATTACH, off, b2, sizeof b2, "D1 compact set A (two targets)"))
                    return -1;
                continue;
            }
            if (put(g, R_ATTACH, off, buf, AGX3_COMPACT_SET_A_LENGTH, "D1 compact set A"))
                return -1;
        } else {
            int generic = it->length >= 0x180;                  /* the uber variant (368 bytes of ESL) against the specialised ones (0xc0 ..) */
            uint32_t size = generic && (ord[a] == 2 || ord[a] == 4) ? 0x2c0u : g->mrt2ld ? 0x80u : 0x60u;   /* PACKS G3: the two-target store set is 0x20 longer */

            if (generic && g->ms && g->msres) {                 /* G3FB I3: the uber 4x end-of-tile program of a Load / Resolve pass, three 0x2c0-byte blocks (G3DEC 3) */
                if (reserve(g, R_ATTACH, 0x2c0, 1, &off, "MSAA end-of-tile argument block") || put_ms_eot_block(g, off, ord[a] == 2 ? 1 : 0))
                    return -1;
                continue;
            }
            if (generic)
                return g_fail(g, "end-of-tile program %s is the generic (uber) variant: its 0x2c0-byte argument block (py prefill.eot_blocks, template copy) is not ported", tag);
            if (reserve(g, R_ATTACH, size, 1, &off, "end-of-tile argument block"))
                return -1;
            if (ord[a] == 3 || ord[a] == 5) {                   /* eot_b / partial_eot_b of a stored target: the D0 header copy */
                uint32_t hdr[5], two_args = 0, j, o2;
                uint8_t hb[0x14];
                uint32_t ds = (uint32_t)rva(g, R_CTXSW);

                hdr[0] = ds; hdr[1] = ds; hdr[2] = 0x60000000u; hdr[3] = 0; hdr[4] = ds;
                for (j = 0; j < it->n_sites; j++)
                    if (pp->sites[it->first_site + j].offset == 0x10 && !strcmp(pp->sites[it->first_site + j].role, "ETAB"))
                        two_args = 1;
                for (j = 0; j < 5; j++)
                    for (k = 0; k < 4; k++)
                        hb[4 * j + k] = (uint8_t)(hdr[j] >> (8 * k));
                o2 = off + (two_args ? 0xd8u : 0x50u);
                if (put(g, R_ATTACH, o2, hb, sizeof hb, "D0 header copy in the argument block of the end-of-tile B program"))
                    return -1;
            }
            if (ord[a] == 2 || ord[a] == 4) {                   /* the store set of the specialised A program, a zero word behind it */
                struct agx3_store_set1 ss;
                uint8_t zero[4] = { 0, 0, 0, 0 };

                agx3_rule_default_store_set1(&ss);
                ss.write_list_va = rva(g, R_ATTACH) + off + 0x20;
                fill_tex_state_write(&ss.write_state[0], g->fmt, g->width, g->height, g->rt_pitch, g->rt_plain);
                rtv_patch_w(g->rtv, &ss.write_state[0]);
                ss.write_state[0].base = rt_base;
                ss.write_state[0].tag = rt_tag;
                if (g->ms) {                                    /* G3FB I3: the store set of a Load / Store pass writes the multisample surface (Tex2DMS) */
                    ss.write_state[0].type = AGX3_TEX_TYPE_TEX2_DMS;
                    ss.write_state[0].sample_code = agx_msaa_code(g->ms);
                }
                agx3_store_set1_pack(w, &ss);
                pack_words_to(buf, w, AGX3_STORE_SET1_LENGTH / 4);
                if (put(g, R_ATTACH, off, buf, AGX3_STORE_SET1_LENGTH, "D1 store set"))
                    return -1;
                if (g->mrt2ld) {   /* PACKS G3 (g4_mrt2_d32_ld C): target 1's write state at +0x40, behind it 0, ffffffff, 4 */
                    struct agx3_tex_state_write ws;
                    uint32_t ww[8];
                    static const uint8_t tail[12] = { 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 4, 0, 0, 0 };

                    memset(&ws, 0, sizeof ws);
                    fill_tex_state_write(&ws, g->fmtj[1], g->width, g->height, 0, g->rt_plain);
                    ws.base = rva(g, rt_role(1));
                    ws.tag = g->rt_plain ? 0 : rva(g, rt_role(1)) + g->data_j[1];
                    agx3_tex_state_write_pack(ww, &ws);
                    pack_words_to(buf, ww, 8);
                    if (put(g, R_ATTACH, off + 0x40, buf, 0x20, "D1 store set, target 1") || put(g, R_ATTACH, off + 0x60, tail, sizeof tail, "tail of the two-target store set"))
                        return -1;
                } else if (put(g, R_ATTACH, off + 0x40, zero, 4, "zero word behind the store set"))
                    return -1;
            }
        }
    }
    if (reserve(g, R_DESC, d0_bytes(g->pp), 1, &d0_off, "D0 descriptor pool"))   /* CAPIMPL: the D0 table reaches D0 + 0x120; CAPIMPL2: the vertex arrays behind it */
        return -1;
    *d0_off_out = d0_off;
    return 0;
}

/* the sampler as the format's words (py texstate.py sampler_spec / sampler_word); D3D12 point mip filter is "none" (the format has none / nearest / linear: AGX UNRESOLVED(mip-filter-nearest)) */
typedef struct smpl {
    int min_lin, mag_lin, mip_lin;
    uint32_t wrap[3];                       /* hardware wrap codes: clamp_to_edge 0, repeat 1, mirror 2, border 3 */
    float lod_min, lod_max;
    uint32_t border;                        /* 0 transparent black, 1 opaque black, 2 opaque white */
} smpl;

/* GG2C3 (AGX_GG_TEXGPU): the full sampler word of agx_smpdesc (anisotropy, comparison, LOD bias, min / max reduction, mirror-once, min / max LOD).  The scene sampler carries the D3D11 / D3D12 values
 * (filter bits, address 1..5, comparison 1..8).  -1 (reason in g) for a value the translation does not know */
static int smp_word_gg(g1 *g, const agx_scene_sampler *s, uint64_t *w)
{
    agx_smpdesc_in in;
    const uint32_t am[3] = { s->addr_u, s->addr_v, s->addr_w };

    if (agx_smpdesc_from_d3d11(s->filter, am, s->mip_lod_bias, s->max_anisotropy, s->compare_func, s->border, s->min_lod, s->max_lod, &in) < 0)
        return g_fail(g, "sampler: filter 0x%x / address %u %u %u / comparison %u is not a D3D11 value", s->filter, am[0], am[1], am[2], s->compare_func);
    *w = agx_smpdesc_encode(&in);
    return 0;
}

static void smp_word_bytes(uint8_t b[8], uint64_t w)
{
    for (int i = 0; i < 8; i++)
        b[i] = (uint8_t)(w >> (8 * i));
}

/* py texstate.sampler_word (P, static analysis; bit positions P, descriptor getter identities H): the 64-bit sampler record the driver writes at +0x40 of the scene block (inline regime) */
static uint64_t sampler_word(const smpl *s)
{
    uint64_t w;
    int64_t lod_max = s->lod_max < 1e6f ? (int64_t)((double)s->lod_max * 64) : 960, lod_min;

    if (lod_max < 0) lod_max = 0;
    if (lod_max > 960) lod_max = 960;
    lod_min = (int64_t)((double)s->lod_min * 64);
    if (lod_min < 0) lod_min = 0;
    if (lod_min > lod_max) lod_min = lod_max;
    if (lod_min > 960) lod_min = 960;
    w = (uint64_t)lod_min | (uint64_t)lod_max << 10;
    if (s->mag_lin)
        w |= 1ull << 23;
    if (s->min_lin)
        w |= 1ull << 25;
    if (s->mip_lin)
        w |= 1ull << 28;
    w |= (uint64_t)s->wrap[0] << 29 | (uint64_t)s->wrap[1] << 32 | (uint64_t)s->wrap[2] << 35;
    w |= 7ull << 39 | 1ull << 42;                    /* compare "never" = 7, bit 42 */
    w |= (uint64_t)s->border << 61;
    return w;
}

/* the sampled 8-bit colour formats (py texstate.SAMPLED_FORMATS rows rgba8_unorm / bgra8_unorm / rgba8_unorm_srgb / r8_unorm / rg8_unorm: code (hi, lo), read swizzle, bytes per texel; P, rows of the
 * r_texf_* captures, sampled sRGB = word 3 bit 12).  The texel bytes are the application's, in the Morton storage of fbc; only the state's swizzle makes BGRA / R / RG what they are */
#define SW_RGBA { AGX3_SWIZZLE3_R, AGX3_SWIZZLE3_G, AGX3_SWIZZLE3_B, AGX3_SWIZZLE3_A }
#define SW_BGRA { AGX3_SWIZZLE3_B, AGX3_SWIZZLE3_G, AGX3_SWIZZLE3_R, AGX3_SWIZZLE3_A }
#define SW_R001 { AGX3_SWIZZLE3_R, AGX3_SWIZZLE3_ZERO, AGX3_SWIZZLE3_ZERO, AGX3_SWIZZLE3_ONE }
#define SW_RG01 { AGX3_SWIZZLE3_R, AGX3_SWIZZLE3_G, AGX3_SWIZZLE3_ZERO, AGX3_SWIZZLE3_ONE }
#define SW_RGB1 { AGX3_SWIZZLE3_R, AGX3_SWIZZLE3_G, AGX3_SWIZZLE3_B, AGX3_SWIZZLE3_ONE }
/* colour rows beyond the 8-bit family: codes of py texstate.SAMPLED_FORMATS (rgb10a2, rgba16f, rgba32f: r_texf_* captures) and of formats.py FORMATS (r16f 0x182, r32f 0x188, rg16f 0x388: the
 * read states of the r_fmt_* targets; the read form passes on hardware for r16f / r32f in compute, night-hw1).  Block rows: py SAMPLED_FORMATS 'bc*' (one scene each; BC1 / BC3 / BC6H / BC7 replays PASS
 * on hardware, BC4 / BC5 captured only).  bgrx8 reads alpha as one. */
static const agx_gen1_texfmt tex_formats[] = {
    { AGX_DXGI_R8G8B8A8_UNORM, "rgba8_unorm", 0, 10, SW_RGBA, 4, 0, 0x7f, 0, 0 },
    { AGX_DXGI_B8G8R8A8_UNORM, "bgra8_unorm", 0, 10, SW_BGRA, 4, 0, 0x7f, 0, 0 },
    { AGX_DXGI_R8G8B8A8_UNORM_SRGB, "rgba8_unorm_srgb", 0, 10, SW_RGBA, 4, 1, 0x7f, 0, 0 },
    /* CSFIX (AGX_GG_CSFIX, G6DEC 1b, g6_cs_snorm_w: write state 3fe42a22 20001f80 ..., code hi 0 / lo 0x2a): the row exists only with the bit (agx_gen1_tex_format skips it otherwise) */
    { 31u /* R8G8B8A8_SNORM */, "rgba8_snorm", 0, 0x2a, SW_RGBA, 4, 0, 0x7f, 0, 0 },
    { AGX_DXGI_R8_UNORM, "r8_unorm", 0, 0, SW_R001, 1, 0, 0x1f, 0, 0 },
    /* round 21a: integer rows for texel-buffer Loads (Buffer<uint>): the codes of formats.py FORMATS r32_uint 0x148 / rgba8_uint 0x04a (P: the read states of the r3_fmt_r32uint /
     * r3_fmt_rgba8uint targets); r8 / r16 uint have no row (no capture of their code) */
    { 42u /* R32_UINT */, "r32_uint", 1, 0x48, SW_R001, 4, 0, 0x7f, 0, 0 },
    { 30u /* R8G8B8A8_UINT */, "rgba8_uint", 0, 0x4a, SW_RGBA, 4, 0, 0x7f, 0, 0 },
    /* round 26: the views D2D puts on its glyph buffer (R8_UINT, R16_SINT, R16G16_UINT; d2dtext s2c..s2f).  r16_uint 0x142 is captured (gpudb #1203); the others follow the code's fields
     * (type nibble 0x40 uint / 0x60 sint of r32_uint 0x148 / rgba8_uint 0x04a / rgba32_sint 0x06e, size + layout of r8 0x000 / r16 0x1x2 / rg16 0x3x8): I, no capture */
    { 62u /* R8_UINT */, "r8_uint", 0, 0x40, SW_R001, 1, 0, 0x1f, 0, 0 },
    { 57u /* R16_UINT */, "r16_uint", 1, 0x42, SW_R001, 2, 0, 0x3f, 0, 0 },
    { 59u /* R16_SINT */, "r16_sint", 1, 0x62, SW_R001, 2, 0, 0x3f, 0, 0 },
    { 36u /* R16G16_UINT */, "rg16_uint", 3, 0x48, SW_RG01, 4, 0, 0x7f, 0, 0 },
    /* round 28: D2D's fourth glyph-buffer view (d2dtext s2g).  The code = (channels & 3) << 8 | type << 5 | channels >> 2 of the Asahi channel / type fields (genxml cmdbuf.xml: R32G32 0x31,
     * float 4), the rule every captured row of gpudb #1203 follows (r8 0x000 .. rgba32f 0x08e, rgb9e5 0x389) and the three round-26 rows proved on the M5 (174: s2c..s2f MATCH): 0x18c (I) */
    { 16u /* R32G32_FLOAT */, "rg32_float", 1, 0x8c, SW_RG01, 8, 0, 0xff, 0, 0 },
    { AGX_DXGI_A8_UNORM, "a8_unorm", 0, 0, { AGX3_SWIZZLE3_ZERO, AGX3_SWIZZLE3_ZERO, AGX3_SWIZZLE3_ZERO, AGX3_SWIZZLE3_R }, 1, 0, 0x1f, 0, 0 },   /* round 21a: the r8 code, alpha = R */
    { AGX_DXGI_R8G8_UNORM, "rg8_unorm", 2, 2, SW_RG01, 2, 0, 0x3f, 0, 0 },
    /* FEATURES N5 (AGX_GG_NV12PLANES, the chroma plane of NV12): rg8_unorm code 2 | uint type 0x40 (agxumd_fmt_hw.c row 50 = 0x242, the rule that gave r8_uint 0x40): I, no capture; the row exists only with the bit */
    { 50u /* R8G8_UINT */, "rg8_uint", 2, 0x42, SW_RG01, 2, 0, 0x3f, 0, 0 },
    { AGX_DXGI_B8G8R8A8_UNORM_SRGB, "bgra8_unorm_srgb", 0, 10, SW_BGRA, 4, 1, 0x7f, 0, 0 },
    { AGX_DXGI_B8G8R8X8_UNORM, "bgrx8_unorm", 0, 10, { AGX3_SWIZZLE3_B, AGX3_SWIZZLE3_G, AGX3_SWIZZLE3_R, AGX3_SWIZZLE3_ONE }, 4, 0, 0x7f, 0, 0 },
    { AGX_DXGI_R10G10B10A2_UNORM, "rgb10a2_unorm", 2, 9, SW_RGBA, 4, 0, 0x7f, 0, 0 },
    { AGX_DXGI_R16G16B16A16_FLOAT, "rgba16_float", 2, 140, SW_RGBA, 8, 0, 0xff, 0, 0 },
    { AGX_DXGI_R32G32B32A32_FLOAT, "rgba32_float", 0, 142, SW_RGBA, 16, 0, 0xff, 0, 0 },
    { AGX_DXGI_R16_FLOAT, "r16_float", 1, 130, SW_R001, 2, 0, 0x3f, 0, 0 },
    { AGX_DXGI_R32_FLOAT, "r32_float", 1, 136, SW_R001, 4, 0, 0x7f, 0, 0 },
    { AGX_DXGI_R16G16_FLOAT, "rg16_float", 3, 136, SW_RG01, 4, 0, 0x7f, 0, 0 },
    { AGX_DXGI_BC1_UNORM, "bc1_rgba", 0, 29, SW_RGBA, 8, 0, 0, 4, 4 },
    { AGX_DXGI_BC3_UNORM, "bc3_rgba", 2, 29, SW_RGBA, 16, 0, 0, 4, 4 },
    { AGX_DXGI_BC4_UNORM, "bc4_r_unorm", 3, 29, SW_R001, 8, 0, 0, 4, 4 },
    { AGX_DXGI_BC5_UNORM, "bc5_rg_unorm", 0, 30, SW_RG01, 16, 0, 0, 4, 4 },
    { AGX_DXGI_BC6H_UF16, "bc6h_rgb_ufloat", 2, 158, SW_RGB1, 16, 0, 0, 4, 4 },
    { AGX_DXGI_BC7_UNORM, "bc7_rgba_unorm", 3, 30, SW_RGBA, 16, 0, 0, 4, 4 },
};

uint32_t agx_gen1_tex_row_bytes(const agx_gen1_texfmt *f, uint32_t w)
{
    return f->bw > 1 ? (w + f->bw - 1) / f->bw * f->bpp : w * f->bpp;
}

uint32_t agx_gen1_tex_rows(const agx_gen1_texfmt *f, uint32_t h)
{
    return f->bh > 1 ? (h + f->bh - 1) / f->bh : h;
}

static uint32_t mip_dim(uint32_t v, uint32_t lv) { v = lv >= 32 ? 0 : v >> lv; return v ? v : 1u; }

uint32_t agx_gen1_mip_pitch(const agx_gen1_texfmt *f, uint32_t w0, uint32_t lv)
{
    return (agx_gen1_tex_row_bytes(f, mip_dim(w0, lv)) + 63u) & ~63u;
}

uint64_t agx_gen1_mip_offset(const agx_gen1_texfmt *f, uint32_t w0, uint32_t h0, uint32_t lv)
{
    uint64_t off = 0;

    for (uint32_t l = 0; l < lv; l++)
        off = (off + (uint64_t)agx_gen1_mip_pitch(f, w0, l) * agx_gen1_tex_rows(f, mip_dim(h0, l)) + 255u) & ~(uint64_t)255u;
    return off;
}

uint64_t agx_gen1_mip_chain_bytes(const agx_gen1_texfmt *f, uint32_t w0, uint32_t h0, uint32_t levels)
{
    if (levels == 0)
        levels = 1;
    return agx_gen1_mip_offset(f, w0, h0, levels - 1) + (uint64_t)agx_gen1_mip_pitch(f, w0, levels - 1) * agx_gen1_tex_rows(f, mip_dim(h0, levels - 1));
}

/* D3D11-PATH D.12 (agxumd_gen1.h): the bytes build_texture_one puts in the constants pool for this texture (fbc_make over the texel or block grid: every level, then the tag plane) */
uint64_t agx_gen1_tex_pool_bytes(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels)
{
    const uint32_t bw = f->bw > 1 ? f->bw : 1u, bh = f->bw > 1 ? f->bh : 1u;
    fbc_layout L;

    fbc_make(&L, (w + bw - 1) / bw, (h + bh - 1) / bh, f->bpp, levels ? levels : 1u);
    return (uint64_t)L.data + (f->bw > 1 ? 0u : L.meta);
}

int agx_gen1_tex_buildable(const agx_gen1_texfmt *f, uint64_t w, uint32_t h, uint32_t levels)
{
    const uint32_t bw = f && f->bw > 1 ? f->bw : 1u, bh = f && f->bw > 1 ? f->bh : 1u;

    if (!f || w == 0 || h == 0 || w > AGX_GEN1_MAX_DIM || h > AGX_GEN1_MAX_DIM || levels > AGX_SCENE_MAX_MIPS)
        return 0;
    if (w <= AGX_GEN1_MAX_TEX && h <= AGX_GEN1_MAX_TEX)
        return 1;
    if ((w + bw - 1) / bw * (uint64_t)((h + bh - 1) / bh) * f->bpp > AGX_GEN1_TEX_POOL_BUDGET)
        return 0;                               /* level 0 alone is larger (and fbc_make's 32-bit sizes would wrap for the largest extents) */
    return agx_gen1_tex_pool_bytes(f, (uint32_t)w, h, levels) <= AGX_GEN1_TEX_POOL_BUDGET;
}

int agx_gen1_mip_texture_ok(const agx_gen1_texfmt *f, uint64_t w, uint32_t h, uint32_t depth_or_array, uint32_t mips, uint32_t samples, int rt_ds_uav)
{
    return f && f->bw <= 1 && mips > 1 && mips <= AGX_SCENE_MAX_MIPS && depth_or_array <= 1 && samples <= 1 && !rt_ds_uav &&
           (agx_gen1_tex_buildable(f, w, h, mips) || agx_gen1_tex_inplace_tw(f, w, h, mips, 1));
}

/* D3D11-PATH D.14: the in-place forms (agxumd_gen1.h) */
int agx_gen1_tex_inplace_linear(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, uint32_t pitch, uint64_t size)
{
    return f && f->bw <= 1 && levels <= 1 && layers <= 1 && w && h && w <= AGX_GEN1_MAX_DIM && h <= AGX_GEN1_MAX_DIM && !(pitch & 15u) && pitch >= w * f->bpp &&
           pitch / 16u - 1u <= 0x3fffu && (!size || (uint64_t)pitch * h <= size);
}

int agx_gen1_tex_inplace_tw(const agx_gen1_texfmt *f, uint64_t w, uint32_t h, uint32_t levels, uint32_t layers)
{
    const uint32_t bw = f && f->bw > 1 ? f->bw : 1u, bh = f && f->bw > 1 ? f->bh : 1u;

    if (levels == 0)
        levels = 1;
    if (!f || layers > 1 || w == 0 || h == 0 || w > AGX_GEN1_MAX_DIM || h > AGX_GEN1_MAX_DIM || levels > AGX_SCENE_MAX_MIPS || agx_gen1_tex_buildable(f, w, h, levels))
        return 0;
    if ((f->bw <= 1 && levels == 1) || (f->bw > 1 && levels > 1))
        return 0;                               /* one colour level: the linear form; a block chain: not built */
    /* fbc_make keeps 32-bit sizes: the chain (at most 4/3 of level 0) and the tag plane must stay far below 4 GiB */
    return (w + bw - 1) / bw * (uint64_t)((h + bh - 1) / bh) * f->bpp <= 0x80000000ull;
}

uint64_t agx_gen1_tex_tw_offset(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels)
{
    return (agx_gen1_mip_chain_bytes(f, w, h, levels) + 0x3fffu) & ~(uint64_t)0x3fffu;
}

uint64_t agx_gen1_tex_tw_alloc(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels)
{
    return agx_gen1_tex_tw_offset(f, w, h, levels) + agx_gen1_tex_pool_bytes(f, w, h, levels);
}

/* level lv of the chain: the Morton storage of build_texture_one (each level fbc_make of its texel / block grid, 128-byte rounded, one behind the other) */
int agx_gen1_tex_tw_level(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels, uint32_t lv, const uint8_t *lin, uint8_t *tw)
{
    const int blocks = f->bw > 1;
    const uint32_t bw = blocks ? f->bw : 1u, bh = blocks ? f->bh : 1u, bpp = f->bpp;
    fbc_layout L, Ll;
    uint64_t off = 0;

    if (levels == 0)
        levels = 1;
    if (lv >= levels)
        return -1;
    fbc_make(&L, (w + bw - 1) / bw, (h + bh - 1) / bh, bpp, levels);
    for (uint32_t l = 0; l <= lv; l++) {
        const uint32_t lw = mip_dim(w, l), lh = mip_dim(h, l), gw = (lw + bw - 1) / bw, gh = (lh + bh - 1) / bh;

        fbc_make(&Ll, gw, gh, bpp, 1);
        if (l == lv) {
            const uint8_t *src = lin + agx_gen1_mip_offset(f, w, h, l);
            const uint32_t pitch = agx_gen1_mip_pitch(f, w, l);

            if (off + Ll.data > L.data)
                return -1;
            for (uint32_t y = 0; y < gh; y++) {
                const uint8_t *sr = src + (uint64_t)y * pitch;
                uint8_t *d = tw + off;

                switch (bpp) {   /* CPUBURN.md: a fixed-size copy per texel (the variable-size memcpy was a library call per texel) */
                case 1: for (uint32_t x = 0; x < gw; x++) d[fbc_px_off(&Ll, x, y)] = sr[x]; break;
                case 2: for (uint32_t x = 0; x < gw; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + 2u * x, 2); break;
                case 4: for (uint32_t x = 0; x < gw; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + 4u * x, 4); break;
                case 8: for (uint32_t x = 0; x < gw; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + 8u * x, 8); break;
                case 16: for (uint32_t x = 0; x < gw; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + 16u * x, 16); break;
                default: for (uint32_t x = 0; x < gw; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + (uint64_t)x * bpp, bpp); break;
                }
            }
        }
        off += Ll.data;
    }
    if (!blocks)
        memset(tw + L.data, f->raw_tag, L.meta);  /* the raw tag (uncompressed tiles), as the pool copy */
    return 0;
}

/* RETWBOX: the texels (x0, y0)-(x1, y1) of level lv written again from rows at `src` (row y0 at src, `src_pitch` bytes apart, texel x0 at byte 0 of a row) into the Morton storage, instead of the whole level.  Only for a
 * non-block format whose tag plane has been written by a whole-level swizzle before (its first byte is the raw tag): then every other texel of the storage is current.  1 = not applicable (a block format, no raw tag, the
 * storage was never swizzled as a whole: the caller runs agx_gen1_tex_tw_level), 0 = done, -1 = the box or the level does not fit */
int agx_gen1_tex_tw_box(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels, uint32_t lv, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, const uint8_t *src, uint32_t src_pitch, uint8_t *tw)
{
    const uint32_t bpp = f->bpp;
    fbc_layout L, Ll;
    uint64_t off = 0;
    uint32_t lw, lh;

    if (levels == 0)
        levels = 1;
    if (lv >= levels)
        return -1;
    if (f->bw > 1 || f->raw_tag == 0)
        return 1;
    lw = mip_dim(w, lv);
    lh = mip_dim(h, lv);
    if (x1 > lw || y1 > lh || x0 >= x1 || y0 >= y1)
        return -1;
    fbc_make(&L, w, h, bpp, levels);
    if (L.meta == 0 || tw[L.data] != f->raw_tag)
        return 1;
    for (uint32_t l = 0; l < lv; l++) {
        fbc_make(&Ll, mip_dim(w, l), mip_dim(h, l), bpp, 1);
        off += Ll.data;
    }
    fbc_make(&Ll, lw, lh, bpp, 1);
    if (off + Ll.data > L.data)
        return -1;
    for (uint32_t y = y0; y < y1; y++) {
        const uint8_t *sr = src + (uint64_t)(y - y0) * src_pitch;
        uint8_t *d = tw + off;

        switch (bpp) {
        case 1: for (uint32_t x = x0; x < x1; x++) d[fbc_px_off(&Ll, x, y)] = sr[x - x0]; break;
        case 2: for (uint32_t x = x0; x < x1; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + 2u * (x - x0), 2); break;
        case 4: for (uint32_t x = x0; x < x1; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + 4u * (x - x0), 4); break;
        case 8: for (uint32_t x = x0; x < x1; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + 8u * (x - x0), 8); break;
        case 16: for (uint32_t x = x0; x < x1; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + 16u * (x - x0), 16); break;
        default: for (uint32_t x = x0; x < x1; x++) memcpy(d + fbc_px_off(&Ll, x, y), sr + (uint64_t)(x - x0) * bpp, bpp); break;
        }
    }
    return 0;
}

const agx_gen1_texfmt *agx_gen1_tex_format(uint32_t dxgi)
{
    for (unsigned i = 0; i < sizeof tex_formats / sizeof tex_formats[0]; i++)
        if (tex_formats[i].dxgi == dxgi) {
            return &tex_formats[i];
        }
    return NULL;
}

/* section 16: a 2-D array texture of one level (agx_scene_texture.layers > 1), Apple's default storage of an array (gpudb fact 1198: no tag plane, not compressed): slice s at s * the slice size,
 * texel (x, y) of a slice at texfmt.texel_index (Morton over min(log2 w, log2 h) bits, x in the even bits, the rest of x above; P: c2_tcpu_rgba8_17x13 221 / 221, the array replay 448 on the
 * M5 PASS byte-exact with this layout and the state of tex_state_at, fact 1619). The rows are read from the texture's own linear allocation (slice s at s * pitch * height: the CPU upload,
 * agxumd_ddi_list.c CopyTextureRegion). Only power-of-two sizes with w >= h (the slice size is then w * h * bpp, P for 8 x 8: 256 B per RGBA8 slice) and non-block formats. */
static uint32_t texel_index(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t bits = 0, r = 0;

    while ((1u << bits) < w && (1u << bits) < h)
        bits++;
    for (uint32_t b = 0; b < bits; b++)
        r |= (x >> b & 1u) << (2 * b) | (y >> b & 1u) << (2 * b + 1);
    return r | (x >> bits) << (2 * bits);
}

static int tex_pool_fits(g1 *g, uint64_t end);
static uint32_t round_up_10000(uint64_t n);

static int build_array_one(g1 *g, const agx_scene_texture *t, struct g1_tex *o, uint32_t *cursor)
{
    const uint32_t bpp = o->fmt->bpp, w = o->w, h = o->h, n = t->layers, rowb = w * bpp;
    /* SAMPDEC (AGX_GG_ARRSLICE): the hardware's slice stride of an uncompressed array is the slice size rounded up to the 128-byte cacheline (ail: ALIGN_POT(level size, AIL_CACHELINE)); w202 test_texture rows 92-98: a 4 x 4 RGBA8
     * array written at 64-byte slices reads layer 1 as layer 2 and layer 2 as zeros */
    const uint32_t slice = (w * h * bpp + 127u) & ~127u;
    uint8_t *row;

    if (o->fmt->bw > 1 || o->levels != 1 || (w & (w - 1)) || (h & (h - 1)) || h > w || n > AGX_MAX_ARRAY_SLICES || !t->gpu_va || t->layout != AGX_LAYOUT_LINEAR || t->pitch_bytes < rowb)
        return g_fail(g, "2-D array texture %ux%u x %u slices, %u levels: the generator builds one level of a non-block format with power-of-two sizes (w >= h) from its linear allocation", w, h, n, o->levels);
    if ((uint64_t)slice * n > g->psize[R_CONST])
        return g_fail(g, "the 2-D array texture (%u slices of %u bytes) does not fit the constants pool", n, slice);
    o->layers = n;
    o->data = slice * n;
    o->tag = 0;
    o->mem = (uint8_t *)calloc(1, o->data);
    row = (uint8_t *)malloc(rowb);
    if (!o->mem || !row) {
        free(row);
        return g_fail(g, "out of memory");
    }
    for (uint32_t s = 0; s < n; s++)
        for (uint32_t y = 0; y < h; y++) {
            if (!g->rd || g->rd(g->rd_user, t->gpu_va + ((uint64_t)s * h + y) * t->pitch_bytes, rowb, row) != 0) {
                free(row);
                return g_fail(g, "slice %u of the array texture at 0x%llx is not readable by the generator (not inside a registered allocation?)", s, (unsigned long long)t->gpu_va);
            }
            for (uint32_t x = 0; x < w; x++)
                memcpy(o->mem + (size_t)s * slice + (size_t)texel_index(x, y, w, h) * bpp, row + (size_t)x * bpp, bpp);
        }
    free(row);
    o->off = up32(*cursor, 0x100u);                  /* plain memory: 256-byte aligned base (fact 1198) */
    *cursor = o->off + o->data;
    if (!tex_pool_fits(g, (uint64_t)o->off + o->data))
        return g_fail(g, "the texture memory does not fit the constants pool");
    return 0;
}

/* D3D11-PATH D.14: the in-place form of a CPU-uploaded texture (agxumd_gen1.h): 2 = the twiddled storage at agx_gen1_tex_tw_offset of its allocation, 1 = its linear rows, 0 = none (the pool) */
static int tex_inplace_form(const agx_scene_texture *t, const agx_gen1_texfmt *f)
{
    const uint32_t res = t->res_mips ? t->res_mips : 1u;

    if (!f || t->layout != AGX_LAYOUT_LINEAR || t->linrt || !t->gpu_va || t->most_detailed_mip != 0 || t->mip_levels > res)
        return 0;
    if (!t->view_shift && agx_gen1_tex_inplace_tw(f, t->width, t->height, res, t->layers ? t->layers : 1u))   /* INTEGRATION.md 100: not for a rebased view */
        return !t->size_bytes || t->size_bytes >= agx_gen1_tex_tw_alloc(f, t->width, t->height, res) ? 2 : 0;
    if (res <= 1 && t->mip_levels <= 1 && agx_gen1_tex_inplace_linear(f, t->width, t->height, 1, t->layers ? t->layers : 1u, t->pitch_bytes, t->size_bytes))
        return 1;
    return 0;
}

/* D3D11-PATH D.7: a rendered colour target (AGX_LAYOUT_COMPRESSED, the generator's own data + tag planes) sampled in place.  The read state is the compressed 2-D read state over the
 * target's own planes (base = the allocation, tag = base + data plane: the same words as the attachment read state of the Load pass, fill_tex_state_read, and as a CPU-uploaded texture
 * whose planes are in the constants pool); macOS samples its rendered (GPU-optimised = compressed) textures the same way, there is no resolve pass.  One level, one slice, a render-target
 * format the generator stores (agx_gen1_rt_format) that also has a sampled row, 1..AGX_GEN1_MAX_DIM per side. */
static int rendered_source(const agx_scene_texture *t)
{
    return t->layout == AGX_LAYOUT_COMPRESSED || (t->layout == AGX_LAYOUT_LINEAR && t->linrt);   /* DISPLAY.md 12.9: a linear render target is GPU-written: sampled in place too */
}

const char *agx_gen1_rendered_source_refusal(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t mips, uint32_t layers)
{
    if (!agx_gen1_rt_format(dxgi) || !agx_gen1_tex_format(dxgi) || agx_gen1_tex_format(dxgi)->bw > 1)
        return "a rendered target of this format has no sampled row (agx_gen1_rt_format + agx_gen1_tex_format)";
    if (mips > 1 || layers > 1)
        return "a rendered target with several mip levels or array slices (the generator renders one level of one slice)";
    if (w == 0 || h == 0 || w > AGX_GEN1_MAX_DIM || h > AGX_GEN1_MAX_DIM)
        return "a rendered target outside 1..16384 per side";
    return NULL;
}

const char *agx_gen1_linrt_source_refusal(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t mips, uint32_t layers, uint32_t pitch, uint64_t size)
{
    const char *why = agx_gen1_rendered_source_refusal(dxgi, w, h, mips, layers);
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);

    if (why)
        return why;
    if (!rf || pitch < w * rf->bpp || (pitch & 15u) || pitch / 16u - 1u > 0x3fffu)
        return "a linear render target whose pitch is not 16-aligned, below one row or beyond the 14-bit stride field";
    if (size && (uint64_t)pitch * h > size)
        return "a linear render target whose rows exceed its allocation";
    return NULL;
}

int agx_gen1_srv_full_view_buildable(uint32_t dxgi, uint64_t w, uint32_t h, uint32_t mips, uint32_t layers, uint32_t pitch, uint64_t size, int linrt)
{
    const agx_gen1_texfmt *f = agx_gen1_tex_format(dxgi);

    if (!f)
        return 0;
    if (linrt)
        return w <= AGX_GEN1_MAX_DIM && agx_gen1_linrt_source_refusal(dxgi, (uint32_t)w, h, mips, layers, pitch, size) == NULL;
    if (agx_gen1_tex_buildable(f, w, h, mips))
        return 1;
    if (agx_gen1_tex_inplace_tw(f, w, h, mips, layers))
        return size >= agx_gen1_tex_tw_alloc(f, (uint32_t)w, h, mips);
    return agx_gen1_tex_inplace_linear(f, (uint32_t)w, h, mips, layers, pitch, size);
}

static int check_rendered(g1 *g, const agx_scene_texture *t, uint32_t reg, const agx_gen1_texfmt **fmt)
{
    const char *why = agx_gen1_rendered_source_refusal(t->dxgi_format, t->width, t->height, t->mip_levels, t->layers);

    *fmt = agx_gen1_tex_format(t->dxgi_format);
    if (why)
        return g_fail(g, "sampled texture t%u: %s", reg, why);
    if ((t->view_format != AGX_DXGI_UNKNOWN && t->view_format != t->dxgi_format) || t->most_detailed_mip != 0 || !t->gpu_va)
        return g_fail(g, "sampled texture t%u: a rendered target is sampled in its own format, mip 0, at its allocation", reg);
    for (uint32_t k = 0; g->sc && k < g->sc->num_rt && k < G1_MAX_RT; k++)
        if (t->gpu_va == g->sc->rt[k].gpu_va)
            return g_fail(g, "sampled texture t%u is the pass's own render target (a feedback loop: D3D12 forbids it without a barrier, the tile is not in memory yet)", reg);
    if (t->swizzle != 0 && t->swizzle != 0x1688u)
        return g_fail(g, "sampled texture t%u: a shader component mapping 0x%x other than the default (the state's swizzle is the format's)", reg, t->swizzle);
    return 0;
}

/* the texture memory ends at `end` in the constants pool: false when it does not fit.  G7IMPLB3 (AGX_GG_HIRES): a pass with more than 16 distinct textures grows the pool (one 0x1000-aligned block each) instead of refusing */
static int tex_pool_fits(g1 *g, uint64_t end)
{
    if (end <= g->psize[R_CONST])
        return 1;
    if (g->ngt + g->ntex <= 16u || end > 0x2000000ull)
        return 0;
    g->psize[R_CONST] = round_up_10000(end);
    return 1;
}

/* the uploaded levels, in the Morton storage of the whole chain, then the tag plane (py texstate.memory, rule texture_memory, H) and its placement (layout.SmallHeap, rule texture_placement, H).
 * This IS the upload of a texture: CopyTextureRegion records the footprint, the swizzle into the GPU layout is done on the CPU here, when the pass is built (no GPU copy pass is proven) */
static int build_texture_one(g1 *g, const agx_scene_texture *t, struct g1_tex *o, uint32_t *cursor)
{
    const agx_gen1_texfmt *tf = o->fmt;
    const uint32_t bpp = tf->bpp;
    const int blocks = tf->bw > 1;                  /* BC: the blocks are the texels of the Morton layout, no tag plane, plain memory (py texstate.memory) */
    const uint32_t bw = blocks ? tf->bw : 1u, bh = blocks ? tf->bh : 1u;
    fbc_layout L;
    uint32_t lv, off = 0;
    uint8_t *img = NULL;

    if (t->desc_valid) {    /* GG2C3: sampled where it is, nothing in the constants pool; the state comes from the scene texture */
        o->ext_va = t->gpu_va;
        o->pitch = 0;
        o->data = o->tag = 0;
        o->mem = NULL;
        o->off = 0;
        return 0;
    }
    if (t->null_view) {     /* INTEGRATION.md 100: a NULL view: 1x1 rgba8 zeros (two slices for an array view), in the constants pool like an uploaded texture */
        o->ext_va = 0;
        o->pitch = 0;
        o->w = o->h = o->levels = 1;
        if (t->is_array) {
            o->layers = 2;
            o->data = 0x4000;               /* zeros under any slice stride the state implies */
            o->tag = 0;
            o->mem = (uint8_t *)calloc(1, o->data);
            if (!o->mem)
                return g_fail(g, "out of memory");
            o->off = up32(*cursor, 0x100u);
            *cursor = o->off + o->data;
        } else {
            fbc_make(&L, 1, 1, bpp, 1);
            o->data = L.data;
            o->tag = L.meta;
            o->mem = (uint8_t *)calloc(1, (size_t)L.data + L.meta);
            if (!o->mem)
                return g_fail(g, "out of memory");
            memset(o->mem + L.data, tf->raw_tag, L.meta);
            o->off = up32(*cursor, 0x1000u);
            *cursor = o->off + L.data + L.meta;
        }
        if (!tex_pool_fits(g, (uint64_t)o->off + o->data + o->tag))
            return g_fail(g, "the texture memory does not fit the constants pool");
        return 0;
    }
    if (rendered_source(t) && t->linrt) {   /* DISPLAY.md 12.9: a linear render target sampled in place: rows of its pitch, no tag plane */
        const char *why = agx_gen1_linrt_source_refusal(t->dxgi_format, o->w, o->h, o->levels, 1, t->pitch_bytes, t->size_bytes);   /* the same rule as CreateShaderResourceView's */

        if (why)
            return g_fail(g, "the linear rendered target %ux%u pitch %u is not a generator linear target: %s", o->w, o->h, t->pitch_bytes, why);
        o->data = t->pitch_bytes * o->h;
        o->tag = 0;
        o->mem = NULL;
        o->off = 0;
        o->pitch = t->pitch_bytes;
        o->ext_va = t->gpu_va;
        return 0;
    }
    o->pitch = 0;
    if (rendered_source(t)) {      /* sampled in place: no copy, nothing in the constants pool */
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(t->dxgi_format);
        agx_gen1_rtsize rs;

        if (!rf || agx_gen1_rt_size(rf, o->w, o->h, &rs) || o->levels != 1)
            return g_fail(g, "the rendered target %ux%u is not a generator target layout", o->w, o->h);
        if (t->size_bytes && (uint64_t)rs.data + rs.tag > t->size_bytes)
            return g_fail(g, "the rendered target's planes (0x%x + 0x%x) exceed its allocation (0x%llx)", rs.data, rs.tag, (unsigned long long)t->size_bytes);
        o->data = rs.data;
        o->tag = rs.tag;
        o->plain = !agx_gen1_rt_compressed_nc(o->w, o->h, t->nocomp);   /* D.29 / TYPELESS2: the target was stored plain (the pass that rendered it, build_attach_and_desc) */
        if (o->plain)
            o->tag = 0;
        o->mem = NULL;
        o->off = 0;
        o->ext_va = t->gpu_va;
        return 0;
    }
    o->ext_va = 0;
    {   /* D3D11-PATH D.14: sampled in place when the pool cannot hold it (a twiddled resource always: its uploads keep the twiddled storage current) */
        const int form = tex_inplace_form(t, tf);

        if (form == 2) {
            const uint32_t res = t->res_mips ? t->res_mips : 1u;

            fbc_make(&L, (o->w + bw - 1) / bw, (o->h + bh - 1) / bh, bpp, res);
            o->data = L.data;                       /* the tag plane follows the whole chain of the resource (the view may name fewer levels) */
            o->tag = blocks ? 0u : L.meta;
            o->mem = NULL;
            o->off = 0;
            o->ext_va = t->gpu_va + agx_gen1_tex_tw_offset(tf, o->w, o->h, res);
            return 0;
        }
        if (form == 1 && (!agx_gen1_tex_buildable(tf, o->w, o->h, o->levels) ||
                          (uint64_t)up32(*cursor, 0x1000u) + agx_gen1_tex_pool_bytes(tf, o->w, o->h, o->levels) > g->psize[R_CONST])) {
            o->data = t->pitch_bytes * o->h;
            o->tag = 0;
            o->mem = NULL;
            o->off = 0;
            o->pitch = t->pitch_bytes;
            o->ext_va = t->gpu_va;
            return 0;
        }
    }
    if (t->layers > 1)
        return build_array_one(g, t, o, cursor);
    if (blocks && o->levels != 1)
        return g_fail(g, "block-compressed texture with several mip levels (py texstate.check: not built)");
    fbc_make(&L, (o->w + bw - 1) / bw, (o->h + bh - 1) / bh, bpp, o->levels);
    if (blocks)
        L.meta = 0;
    o->data = L.data;
    o->tag = L.meta;
    o->mem = (uint8_t *)calloc(1, (size_t)L.data + L.meta);
    if (!o->mem)
        return g_fail(g, "out of memory");
    for (lv = 0; lv < o->levels; lv++) {
        agx_scene_mip_upload res_mip, *m = (agx_scene_mip_upload *)&t->mip_up[lv];
        uint32_t lw = o->w >> lv ? o->w >> lv : 1u, lh = o->h >> lv ? o->h >> lv : 1u, x, y;
        uint32_t gw = (lw + bw - 1) / bw, gh = (lh + bh - 1) / bh, rowb = gw * bpp;
        fbc_layout Ll;

        if (!m->present && lv == 0 && o->levels == 1 && t->layout == AGX_LAYOUT_LINEAR && t->gpu_va && t->pitch_bytes >= rowb) {
            /* no copy into the texture in THIS list: the texture's own allocation holds what an earlier list uploaded (the front's CPU upload, agxumd_front.c run_upload) */
            memset(&res_mip, 0, sizeof res_mip);
            res_mip.present = 1; res_mip.va = t->gpu_va; res_mip.row_pitch = t->pitch_bytes; res_mip.width = lw; res_mip.height = lh; res_mip.format = tf->dxgi;
            m = &res_mip;
        }
        if (!m->present && !(lv == 0 && o->levels == 1) && lv < t->res_mips && t->layout == AGX_LAYOUT_LINEAR && t->gpu_va) {
            /* a level no whole-level CopyTextureRegion of this list carried: the allocation's own linear chain holds it (the front's CPU upload of every subresource) */
            memset(&res_mip, 0, sizeof res_mip);
            res_mip.present = 1; res_mip.va = t->gpu_va + agx_gen1_mip_offset(tf, o->w, o->h, lv); res_mip.row_pitch = agx_gen1_mip_pitch(tf, o->w, lv);
            res_mip.width = lw; res_mip.height = lh; res_mip.format = tf->dxgi;
            m = &res_mip;
        }
        if (!m->present || m->format != tf->dxgi || m->width != lw || m->height != lh)
            return g_fail(g, "mip level %u of the texture was not uploaded by one CopyTextureRegion of the whole level in the texture's format", lv);
        fbc_make(&Ll, gw, gh, bpp, 1);
        if ((uint64_t)off + Ll.data > L.data)
            return g_fail(g, "mip level %u does not fit the chain's storage", lv);
        img = (uint8_t *)malloc((size_t)rowb);
        if (!img)
            return g_fail(g, "out of memory");
        for (y = 0; y < gh; y++) {
            if (!g->rd || g->rd(g->rd_user, m->va + (uint64_t)y * m->row_pitch, (size_t)rowb, img) != 0) {
                free(img);
                return g_fail(g, "the texture upload of level %u at 0x%llx is not readable by the generator (not inside a registered allocation?)", lv, (unsigned long long)m->va);
            }
            for (x = 0; x < gw; x++)
                memcpy(o->mem + off + fbc_px_off(&Ll, x, y), img + (size_t)bpp * x, bpp);
        }
        free(img);
        off += (lv == 0 && o->levels == 1) ? Ll.data : up32(Ll.data, 128);
    }
    if (!blocks)
        memset(o->mem + L.data, tf->raw_tag, L.meta);  /* RAW_TAG[bytes per texel] (0x1f / 0x3f / 0x7f / 0xff) */
    {   /* layout.SmallHeap: the cursor starts at 0x4d00 + the bound buffers; a block that carries a tag plane is aligned to 0x1000, a plain one to 0x100 (+0x5000 / +0x4f00 in the captures) */
        o->off = up32(*cursor, blocks ? 0x100u : 0x1000u);
        *cursor = o->off + L.data + L.meta;          /* the general pixel texture path: the next texture behind this one */
    }
    if (!tex_pool_fits(g, (uint64_t)o->off + L.data + L.meta))
        return g_fail(g, "the texture memory does not fit the constants pool");
    return 0;
}

/* the template path: the distinct textures of the pass (tex[0..ntex), one behind the other, CAPTURE-G-GEN item 2); the general pixel texture path: every bound t register (gt[r]), one behind the other
 * in the constants pool */
static uint32_t round_up_100(uint32_t n) { return (n + 0xff) & ~0xffu; }   /* py build.py:_inline_bytes: each bound buffer rounded up to 0x100 */
/* D3D11-PATH D.27: the bytes of draw 0's vertex buffer / the index buffer the constants pool holds (0 when bound in place) */
/* GG4U2 V.2: a table-mode draw's "vertex buffer 0" is its slot pointer table (agx_scene_draw.vtab): 8 bytes a used slot, copied into the constants pool (never bound in place), U0/8 = its address there */
static uint32_t vsrc_size(const agx_scene_draw *d) { return d->vtab_n ? 8u * d->vtab_n : d->vb_mask ? d->vb[0].size_bytes : 0u; }
static int vsrc_same(const agx_scene_draw *a, const agx_scene_draw *b)
{
    if (a->vtab_n || b->vtab_n)
        return a->vtab_n == b->vtab_n && !memcmp(a->vtab, b->vtab, 8u * a->vtab_n);
    return a->vb[0].gpu_va == b->vb[0].gpu_va && a->vb[0].size_bytes == b->vb[0].size_bytes;
}
static uint32_t vcopy_bytes(const g1 *g) { return g->vb_inplace ? 0u : g->vsize; }
/* REGIONVTAB: the region regime's data behind +0x4d00 = the first vertex buffer, the index copies, then the slot tables of the other draws */
static uint32_t region_copy_bytes(const g1 *g);
static uint32_t icopy_bytes(const g1 *g) { return g->xib_bytes; }

/* D.24: the draw's texture would be taken by plan (the checks of its refusals, without the refusal): a draw whose program does not sample and whose texture is not one of these is untextured */
static int tex_usable(const g1 *g, const agx_scene_texture *t, int has_sampler)
{
    const agx_gen1_texfmt *tf = agx_gen1_tex_format(t->null_view ? AGX_DXGI_R8G8B8A8_UNORM : t->dxgi_format);
    uint32_t k;

    if (t->desc_valid)
        return has_sampler != 0;
    if (!has_sampler || !tf || (!t->null_view && t->swizzle != 0 && t->swizzle != 0x1688u))
        return 0;
    if (t->null_view)
        return 1;
    if (rendered_source(t)) {
        if (agx_gen1_rendered_source_refusal(t->dxgi_format, t->width, t->height, t->mip_levels, t->layers) || (t->view_format != AGX_DXGI_UNKNOWN && t->view_format != t->dxgi_format) ||
            t->most_detailed_mip != 0 || !t->gpu_va)
            return 0;
        for (k = 0; k < g->sc->num_rt && k < G1_MAX_RT; k++)
            if (t->gpu_va == g->sc->rt[k].gpu_va)
                return 0;
        return 1;
    }
    return (t->view_format == AGX_DXGI_UNKNOWN || t->view_format == t->dxgi_format) && t->most_detailed_mip == 0 && t->mip_levels != 0 &&
           (agx_gen1_tex_buildable(tf, t->width, t->height, t->mip_levels) || tex_inplace_form(t, tf));
}

/* D.24: the scene texture / sampler of pass texture j (draw -1 = the generator's own 1x1 of zeros, sampled point / clamp) */
static const agx_scene_texture *tex_src(const g1 *g, const struct g1_tex *T)
{
    static agx_scene_texture null_t;

    if (T->srcp)
        return T->srcp;
    if (T->draw >= 0)
        return &g->sc->draws[T->draw].texture;
    memset(&null_t, 0, sizeof null_t);
    null_t.null_view = 1;
    null_t.dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
    null_t.width = null_t.height = null_t.mip_levels = 1;
    return &null_t;
}

static const agx_scene_sampler *tex_smp(const g1 *g, const struct g1_tex *T)
{
    static const agx_scene_sampler point_clamp = { 0, 3, 3, 3, 0.0f, 1, 0, { 0, 0, 0, 0 }, 0.0f, 15.0f };

    return T->smpp ? T->smpp : T->draw >= 0 ? &g->sc->draws[T->draw].sampler : &point_clamp;
}

static int build_texture(g1 *g)
{
    /* D.24: the region regime (the Load template) keeps its vertex and index data at +0x4d00 with inline_bytes 0: the textures go behind that data (textured Load pass, UNPROVEN placement) */
    uint32_t cursor = 0x4d00 + (g->region ? region_copy_bytes(g) : g->inline_bytes), r, j;

    if (g->region && g->pp->fs_const_words)          /* GENGAP item 2: the pixel constant data is the first block behind the region's buffers */
        cursor = g->fs_cd_off + round_up_100(4u * g->pp->fs_const_words);

    for (j = 0; j < g->ntex; j++) {
        if (tex_src(g, &g->tex[j])->layers > 1)
            return g_fail(g, "a 2-D array texture on the template texture path (the fs_tex program samples a 2-D texture; arrays need the general pixel texture path)");
        if (build_texture_one(g, tex_src(g, &g->tex[j]), &g->tex[j], &cursor))
            return -1;
    }
    for (r = 0; r < g->ngt; r++)       /* D.25: the views of the general path's register sets, in order of first use (set 0's in register order: the 103 placement) */
        if (build_texture_one(g, g->gt_src[r], &g->gt[r], &cursor))
            return -1;
    return 0;
}

/* GENGAP item 2: the end of the region regime's buffer copies behind +0x4d00 (vertex, then index data), rounded up to 0x100 and never inside a CONST item of the first pack (the Load template's
 * driver tables at +0x2d00 are 0x20c0 bytes: they end at +0x4dc0) */
/* DESK3 (REGIONVTAB): the slot-table copies of the region regime start at the first 0x100 step that is behind the vertex / index copies AND behind every CONST item of the first pack (the Load
 * template's driver tables end at +0x4dc0: a copy at +0x4d00 with a tiny first vertex buffer lay inside them; the window of 2026-11-30 showed garbage icon tiles with the bit on).  0 = no shift. */
static uint32_t region_xshift(const g1 *g)
{
    uint32_t base = 0x4d00u + round_up_100(vcopy_bytes(g)) + (g->indexed ? icopy_bytes(g) : 0), at = 0x4d00u, i;

    for (i = 0; i < g->pps[0]->nitems; i++) {
        const agx_pp_item *it = &g->pps[0]->items[i];

        if (!strcmp(it->role, "CONST") && it->offset + it->length > at)
            at = it->offset + it->length;
    }
    at = round_up_100(at);
    return at > base ? at - base : 0;
}

static uint32_t region_copy_bytes(const g1 *g)
{
    return round_up_100(vcopy_bytes(g)) + (g->indexed ? icopy_bytes(g) : 0) + g->xvb_region_bytes + ((g->xvb_region_bytes && (agx_gg_bits() & AGX_GG_REGIONVTAB)) ? region_xshift(g) : 0);
}

static uint32_t region_data_end(const g1 *g)
{
    uint32_t at = 0x4d00 + region_copy_bytes(g), i;

    for (i = 0; i < g->pps[0]->nitems; i++) {
        const agx_pp_item *it = &g->pps[0]->items[i];

        if (!strcmp(it->role, "CONST") && it->offset + it->length > at)
            at = it->offset + it->length;
    }
    return round_up_100(at);
}

/* py build.py:_inline_bytes: each bound buffer rounded up to 0x100, the index buffer after the vertex buffer */

static int fetch_data(g1 *g)
{
    const agx_scene *sc = g->sc;
    const agx_scene_draw *d0 = &sc->draws[0];
    uint32_t i;

    g->vsize = vsrc_size(d0);
    g->vb_inplace = d0->vtab_n ? 0 : agx_gen1_buffer_inplace(g->vsize);
    g->vdata = (uint8_t *)malloc(g->vsize && !g->vb_inplace ? g->vsize : 1);
    if (g->vdata && d0->vtab_n)
        memcpy(g->vdata, d0->vtab, g->vsize);
    else if (!g->vdata || (g->vsize && !g->vb_inplace && (!g->rd || g->rd(g->rd_user, d0->vb[0].gpu_va, g->vsize, g->vdata) != 0)))
        return g_fail(g, "the vertex buffer at 0x%llx (%u bytes) is not readable by the generator (not inside a registered allocation?)", (unsigned long long)d0->vb[0].gpu_va, g->vsize);
    /* the index buffers: the distinct (address, size) pairs of the indexed draws in order of first use, one place each (every draw's index list names its own buffer) */
    g->indexed = 0;
    g->nxib = 0;
    g->xib_bytes = 0;
    for (i = 0; i < sc->ndraws; i++) {
        const agx_scene_draw *d = &sc->draws[i];
        uint32_t j;

        if (!d->indexed)
            continue;
        if (!g->indexed) {
            g->xib = (struct g1_xib *)calloc(sc->ndraws < G1_MAX_XIB ? sc->ndraws : G1_MAX_XIB, sizeof *g->xib);
            g->draw_ib = (uint32_t *)calloc(sc->ndraws, sizeof *g->draw_ib);
            if (!g->xib || !g->draw_ib)
                return g_fail(g, "out of memory");
            g->indexed = 1;
        }
        for (j = g->nxib; j-- > 0;)         /* the newest first: draws mostly repeat the buffer of the one before */
            if (g->xib[j].va == d->ib.gpu_va && g->xib[j].size == d->ib.size_bytes)
                break;
        if (j == 0xffffffffu) {
            struct g1_xib *xi;

            if (g->nxib == G1_MAX_XIB)
                return g_fail(g, "more than %u distinct index buffers in one pass", G1_MAX_XIB);
            j = g->nxib++;
            xi = &g->xib[j];
            xi->va = d->ib.gpu_va;
            xi->size = d->ib.size_bytes;
            xi->inplace = xib_inplace(j, xi->va, xi->size);       /* the first buffer keeps the proven one-buffer layout (a copy behind the vertex buffer below 64 KiB); a further one is bound where it is when the index list can name its VA (xib_inplace), else copied behind the others */
            xi->data = (uint8_t *)malloc(xi->size && !xi->inplace ? xi->size : 1);
            if (!xi->data || (!xi->inplace && (!g->rd || g->rd(g->rd_user, xi->va, xi->size, xi->data) != 0)))
                return g_fail_draw(g, i, "the index buffer at 0x%llx (%u bytes) of draw %u is not readable by the generator (not inside a registered allocation, or the kernel refused the lock: a removed device)", (unsigned long long)xi->va, xi->size, i);
            if (!xi->inplace)
                g->xib_bytes += round_up_100(xi->size);
        }
        g->draw_ib[i] = j;
    }
    /* py blobstore.buffer_regime / build.py:_vertex_data: a pack whose donor had its vertex data in the constants-heap record at +0x2d00 (inline_end 0 and that record in the pack: the Load donor, creation order
     * buffers after targets / pipeline / queue) puts the new scene's buffers there too, from +0x4d00 behind the 0x2000 bytes of driver tables; every other pack at the start of the heap */
    g->region = 0;
    if (g->pps[0]->inline_end == 0)
        for (i = 0; i < g->pps[0]->nitems; i++) {
            const agx_pp_item *it = &g->pps[0]->items[i];

            if (!strcmp(it->role, "CONST") && it->offset == 0x2d00 && it->length >= 0x2000)
                g->region = 1;
        }
    g->vb_off = g->region ? 0x4d00u : 0;             /* py _vertex_data: the first buffer at the start of the constants heap (rule const_inline), region regime: +0x4d00 */
    g->inline_bytes = round_up_100(vcopy_bytes(g)) + (g->indexed ? icopy_bytes(g) : 0);
    {   /* the copies of the index buffers, in order of first use, behind the vertex buffer */
        uint32_t at = g->vb_off + round_up_100(vcopy_bytes(g)), j;

        for (j = 0; j < g->nxib; j++)
            if (!g->xib[j].inplace) {
                g->xib[j].off = at;
                at += round_up_100(g->xib[j].size);
            }
    }
    /* the draws' other vertex buffers (generator v2 only, see plan): distinct (address, size) pairs in order of first use, each a copy behind the index buffer, rounded up to 0x100 */
    for (i = 0; i < sc->ndraws; i++) {
        const agx_scene_draw *d = &sc->draws[i];
        uint32_t j;

        g->draw_vb[i] = 0;
        if (!d->vb_mask || vsrc_same(d, d0))
            continue;
        for (j = 0; j < g->nxvb; j++)
            if (d->vtab_n ? (g->xvb[j].ntab == d->vtab_n && !memcmp(g->xvb[j].data, d->vtab, 8u * d->vtab_n)) : (!g->xvb[j].ntab && g->xvb[j].va == d->vb[0].gpu_va && g->xvb[j].size == d->vb[0].size_bytes))
                break;
        if (j == g->nxvb) {
            struct g1_xvb *xv;

            if (j == G1_MAX_XVB) {
                if (i > 0) {     /* SMALLS (dynamic_map_synchronization: 200 DISCARD renames of one vertex buffer): a count limit, the pass splits at the first draw over it */
                    if (g->img) {
                        g->img->fail_kind = AGX_G1F_SPLIT;
                        g->img->fail_draw = i;
                    }
                    if (g->why && g->whycap)
                        snprintf(g->why, g->whycap, "more than %u distinct vertex buffers in one pass (SMALLS: split at draw %u)", G1_MAX_XVB, i);
                    return -1;
                }
                return g_fail(g, "more than %u distinct vertex buffers in one pass", G1_MAX_XVB);
            }
            if (i > 0 && g->region && d->vtab_n) {
                /* REGIONSPLIT (DESKFIX-PLAN 2): a Load-pass draw with a slot table other than draw 0's has no proven region placement (D2D glyph passes: one table a draw).  Split the pass here: the next
                 * segment starts with this draw as its draw 0, the proven region form (first buffer at +0x4d00), and listdraw_recover builds it again */
                if (g->img) {
                    g->img->fail_kind = AGX_G1F_SPLIT;
                    g->img->fail_draw = i;
                }
                if (g->why && g->whycap)
                    snprintf(g->why, g->whycap, "a vertex slot table other than draw 0's on a pack of the region regime (REGIONSPLIT: split at draw %u)", i);
                return -1;
            }
            xv = &g->xvb[j];
            xv->va = d->vtab_n ? 0 : d->vb[0].gpu_va;
            xv->size = vsrc_size(d);
            xv->ntab = d->vtab_n;
            /* P9HANG round 20: on the region regime (Load pack) py places only the first buffer behind +0x4d00; a further one is bound where it is whatever its size (D.27's in-place form: the launch's
             * cell = the buffer's VA, nothing read or copied), as a big one already was (168: dwm's pass 8 of 11 refused with a second buffer below 0x10000 bytes, class 1) */
            xv->inplace = d->vtab_n ? 0 : agx_gen1_buffer_inplace(xv->size) || g->region;
            xv->data = (uint8_t *)malloc(xv->size && !xv->inplace ? xv->size : 1);
            g->nxvb++;
            if (xv->data && d->vtab_n)
                memcpy(xv->data, d->vtab, xv->size);
            else if (!xv->data || (xv->size && !xv->inplace && (!g->rd || g->rd(g->rd_user, xv->va, xv->size, xv->data) != 0)))
                return g_fail_draw(g, i, "the vertex buffer at 0x%llx (%u bytes) of draw %u is not readable by the generator", (unsigned long long)xv->va, xv->size, i);
            if (!xv->inplace) {
                if (g->region && (agx_gg_bits() & AGX_GG_REGIONVTAB)) {
                    /* REGIONVTAB (DESKTEXT): D2D's glyph passes (Load, many draws, each with its own GG4U2 slot table) were dropped here.  The table is read through its VA in the vertex window, so any 0x100 aligned
                     * place in the constants heap that no other copy uses works: behind the index data, at the 0x100 steps behind +0x4d00 that Apple's own Load pass uses for a second buffer (C g3_rgba8_l_d32_ls: +0x4e00).  UNPROVEN on hardware */
                    xv->off = 0x4d00u + round_up_100(vcopy_bytes(g)) + (g->indexed ? icopy_bytes(g) : 0) + region_xshift(g) + g->xvb_region_bytes;
                    g->xvb_region_bytes += round_up_100(xv->size);
                } else {
                    xv->off = g->inline_bytes;
                    g->inline_bytes += round_up_100(xv->size);
                }
            }
        }
        g->draw_vb[i] = (uint8_t)(1 + j);
    }
    /* root 32-bit constants (the pack's table must hold the address: generator v2): a copy of each distinct value set in the inline region, 0x100 each; the CBV pair of the table points at it */
    {   /* P-3: a hash of the value sets seen so far per register (10000 draws with a root constant each: the old scan over every earlier draw was quadratic) */
        uint32_t hn = 16, s;
        int32_t *ht[AGX_BIND_CBV_SLOTS];

        while (hn < 2u * sc->ndraws)
            hn <<= 1;
        for (s = 0; s < AGX_BIND_CBV_SLOTS; s++) {
            ht[s] = (int32_t *)malloc(hn * sizeof(int32_t));
            if (!ht[s]) {
                while (s--)
                    free(ht[s]);
                return g_fail(g, "out of memory");
            }
            memset(ht[s], 0xff, hn * sizeof(int32_t));
        }
        for (i = 0; i < sc->ndraws; i++) {
            for (s = 0; s < AGX_BIND_CBV_SLOTS; s++) {
                const agx_scene_draw *d = &sc->draws[i];
                uint32_t h = 2166136261u ^ d->rc_n[s], q;

                g->draw_rc[i][s] = 0xffffffffu;
                if (!d->rc_n[s])
                    continue;
                if (!g->pps[g->pipe_pack[g->sc->draws[i].pipeline]]->vs_uni_words) {
                    for (q = 0; q < AGX_BIND_CBV_SLOTS; q++)
                        free(ht[q]);
                    return g_fail_draw(g, i, "draw %u: root constants need the generator-v2 vertex block (the pack's own block has no uniform table)", i);
                }
                for (q = 0; q < d->rc_n[s]; q++)
                    h = (h ^ d->rc_w[s][q]) * 16777619u;
                for (q = h & (hn - 1); ht[s][q] >= 0; q = (q + 1) & (hn - 1)) {
                    const agx_scene_draw *e = &sc->draws[ht[s][q]];

                    if (e->rc_n[s] == d->rc_n[s] && !memcmp(e->rc_w[s], d->rc_w[s], d->rc_n[s] * sizeof(uint32_t))) {
                        g->draw_rc[i][s] = g->draw_rc[ht[s][q]][s];
                        break;
                    }
                }
                if (g->draw_rc[i][s] == 0xffffffffu) {
                    g->draw_rc[i][s] = g->inline_bytes;
                    g->inline_bytes += round_up_100(d->rc_n[s] * 4);
                    ht[s][q] = (int32_t)i;
                }
            }
        }
        for (s = 0; s < AGX_BIND_CBV_SLOTS; s++)
            free(ht[s]);
    }
    if (g->region) {      /* py _inline_bytes is 0 for the region regime (the donor's tables do not move); what the inline copies above placed behind the buffers has no proven region form */
        for (i = 0; i < g->nxvb; i++)     /* D.27: one bound in place needs no placement */
            if (!g->xvb[i].inplace && !((agx_gg_bits() & AGX_GG_REGIONVTAB) && g->xvb[i].ntab))
                return g_fail(g, "a pass with several vertex buffers on a pack of the region regime (Load): py places only the first buffers behind +0x4d00 (a buffer of 0x%x bytes or more is bound in place)",
                              AGX_GEN1_BUFFER_INPLACE_MIN);
        for (i = 0; i < sc->ndraws; i++)
            for (uint32_t s = 0; s < AGX_BIND_CBV_SLOTS; s++)
                if (g->draw_rc[i][s] != 0xffffffffu)
                    return g_fail(g, "root constants on a pack of the region regime (Load): not placed behind +0x4d00 (no proven form)");
        g->inline_bytes = 0;
    }
    /* section 16: the pixel program's constant-data buffer (local constant tables): one copy in the inline region; the pixel window's pair of that CBV slot points at it (fs_uni_at) */
    if (g->pp->fs_const_words) {
        for (i = 1; i < g->npack; i++)
            if (g->pps[i]->fs_const_words && (g->pps[i]->fs_const_slot != g->pp->fs_const_slot || g->pps[i]->fs_const_words != g->pp->fs_const_words ||
                                              memcmp(g->pps[i]->fs_const_data, g->pp->fs_const_data, 4u * g->pp->fs_const_words)))
                return g_fail(g, "two pixel programs of the pass with different constant-data buffers (one pixel uniform table per pass)");
        if (g->region) {
            /* GENGAP item 2 (AGX_GG_GENGAP): on the region regime the copy goes behind the vertex and index data at +0x4d00 (and behind every CONST item of the pack), 0x100 aligned; the textures follow it
             * (build_texture).  C, g3_rgba8_l_d32_ls: Apple's own Load pass reads its vertex buffer at CONST +0x4e00, behind another buffer at +0x4d00, so a buffer read by a region-regime pass
             * sits at the 0x100 steps behind +0x4d00 */
            g->fs_cd_off = region_data_end(g);
        } else {
            g->fs_cd_off = g->inline_bytes;
            g->inline_bytes += round_up_100(4u * g->pp->fs_const_words);
        }
    }
    return build_texture(g);
}

/* S6-W2 (AGX_GG_PSATOM): the value of the handle word of RW texture kk (the one HW unknown: PsAtomH 1 = k + 1 (default), 0 = k, 2 = 0x20 (k + 1), 3 = 0x20 k) */
static uint32_t psatom_hval(uint32_t kk)
{
    static int hmode = -1;

    if (hmode < 0)
        hmode = agx_kmt_knob("AGXUMD_PSATOMH", "PsAtomH", 1);
    return hmode == 0 ? kk : hmode == 2 ? 0x20u * (kk + 1u) : hmode == 3 ? 0x20u * kk : kk + 1u;
}

/* the first handle word of an image-atomic program (U<return>): right behind the table's pairs (2 nt); OITCHAIN part B (OITB-DECODE B1-UMD; oracle fs_result U8, fs_oit U14): behind the last CBV / UAV buffer pair
 * of the window when there is one (the compiler's AGX3_PSF_PAIRS = the pair index of the highest cell; isel_ps_img_atomic uses the same formula) */
static uint32_t psatom_hw(const g1 *g, uint32_t nt)
{
    uint32_t hw = 2 * nt;

    if (agx_gg_bits() & AGX_GG_OITCHAIN) {
        const uint32_t last = AGX3_PSF_PAIRS(psf_form(g));

        if (last + 1 > nt)
            hw = 2 * (last + 1);
    }
    return hw;
}

/* BINDLIM: the 32-word pixel window's record: U4..U31 of draw i (U4..U7 from w, U8..U31 = fs_unix) at +0x10 (agx_pipe_fs_table_ovr's 28-word layout, Apple's dwm9lit form) */
static void fs_xl_table(const g1 *g, uint32_t i, const uint32_t w[AGX_BIND_PS_UNI_WORDS], uint8_t rec[AGX_PIPE_FS_ETAB_LEN])
{
    const agx_scene_draw *draws = g->sc->draws;
    uint32_t x[AGX_PIPE_FS_OVR_UNI_MAX];

    memcpy(x, w + 4, 4 * sizeof x[0]);
    memcpy(x + 4, draws[i].fs_unix, sizeof draws[i].fs_unix);
    if (g->pp && g->pp->fs_ps_img && (psf_form(g) & AGX3_PSF_ATOMIC) && (agx_gg_bits() & AGX_GG_OITCHAIN)) {
        /* OITCHAIN part B (B1-UMD): the handle words behind the CBV / UAV pairs live in U8.. (U14 in the OIT program), not in the 8-word block of w */
        uint64_t tab[4];
        const uint32_t hw = psatom_hw(g, agx_gen1_psimg_tab(tab, 0, 0, g->pp->fs_ps_img, psf_form(g)));

        for (uint32_t kk = 0; kk < g->pp->fs_ps_img; kk++)
            if (hw + kk >= AGX_BIND_PS_UNI_WORDS && hw + kk < 32u)
                x[hw + kk - 4] = psatom_hval(kk);
    }
    agx_pipe_fs_table_ovr(x, AGX_PIPE_FS_OVR_UNI_MAX, rec, AGX_PIPE_FS_ETAB_LEN);
}

/* the pixel uniform words of draw i with the constant-data buffer's CBV pair pointing at its copy in the constants pool (section 16) */
static void fs_uni_at(const g1 *g, uint32_t i, uint32_t w[AGX_BIND_PS_UNI_WORDS])
{
    memcpy(w, g->sc->draws[i].fs_uni, AGX_BIND_PS_UNI_WORDS * sizeof w[0]);
    if (g->pp->fs_const_words) {
        uint64_t va = g->img->pool[R_CONST].va + g->fs_cd_off;

        w[AGX_BIND_PS_UNI_CBV(g->pp->fs_const_slot)] = (uint32_t)va;
        w[AGX_BIND_PS_UNI_CBV(g->pp->fs_const_slot) + 1] = (uint32_t)(va >> 32);
    }
    if (g->pp->fs_ps_img) {    /* CAPIMPL5: U4/8 = the write states, U6/8 = the samplers of the D5 block (psimg_d5; agx3_binding.h AGX3_PS_IMG_*) */
        const uint64_t d5 = g->img->pool[R_BIND].va;
        uint64_t tab[4];
        uint32_t e;
        const uint32_t nt = agx_gen1_psimg_tab(tab, d5, 0, g->pp->fs_ps_img, psf_form(g));

        for (e = 2; e < nt; e++) {      /* U4.. = the table's entries 2.. (the legacy form: write states, samplers); entries 0 / 1 are the hardware-loaded D5 window */
            w[2 * e] = (uint32_t)tab[e]; w[2 * e + 1] = (uint32_t)(tab[e] >> 32);
        }
        if (psf_form(g) & AGX3_PSF_ATOMIC) {
            /* S6-W2 (AGX_GG_PSATOM; oracle v1 / v3 of capg_rows_psatom.tsv): the handle word of RW texture k = U(2 nt + k)/4, right behind the window's pairs: the index of its state in the table at D5 + 0x20 (h + 1)
             * (agx_gen1_psuav_tex_d5_f puts texture k's read state at table + 0x20 (k + 1), its write state at +0x200 + 0x20 (k + 1)).  The word's value is the one HW unknown: PsAtomH 1 = k + 1 (default),
             * 0 = k, 2 = 0x20 (k + 1), 3 = 0x20 k */
            uint32_t kk;
            const uint32_t hw = psatom_hw(g, nt);

            for (kk = 0; kk < g->pp->fs_ps_img && hw + kk < AGX_BIND_PS_UNI_WORDS; kk++)
                w[hw + kk] = psatom_hval(kk);
        }
    }
}

/* CAPIMPL5: the end of the D5 RW-texture block of n textures (agx_gen1_psuav_tex_d5: table, n read states, n write states, three samplers) */
static uint32_t psimg_d5_end(uint32_t n, uint32_t form)
{
    return agx_gen1_psimg_end(n, form);
}

/* CAPIMPL5 (AGX_GG_PSUAV, g4_psuav_tex C): the pass's pixel RW textures (scene ps_img, draw 0's set) as Apple's late-frame D5 block.  One set per pass, one pixel program with them, no SRV
 * texture in the pass (the window has no texture-state pair of its own).  Table entry 0 = D1 + 0x328 (Apple's DepthOutBlock pointer; our program does not read U0/8). */
static int psimg_d5(g1 *g, uint32_t n)
{
    const uint32_t form = psf_form(g);
    agx_gen1_psuav_tex t[AGX_GEN1_PSUAV_TEX_MAX];
    const uint32_t end = psimg_d5_end(n, form);
    uint8_t *d5;
    char why[200];
    uint32_t k;

    if (n > AGX_GEN1_PSUAV_TEX_MAX || g->sc->ps_img_mask != (1u << n) - 1u)
        return g_fail(g, "pixel RW textures: the program has %u, the draw binds the elements 0x%x", n, g->sc->ps_img_mask);
    if (g->sc->ps_img_varies)
        return g_fail(g, "pixel RW textures: a later draw of the pass binds other RW textures (one D5 block per pass)");
    if (g->textured)
        return g_fail(g, "pixel RW textures in a textured pass (the RW-texture window has no SRV texture pair)");
    for (k = 1; k < g->npack; k++)
        if (g->pps[k] != g->pp && g->pps[k]->fs_ps_img != n)
            return g_fail(g, "pixel RW textures: two pixel programs of the pass with other RW-texture sets (one D5 block per pass)");
    if (end > g->psize[R_BIND])
        return g_fail(g, "pixel RW textures: %u need D5 up to +0x%x, the pool has 0x%x bytes", n, end, g->psize[R_BIND]);
    for (k = 0; k < n; k++) {
        const agx_psimg *p = &g->sc->ps_img[k];

        t[k].dxgi = p->dxgi; t[k].width = p->width; t[k].height = p->height; t[k].base_va = p->base_va; t[k].tag_va = p->tag_va;
    }
    if (!(d5 = (uint8_t *)calloc(1, end)))
        return g_fail(g, "out of memory");
    if (agx_gen1_psuav_tex_d5_f(d5, end, rva(g, R_BIND), rva(g, R_ATTACH) + 0x328u, t, n, form, why, sizeof why)) {
        free(d5);
        return g_fail(g, "%s", why);
    }
    k = (uint32_t)put(g, R_BIND, AGX_GEN1_PSUAV_TEX_D5, d5 + AGX_GEN1_PSUAV_TEX_D5, end - AGX_GEN1_PSUAV_TEX_D5, "D5 pixel RW textures");
    free(d5);
    return (int)k;
}

/* py texstate.state_spec of a 2-D texture of the sampled format, its memory at o->off of the constants pool */
static void tex_state_at(const struct g1_tex *o, uint64_t base, struct agx3_tex_state_read *ts)
{
    memset(ts, 0, sizeof *ts);
    ts->type = AGX3_TEX_TYPE_TEX2_D;
    ts->format_hi = o->fmt->hi;
    ts->format_lo = o->fmt->lo;
    ts->swz_r = (enum agx3_swizzle3)o->fmt->swz[0]; ts->swz_g = (enum agx3_swizzle3)o->fmt->swz[1]; ts->swz_b = (enum agx3_swizzle3)o->fmt->swz[2]; ts->swz_a = (enum agx3_swizzle3)o->fmt->swz[3];
    if (o->fmt->srgb)
        ts->unk_00c_b12 = 1;                   /* sampled sRGB: word 3 bit 12 (capture r_texf_srgb), not bit 29 */
    ts->width_m1 = o->w - 1;
    ts->height_m1 = o->h - 1;
    if (o->levels > 1) {
        ts->multi_level = 1;
        ts->levels_m1 = o->levels - 1;
    }
    if (o->layers > 1) {                       /* section 16: a 2-D array (build_array_one): type 0x23, slices - 1 in word 3 bit 14 (texfmt.build_state, P: c2_tarr_read_cpu), plain memory */
        ts->type = AGX3_TEX_TYPE_TEX2_D_ARRAY;
        ts->depth_m1 = o->layers - 1;
        ts->base = base;
        return;
    }
    if (o->fmt->bw <= 1 && !o->plain) {        /* a colour texture is allocated with a tag plane and marked compressed; the block formats are plain memory (py texstate.is_compressed); D.29: a small rendered target is plain */
        ts->compressed_w1 = 1;
        ts->compressed_w3 = 1;
    }
    ts->base = base;
    ts->tag = o->fmt->bw <= 1 && !o->plain ? base + o->data : 0;
    if (o->pitch && o->ext_va)                 /* DISPLAY.md 12.9: a linear rendered target */
        linear_read_state(ts, o->pitch);
}

/* SHAREDFLUSH T1 (RE-ANSWER-RIBBON): the words the generator emits for a rendered target sampled in place (build_texture_one + tex_state_at) and for the PBE store state of that same target
 * (fill_tex_state_write + rt0_addrs), for the LOGREG line of a shared surface: creator vs opener must give equal words but base / tag, and (tag - base) equal.  Log only, no behaviour.  0 = built */
int agx_gen1_shared_state_words(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t nocomp, uint64_t base, int write, uint32_t out[8], uint64_t *tag_out, uint32_t *tagoff_out)
{
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);
    const agx_gen1_texfmt *tf = agx_gen1_tex_format(dxgi);
    agx_gen1_rtsize rs;
    const struct agx3_rule_format *f;
    uint64_t tag;
    int plain;

    if (!rf || !tf || !(f = format_of(rf)) || agx_gen1_rt_size(rf, w, h, &rs) != 0)
        return -1;
    plain = !agx_gen1_rt_compressed_nc(w, h, nocomp);
    tag = plain ? 0 : base + rs.data;
    memset(out, 0, 8 * sizeof out[0]);
    if (write) {
        struct agx3_tex_state_write ws;

        memset(&ws, 0, sizeof ws);
        fill_tex_state_write(&ws, f, w, h, 0, plain);
        ws.base = base;
        ws.tag = tag;
        agx3_tex_state_write_pack(out, &ws);
    } else {
        struct g1_tex o;
        struct agx3_tex_state_read ts;

        memset(&o, 0, sizeof o);
        o.fmt = tf; o.w = w; o.h = h; o.levels = 1; o.data = rs.data; o.plain = (uint8_t)plain; o.ext_va = base;
        tex_state_at(&o, base, &ts);
        agx3_tex_state_read_pack(out, &ts);
    }
    *tag_out = tag;
    *tagoff_out = plain ? 0u : rs.data;
    return 0;
}

static void tex_state(g1 *g, const struct g1_tex *o, struct agx3_tex_state_read *ts)
{
    tex_state_at(o, o->ext_va ? o->ext_va : rva(g, R_CONST) + o->off, ts);
}

/* a sampled texture of the generator: a 2-D texture of a format of agx_gen1_tex_format, the view in its own format, the default component mapping, at most AGX_GEN1_MAX_TEX on a side */
static int check_tex(g1 *g, const agx_scene_texture *t, uint32_t reg, const agx_gen1_texfmt **fmt)
{
    if (t->desc_valid) {                /* GG2C3: a GPU-tiled texture: the finished state is used as it is (the format row is only a placeholder for the pass's bookkeeping) */
        *fmt = agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM);
        return *fmt ? 0 : g_fail(g, "sampled texture t%u: no rgba8 row", reg);
    }
    if (t->null_view) {                 /* INTEGRATION.md 100: a NULL view: a 1x1 rgba8 texture of zeros (build_texture_one) */
        *fmt = agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM);
        return *fmt ? 0 : g_fail(g, "sampled texture t%u: a NULL view needs the rgba8 row", reg);
    }
    if (rendered_source(t))
        return check_rendered(g, t, reg, fmt);
    *fmt = agx_gen1_tex_format(t->dxgi_format);
    if (!*fmt || (t->view_format != AGX_DXGI_UNKNOWN && t->view_format != t->dxgi_format) ||
        t->most_detailed_mip != 0 || t->mip_levels == 0 || (!agx_gen1_tex_buildable(*fmt, t->width, t->height, t->mip_levels) && !tex_inplace_form(t, *fmt)))
        return g_fail(g, "sampled texture t%u: the generator builds a 2-D texture of a format of agx_gen1_tex_format (the view in the texture's own format) of at most %ux%u, or up to %u per side "
                      "when its storage fits 0x%x bytes of the constants pool, or sampled in place (one linear level, or a twiddled chain / block texture in its own allocation, D3D11-PATH D.14), with a sampler (py texstate.SAMPLED_FORMATS: the other formats' rows are not ported)", reg, AGX_GEN1_MAX_TEX,
                      AGX_GEN1_MAX_TEX, AGX_GEN1_MAX_DIM, AGX_GEN1_TEX_POOL_BUDGET);
    if (t->swizzle != 0 && t->swizzle != 0x1688u)       /* D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING (0 = a scene that carries none) */
        return g_fail(g, "sampled texture t%u: a shader component mapping 0x%x other than the default (the state's swizzle is the format's)", reg, t->swizzle);
    return 0;
}

/* D.25: the register sets of the scene (set 0 = ps_tex / ps_smp, k = ps_xsets[k - 1]; a scene written by hand has ps_nsets 0 = one set) */
static uint32_t ps_nsets(const agx_scene *sc) { return sc->ps_nsets ? sc->ps_nsets : 1u; }

static void ps_set_get(const agx_scene *sc, uint32_t k, uint64_t *tm, uint64_t *sm, const agx_scene_texture **tex, const agx_scene_sampler **smp)
{
    if (k == 0) {
        *tm = sc->ps_tex_mask; *sm = sc->ps_smp_mask; *tex = sc->ps_tex; *smp = sc->ps_smp;
    } else {
        *tm = sc->ps_xsets[k - 1].tex_mask; *sm = sc->ps_xsets[k - 1].smp_mask; *tex = sc->ps_xsets[k - 1].tex; *smp = sc->ps_xsets[k - 1].smp;
    }
}

static uint64_t ps_set_tmask(const agx_scene *sc, uint32_t k)       /* nonzero: some t register of the set is bound (S5B-W2: t0..t127) */
{
    return k == 0 ? (sc->ps_tex_mask | sc->ps_tex_mask_hi) : k < ps_nsets(sc) && k < AGX_SCENE_MAX_PSSETS ? (sc->ps_xsets[k - 1].tex_mask | sc->ps_xsets[k - 1].tex_mask_hi) : 0u;
}

/* register r (t0..t127) of set k is bound; k must be a valid set (ps_set_tmask / ps_set_get bounds) */
static int ps_tbit_raw(const agx_scene *sc, uint32_t k, uint32_t r)
{
    const uint64_t lo = k == 0 ? sc->ps_tex_mask : sc->ps_xsets[k - 1].tex_mask, hi = k == 0 ? sc->ps_tex_mask_hi : sc->ps_xsets[k - 1].tex_mask_hi;

    return r < 64u ? (int)(lo >> r & 1ull) : r < 128u ? (int)(hi >> (r - 64u) & 1ull) : 0;
}
static int ps_tbit(const agx_scene *sc, uint32_t k, uint32_t r)
{
    return (k == 0 || (k < ps_nsets(sc) && k < AGX_SCENE_MAX_PSSETS)) ? ps_tbit_raw(sc, k, r) : 0;
}

/* GG3V (host tests): the PBE write state and the attach-set read state of target 0 as a view of `v` in an allocation at `alloc_va`, exactly as build_attach_and_desc writes them.  0, or -1 for a format
 * that is not a render-target format */
int agx_gen1_rtview_states(uint32_t dxgi, const agx_rtview *v, uint64_t alloc_va, uint32_t write[8], uint32_t read[8])
{
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);
    const struct agx3_rule_format *f = rf ? format_of(rf) : NULL;
    const int plain = !agx_gen1_rt_compressed_nc(v->w0, v->h0, v->nocomp);
    struct agx3_tex_state_write ws;
    struct agx3_tex_state_read rs;

    if (!f)
        return -1;
    memset(&ws, 0, sizeof ws);
    memset(&rs, 0, sizeof rs);
    fill_tex_state_write(&ws, f, v->w, v->h, 0, plain);
    rtv_patch_w(v, &ws);
    ws.base = alloc_va + v->base_off;
    ws.tag = plain ? 0 : alloc_va + v->tag_off;
    agx3_tex_state_write_pack(write, &ws);
    fill_tex_state_read(&rs, f, v->w, v->h, 0, plain);
    rtv_patch_r(v, &rs);
    rs.base = ws.base;
    rs.tag = ws.tag;
    agx3_tex_state_read_pack(read, &rs);
    return 0;
}

/* G4B R3 / R4 (agxumd_rtview.h): the read state of the whole allocation */
int agx_gen1_rtview_whole_read(uint32_t dxgi, const agx_rtview *v, uint32_t first, uint32_t last, uint64_t alloc_va, uint32_t read[8])
{
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);
    struct agx3_tex_state_read rs;

    if (!rf || rtv_whole_state(format_of(rf), v, first, last, alloc_va, &rs))
        return -1;
    agx3_tex_state_read_pack(read, &rs);
    return 0;
}

/* the checks of py build.py:Plan that this class needs, as refusals with the reason */
static int plan(g1 *g)
{
    const agx_scene *sc = g->sc;
    uint32_t i;

    g->noatt = sc->num_rt == 0 && !sc->depth.present;
    g->nocol = (sc->num_rt == 0 && sc->depth.present) || g->noatt;
    if (!g->nocol && (sc->num_rt < 1 || sc->num_rt > G1_MAX_RT))
        return g_fail(g, "%u colour targets: generator v1 builds 1..%u", sc->num_rt, G1_MAX_RT);
    g->ncolor = sc->num_rt;
    g->rtf = agx_gen1_rt_format(g->nocol ? AGX_DXGI_R8G8B8A8_UNORM : sc->rt[0].dxgi_format);   /* nocol: the 4-byte colour target of the same size the DDI's depth placement assumes (agx_gen1_depth_va) */
    g->fmt = format_of(g->rtf);
    if (!g->fmt)
        return g_fail(g, "colour format %u: generator v1 builds the six 8-bit formats rgba8 / bgra8 / rgba8 sRGB / rgba8 snorm / r8 / rg8 (py formats.TILE_FORMAT_WORD has more, their attach tails are not ported)", sc->rt[0].dxgi_format);
    g->width = g->nocol ? sc->depth.width : sc->rt[0].width;
    g->height = g->nocol ? sc->depth.height : sc->rt[0].height;
    if (g->noatt && noatt_extent(sc, &g->width, &g->height) != 0)
        return g_fail(g, "a pass with no attachments takes its extent from draw 0's viewport: none set, or outside 1..%u", AGX_GEN1_MAX_DIM);
    {   /* render-target-size task: any size 1..AGX_GEN1_MAX_DIM; the size rule is py formats.rt_layout (agx_gen1_rt_size) and the two target pools take its allocation sizes */
        agx_gen1_rtsize rs;

        if (agx_gen1_rt_size(g->rtf, g->width, g->height, &rs) != 0)
            return g_fail(g, "target %ux%u: outside 1..%u", g->width, g->height, AGX_GEN1_MAX_DIM);
        g->data_bytes = rs.data;
        g->tag_bytes = rs.tag;
        g->psize[R_RT0] = rs.alloc;
        if (g->noatt)
            g->psize[R_RT0] = 0x4000u;   /* CAPIMPL3 P2: no target and no depth plane behind it: the hole is one 16 KB page (no pool; the pools behind it sit where g4_psuav_noatt's do) */
    }
    g->ld_mask = g->nocol ? 0 : mixed_load_mask(sc);
    g->mixed = g->ld_mask != 0;
    g->mrt2ld = !g->nocol && mrt2_allload(sc);
    g->load = g->nocol || g->mixed ? 0 : sc->rt[0].load_action != AGX_SCENE_CLEAR;
    g->va0_base = g->load ? 0x3c0u : 0x1c0u;
    g->rt_pitch = 0;
    g->rt_plain = !g->nocol && sc->rt[0].layout == AGX_LAYOUT_COMPRESSED && !agx_gen1_rt_compressed_nc(g->width, g->height, sc->rt[0].nocomp);
    /* TYPELESS2: one plain flag serves every colour target of the pass (rt_plain), so targets that differ in it cannot share a pass */
    for (i = 1; !g->nocol && i < sc->num_rt; i++)
        if (!sc->rt[i].nocomp != !sc->rt[0].nocomp)
            return g_fail(g, "colour targets %u and 0 differ in compression (a PixelFormatView-usage target is plain, the other is compressed): not built in one pass (TYPELESS2)", i);
    if (!g->nocol && sc->rt[0].layout != AGX_LAYOUT_COMPRESSED) {
        uint32_t lp = 0;
        uint64_t la = 0;

        if (sc->rt[0].layout != AGX_LAYOUT_LINEAR || !sc->rt[0].linrt)
            return g_fail(g, "the colour target is not compressed (py build.py: uncompressed / lossy colour target is not built here)");
        /* DISPLAY.md 12.9 (LinearRT): a linear target the DDI made (agx_gen1_linrt_size): the same programs as the compressed target, only the read / store states change (r3_fbc_off: the
         * uncompressed target differs from r_tri in the states alone; b3_fbcoff stored byte-exact on the M5) */
        if (agx_gen1_linrt_size(g->rtf, g->width, g->height, &lp, &la) != 0 || sc->rt[0].pitch_bytes < g->width * g->rtf->bpp || (sc->rt[0].pitch_bytes & 63u) ||
            sc->rt[0].pitch_bytes / 16u - 1u > 0x3fffu || la > 0xffffffffull || (sc->rt[0].size_bytes && (uint64_t)sc->rt[0].pitch_bytes * g->height > sc->rt[0].size_bytes))
            return g_fail(g, "linear colour target %ux%u pitch %u: the pitch must be 64-aligned, cover a row and fit the store state's 14-bit field, the rows the allocation", g->width, g->height, sc->rt[0].pitch_bytes);
        if (sc->depth.present)
            return g_fail(g, "a linear colour target with a depth target: the depth plane's place follows the compressed colour allocation (agx_gen1_depth_va); not built");
        g->rt_pitch = sc->rt[0].pitch_bytes;
        g->data_bytes = (uint32_t)((uint64_t)g->rt_pitch * g->height);
        g->tag_bytes = 0;
        {
            const uint64_t rows = ((uint64_t)g->rt_pitch * g->height + 0x3fffu) & ~(uint64_t)0x3fffu;   /* a pitch wider than agx_gen1_linrt_size's (an opened resource) */

            if (rows > 0xffff0000ull)
                return g_fail(g, "linear colour target %ux%u pitch %u: larger than one pool", g->width, g->height, g->rt_pitch);
            g->psize[R_RT0] = (uint32_t)(rows > la ? rows : la);
        }
    }
    g->rtv = NULL;
    for (i = 0; i < G1_MAX_RT; i++)
        g->rtv_j[i] = NULL;
    for (i = 0; i < sc->num_rt && i < AGX_SCENE_MAX_RT; i++)
        if (sc->rt[i].rtv.on && g->nocol)
            return g_fail(g, "colour target %u is a view of a subresource: only target 0 of a colour pass is built as a view (AGX_GG_RTVIEW)", i);
    if (!g->nocol && sc->rt[0].rtv.on) {
        const agx_rtview *rv = &sc->rt[0].rtv;

        /* GG3SPEC R.1: the pass renders into one level / slice of an allocation of its own.  The pool is the whole allocation (chain + tags), the extent the level's, the states carry the view fields */
        if (sc->depth.present || sc->rt[0].layout != AGX_LAYOUT_COMPRESSED || g->rt_pitch)
            return g_fail(g, "a render target view of a subresource is built for one compressed colour target without a depth target (GG3SPEC R.1; the depth placement of Z.3 is not combined)");
        if (rv->w != g->width || rv->h != g->height || rv->w0 < rv->w || rv->h0 < rv->h || rv->alloc_bytes > 0xffff0000ull)
            return g_fail(g, "render target view %ux%u of a %ux%u resource: the pass extent must be the level's", g->width, g->height, rv->w0, rv->h0);
        if (rv->layered_n > 1u && sc->ndraws) {          /* LAYERED4: a layered pass needs the hardware layer slot of every draw's vertex program; draws of a pipeline without one write slice 0 only (D3D11: no SV_RenderTargetArrayIndex = layer 0) */
            uint32_t nhw = 0, d;

            for (d = 0; d < sc->ndraws; d++)
                nhw += g->pps[g->pipe_pack[sc->draws[d].pipeline < AGX_SCENE_MAX_PIPES ? sc->draws[d].pipeline : 0]]->pipes[0].vc_hwlayer != 0;
            if (nhw == 0) {
                g->rtv_flat = *rv;
                g->rtv_flat.layered_n = 0;
                rv = &g->rtv_flat;
            } else if (nhw != sc->ndraws)
                return g_fail(g, "a layered render target view with %u of %u draws writing the hardware layer: a pass of both has no capture", nhw, sc->ndraws);
        }
        if (rv->layered_n > 1u && (g->ncolor != 1 || g->ms || sc->rt[0].ms.samples > 1))   /* LAYERED4: the captured layered passes are one-target single-sample passes (g8_layer_vs_rgba32f: Clear; a Load pass takes the slice-load pack) */
            return g_fail(g, "a layered render target view (%u slices) is built for one single-sample colour target (g8_layer_vs_rgba32f); %u targets, %u samples", rv->layered_n, g->ncolor, (unsigned)sc->rt[0].ms.samples);
        g->rtv = rv;
        g->rt_plain = !agx_gen1_rt_compressed(rv->w0, rv->h0);   /* the resource is plain when its level 0 is under 16 px a side (D.29); the hardware handles the small levels of a compressed one itself */
        g->data_bytes = (uint32_t)rv->data_total;
        g->tag_bytes = (uint32_t)(rv->alloc_bytes - rv->data_total);
        g->psize[R_RT0] = (uint32_t)rv->alloc_bytes;
    }
    for (i = 0; i < G1_MAX_RT; i++)
        g->rtv_j[i] = NULL;
    g->rtv_j[0] = g->rtv;
    for (i = 0; i < G1_MAX_RT; i++) {                  /* the equal-format rule: every target is target 0's (GG3R: replaced below under AGX_GG_MRT) */
        g->rtfj[i] = g->rtf;
        g->fmtj[i] = g->fmt;
        g->data_j[i] = g->data_bytes;
        g->tag_j[i] = g->tag_bytes;
        g->toff[i] = g->fmt ? i * g->fmt->bpp : 0;
    }
    g->tile_total = 0;
    g->ms = g->ms_data = g->ms_tag = 0;
    g->msres = 0;
    memset(g->res_j, 0, sizeof g->res_j);
    if (!g->nocol && sc->rt[0].ms.samples > 1) {
        /* GG3SPEC M.2 (AGX_GG_MSAA): one MSAA colour target, cleared by the pass, stored (R_MS0 = the private surface in the application's allocation) or stored and resolved (R_RT0 = the resolve target).
         * The shapes of agxgen's rules msaa_pass / msaa_surface / msaa_store_only: one target, no depth, compressed, at most 8 bytes per sample, at least 16 px a side (a smaller surface is plain storage: not captured) */
        const agx_msaa *m = &sc->rt[0].ms;
        agx_gen1_rtsize ms;

        if (!(agx_gg_bits() & AGX_GG_MSAA))
            return g_fail(g, "the colour target has %u samples but AGX_GG_MSAA is not set", m->samples);
        if (!agx_msaa_count_ok(m->samples))
            return g_fail(g, "a colour target of %u samples: the hardware-proven counts are 2 / 4 / 8", m->samples);
        /* G3FB I7 (G3DEC 5, g3_rgba8x2_ms4_cr): several MSAA targets by the stride rules, with AGX_GG_MRT (the per-target arrays) and resolve (the stored-and-resolved form; the several-target store-only form has no capture) */
        if (g->ncolor > 1) {                     /* MSCOLOR3: one resolve among the targets is enough (the others resolve into the generator's spare); none = the uncaptured store-only form */
            uint32_t k, any = 0;

            for (k = 0; k < g->ncolor && k < G1_MAX_RT; k++)
                any |= sc->rt[k].ms.res_on != 0;
            if (!any)
                return g_fail(g, "%u MSAA colour targets without a resolve: only the store-and-resolve form is built (no capture of the several-target store-only pass)", g->ncolor);
        }
        /* G4A G4 (G4DEC 4, g4_ms4_d32 C): one 4x target + a 4x D32 Clear / Store plane: the 1x ZLS words over the multisample plane (W x H x 4 x 4 data, the tag plane behind it) */
        const int msdepth = sc->depth.present && g->ncolor == 1 && m->samples == 4 && agx_gen1_zs_class(sc->depth.dxgi_format) == 1 && sc->depth.depth_load == AGX_SCENE_CLEAR && !sc->depth.zv.on;

        if ((sc->depth.present && !msdepth) || sc->rt[0].layout != AGX_LAYOUT_COMPRESSED || g->rt_pitch || g->rtv || sc->rt[0].linrt)
            return g_fail(g, "an MSAA pass is built for one compressed colour target without a depth target, a view or a linear target (rules msaa_pass / msaa_store_only; MS depth is not built)");
        /* G3FB I3 (G3DEC 3): the Load action of a multisample surface is a pass of its own programs (build_attach_load); the several-target Load has no capture */
        if (g->load && g->ncolor > 1)
            return g_fail(g, "%u MSAA colour targets with the Load action: no capture holds a several-target Load pass of multisample surfaces", g->ncolor);
        if (g->fmt->bpp > AGX_MSAA_MAX_BYTES || g->width < 16 || g->height < 16)
            return g_fail(g, "an MSAA colour target of %ux%u with %u bytes per sample: the captured envelope is 8 bytes and at least 16 px a side", g->width, g->height, g->fmt->bpp);
        if (agx_gen1_ms_size(g->rtf, g->width, g->height, m->samples, &ms) != 0)
            return g_fail(g, "an MSAA colour target %ux%u of %u samples: outside the stretched size limit", g->width, g->height, m->samples);
        if (m->res_on && (!m->res_va || (m->res_va & (AGX_VIDMM_PAGE - 1))))
            return g_fail(g, "the resolve target is at 0x%llx: not a 64 KB aligned allocation", (unsigned long long)m->res_va);
        if (sc->rt[0].size_bytes && sc->rt[0].size_bytes < ms.alloc)
            return g_fail(g, "the multisample allocation has %llu bytes, the stretched surface needs %u", (unsigned long long)sc->rt[0].size_bytes, ms.alloc);
        g->ms = m->samples;
        g->ms_data = g->ms_data_j[0] = ms.data;
        g->ms_tag = ms.tag;
        g->msres = m->res_on != 0;
        g->res_j[0] = m->res_on != 0;
        for (uint32_t k = 1; k < g->ncolor && k < G1_MAX_RT; k++) {      /* MSCOLOR3: the pass resolves when any target does */
            g->res_j[k] = sc->rt[k].ms.res_on != 0;
            g->msres |= g->res_j[k];
        }
        g->psize[R_MS0] = ms.alloc;
    }
    if (g->ncolor > 1) {      /* (never with nocol: ncolor is 0) */
        /* CAPTURE-G-GEN 10, rule mrt_attachments (H, r_mrt4 / r_mrt4_f16; py build.py:181 four equal clear / store targets): 2..8 compressed targets of ONE 4-byte four-component format (the compiler's
         * several-target epilogue, CAPTURE-G-COMPILER 19.2: 4-byte targets at tile offset 4 t), the same size, every one cleared by the pass; target k is the application's allocation where it is */
        if (sc->rt[0].layout != AGX_LAYOUT_COMPRESSED)
            return g_fail(g, "%u colour targets: several targets are built compressed (no linear target)", g->ncolor);
        {
            uint32_t end = 0, al;

            for (i = 0; i < g->ncolor; i++) {
                const agx_scene_target *t = &sc->rt[i];
                const agx_gen1_rtfmt *rf = agx_gen1_rt_format(t->dxgi_format);
                const struct agx3_rule_format *fm = format_of(rf);
                agx_gen1_rtsize rs;
                const uint32_t w8 = fm ? fm->tile_word & 0xffu : 0u;

                if (!rf || !fm)
                    return g_fail(g, "colour target %u: DXGI format %u is not a render-target format of the generator", i, t->dxgi_format);
                if (g->ncolor > 1 && t->dxgi_format == 25u)    /* INTRT: R10G10B10A2_UINT: the shader stores four 16-bit values (lstcol #0xf1; oracle mrt_a puts the next target at tile byte 8), the format row says 4 bytes */
                    return g_fail(g, "colour target %u: R10G10B10A2_UINT in a several-target pass (its tile bytes per pixel are not captured: 4 by the format table, 8 by Apple's store)", i);
                if (t->width != g->width || t->height != g->height || t->layout != AGX_LAYOUT_COMPRESSED || (!g->mixed && t->load_action != sc->rt[0].load_action))
                    return g_fail(g, "colour target %u (format %u, %ux%u, layout %u, load %u): every target of a several-target pass is compressed, has target 0's size and target 0's load action (a Clear target in a Load pass is a clear op before the pass, R.4) (py rule mrt_attachments)",
                                  i, t->dxgi_format, t->width, t->height, t->layout, t->load_action);
                if (i && (!t->gpu_va || (t->gpu_va & (AGX_VIDMM_PAGE - 1))))
                    return g_fail(g, "colour target %u at 0x%llx: not a 64 KB aligned allocation", i, (unsigned long long)t->gpu_va);
                (void)agx_gen1_rt_size(rf, g->width, g->height, &rs);   /* the DDI made the allocation with this size (resource_sizes_ex); the scene's size_bytes is pitch x height */
                if (i)
                    g->psize[rt_role(i)] = rs.alloc;
                g->rtfj[i] = rf;
                g->fmtj[i] = fm;
                g->data_j[i] = rs.data;
                g->tag_j[i] = rs.tag;
                if (t->rtv.on) {                  /* MRTVIEW (g8_mrt_view1 C): target i renders into one subresource of its own allocation: the pool is the whole allocation (chain + tags) */
                    const agx_rtview *rv = &t->rtv;

                    if (sc->depth.present || g->ms || g->load || (!g->rt_plain != !!agx_gen1_rt_compressed(rv->w0, rv->h0)) || rv->w != g->width || rv->h != g->height || rv->alloc_bytes > 0xffff0000ull)
                        return g_fail(g, "colour target %u is a view %ux%u of a %ux%u resource (depth %d ms %u load %d mixed %d plain %d): a several-target view pass needs the pass extent, no depth, no load, one plain flag (AGX_GG_MRTVIEW)", i, rv->w, rv->h, rv->w0, rv->h0, sc->depth.present, g->ms, g->load, g->mixed, g->rt_plain);
                    g->rtv_j[i] = rv;
                    if (i)
                        g->psize[rt_role(i)] = (uint32_t)rv->alloc_bytes;
                    g->data_j[i] = (uint32_t)rv->data_total;
                    g->tag_j[i] = (uint32_t)(rv->alloc_bytes - rv->data_total);
                }
                /* the tile offset: the end of the previous target rounded up to the component size (packed formats: their size); the oracle's mrt3 / mrt4 programs (GG3R.md) */
                al = (w8 == 0x13 || w8 == 0x12 || w8 == 0x15 || w8 == 0x14 || w8 == 0x0e) ? fm->bpp : fm->bpp / fm->ncomp;
                g->toff[i] = (end + al - 1) / al * al;
                if (g->toff[i] & 3u)
                    return g_fail(g, "colour target %u of format %u sits at tile byte %u: tile slots are 4-byte units, a target not at a multiple of 4 has no capture", i, t->dxgi_format, g->toff[i]);
                end = g->toff[i] + fm->bpp;
            }
            g->tile_total = end;
            if (g->ncolor > 4 && tile_bpp(g) > 64)
                return g_fail(g, "%u colour targets of %u tile bytes per pixel: the captured envelope is 64 bytes (g3_f16x8)", g->ncolor, tile_bpp(g));
        }
        if (g->ms) {
            /* G3FB I7: target j's multisample surface (pool R_MSj at the target's own allocation) and resolve target (R_RTj at ms.res_va), the sizes of agx_gen1_ms_size of the target's own format; every target has
             * target 0's sample count and resolve action, the tile bytes of all targets stay within the 8-byte envelope */
            /* G4A M1 (G4DEC 7, g4_f16x2_ms4_cr C): at 4x, 16 bytes per sample (2 x rgba16f) is captured: tile 32x16, specLM b 0x10, size class 2, +0x878 / +0xb38 = 0x0104 */
            if (g->tile_total > (g->ms == 4 ? AGX_MSAA_MAX_BYTES_4X : AGX_MSAA_MAX_BYTES))
                return g_fail(g, "%u MSAA colour targets of %u bytes per sample: the captured envelope is 8 bytes per sample (16 at 4x)", g->ncolor, g->tile_total);
            for (i = 1; i < g->ncolor; i++) {
                const agx_msaa *mj = &sc->rt[i].ms;
                agx_gen1_rtsize msj;

                if (mj->samples != g->ms)
                    return g_fail(g, "MSAA colour target %u: %u samples, target 0 has %u (one sample count per pass)", i, mj->samples, g->ms);
                if (agx_gen1_ms_size(g->rtfj[i], g->width, g->height, g->ms, &msj) != 0)
                    return g_fail(g, "MSAA colour target %u: outside the stretched size limit", i);
                if (g->res_j[i] && (!mj->res_va || (mj->res_va & (AGX_VIDMM_PAGE - 1))))
                    return g_fail(g, "the resolve target of target %u is at 0x%llx: not a 64 KB aligned allocation", i, (unsigned long long)mj->res_va);
                if (sc->rt[i].size_bytes && sc->rt[i].size_bytes < msj.alloc)
                    return g_fail(g, "the multisample allocation of target %u has %llu bytes, the stretched surface needs %u", i, (unsigned long long)sc->rt[i].size_bytes, msj.alloc);
                g->psize[ms_role(i)] = msj.alloc;
                g->ms_data_j[i] = msj.data;
            }
        }
    }
    g->has_depth = sc->depth.present;
    if (g->mixed && g->has_depth)
        return g_fail(g, "a pass of several targets with a Load target and a depth target: not captured (G3FA I4)");
    /* G3DEC 8 (I5, AGX_GG_ZLOAD): a colour Load + depth Load pass is the captured shape of g3_rgba8_l_d32_ls (Load pack 32a0bba6 / 85066def + ZLS 0x00088044 + 0x7d8 0x01010000); the Load pack of the depth class
     * (class 10) is the pack side of it: a lookup that finds none refuses the pass with the class named */
    /* GENGAP item 1 (AGX_GG_GENGAP): colour Load + depth Clear is composed of the colour Load pass (the Load template under class 10 / 11) and the depth words of a Clear pass: the capture pair
     * g3_rgba8_l_d32_ls / its setup pass differs in the depth words only by the Z Load bit and pass_flag_7d8_b3, so the ZLS words of a depth Clear do not depend on the colour action (INFERRED: not captured) */
    if (g->load && g->has_depth && !(sc->depth.depth_load == AGX_SCENE_LOAD) && !(sc->depth.depth_load == AGX_SCENE_CLEAR))
        return g_fail(g, "a loaded colour target with a depth target: the Load pass is built for the colour-only class (py prefill.PrefillDrawBuilder is the draw class without depth)");
    if (g->has_depth) {
        agx_gen1_zls zl;
        const int zcls = agx_gen1_zs_class(sc->depth.dxgi_format);

        int zl_ok = sc->depth.depth_load == AGX_SCENE_CLEAR;

        g->z_ro = sc->depth.read_only && zcls == 1 && sc->depth.depth_load == AGX_SCENE_LOAD;
        if (!zl_ok && sc->depth.depth_load == AGX_SCENE_LOAD) {
            /* GG3Z Z.0 (GG3SPEC section 4): the depth is Loaded into the tiles and stored back.  DEVIATION from the spec text: a Load pass with no draw testing or writing depth is built the same way
             * (load + store leaves the memory as it was) instead of with no depth attachment: the pass-program class of such a pass already carries the depth bit (agx_gen1 want |= 2) */
            g->z_load = 1;
            zl_ok = 1;
        }
        if (sc->depth.samples > 1 && (g->nocol || !(sc->rt[0].ms.samples == 4 && sc->depth.samples == 4)))
            return g_fail(g, "a %u-sample depth target is built only with the 4x colour pass that stores it (MSDEPTH, g4_ms4_d32); a depth-only or 1x pass would clear a quarter of the stretched plane", (unsigned)sc->depth.samples);
        if (!zcls || !zl_ok || sc->depth.width != g->width || sc->depth.height != g->height ||
            (zcls != 2 && sc->depth.stencil_load == AGX_SCENE_CLEAR && sc->depth.clear_stencil))
            return g_fail(g, "depth target: v1 builds a cleared depth32_float (+ stencil8) of the colour target's size (py build.py Plan depth checks)");
        if (g->ms) {
            /* G4A G4 (g4_ms4_d32 C): the 4x plane is the 1x plane of the stretched surface (2x2: 64x64 -> data 0x10000, the tag plane at + 0x10000); the ZLS extent stays the pixel extent */
            uint32_t sx, sy;

            agx_msaa_stretch(g->ms, &sx, &sy);
            if (agx_gen1_zls_size(sc->depth.dxgi_format, g->width * sx, g->height * sy, &zl) != 0)
                return g_fail(g, "MSAA depth target %ux%u: outside 1..%u", g->width * sx, g->height * sy, AGX_GEN1_MAX_DIM);
        } else if (agx_gen1_zls_size(sc->depth.dxgi_format, g->width, g->height, &zl) != 0)
            return g_fail(g, "depth target %ux%u: outside 1..%u", g->width, g->height, AGX_GEN1_MAX_DIM);
        if (sc->depth.zv.on) {
            /* GG3B Z.2 (AGX_GG_ZSHAPE): the DSV names one level / slice of a depth allocation of its own.  The pass extent is the level's; the plane is built as a standalone target of that size, its VAs are the view's
             * offsets into the allocation (the ZLS has no level field we know), and the pool is the whole allocation at its own VA (Z.3's rule).  Depth-only: the colour placement of Z.3 is not combined with it */
            if (!g->nocol || g->load || sc->depth.zv.w != g->width || sc->depth.zv.h != g->height || sc->depth.zv.alloc_bytes == 0 || sc->depth.zv.alloc_bytes > 0xffff0000ull)
                return g_fail(g, "a depth-stencil view of a subresource is built for a depth-only pass of the level's extent (GG3SPEC Z.2; the colour placement of Z.3 is not combined)");
        }
        /* G7IMPLA1 (G7DECA 5, C g7_d16_copy): a D16 plane under 16 px a side is stored uncompressed too (ZLS 0x04080001: D16 format + Z store, no 0x44 bits, tag VAs 0); captured without a colour target alone */
        g->z_plain = (zcls == 1 || (zcls == 3 && g->nocol)) && (g->width < 16 || g->height < 16) && !sc->depth.zv.on;
        /* G7IMPLA1 (G7DECA 2, C g7_cdr_dload_8 / _12): the Load of such a plane is ZLS 0x88000 (Z Load + Z store, no tag bits, tag VAs 0) + 7d8 0x1010000: the z_plain bits plus the z_load bits.  Only the
         * read-only Load (no store) of a plane that small has no capture */
        if (g->z_plain && g->z_load && g->z_ro)
            return g_fail(g, "a read-only depth Load of a plane under 16 px a side (stored uncompressed, G4A S1): no capture");
        g->depth_data = zl.depth_data;               /* py formats.zls_layout('depth32_float' / 'depth32_float_stencil8', w, h) */
        g->depth_tag = zl.depth_tag;
        g->psize[R_RTD] = sc->depth.zv.on ? (uint32_t)sc->depth.zv.alloc_bytes : zl.alloc;
        if (sc->depth.zv.on) {
            g->zo_d = sc->depth.zv.depth_off;
            g->zo_dt = sc->depth.zv.depth_tag_off;
        } else {
            g->zo_d = 0;
            g->zo_dt = zl.depth_data;
        }
        /* KREJ2 / G7IMPLA1 (AGX_GG_LEDGER1): a depth-only pass of a D24S8 / D32S8 view whose stencil is neither cleared nor used keeps the stencil attached as Apple's own pass does (C,
         * g7_d32s8_dclear_skeep / _sdc: +0x3c8 0x80155, +0x7d8 0x100010001, stencil load / copy VAs 0, store VAs set; the stencil plane is not written, S store = 0, which is D3D's stencil that is
         * not cleared and not written; G7DECA 1).  KREJ2 first dropped the stencil (0x80045) because the KMD validator refused 0x80155; it takes the captured words now.  A pass that tests
         * the stencil it did not clear loads it (0xc4155, g7_d32s8_dclear_stest, G7DECA 1 answer 3), which the validator refused before as well */
        if (zl.stencil) {
            g->has_stencil = 1;
            g->st_off = zl.stencil_off;
            g->st_data = zl.stencil_data;
            g->st_tag = zl.stencil_tag;
            g->zo_s = sc->depth.zv.on ? sc->depth.zv.stencil_off : zl.stencil_off;
            g->zo_st = sc->depth.zv.on ? sc->depth.zv.stencil_tag_off : zl.stencil_off + zl.stencil_data;
            g->st_store = sc->depth.stencil_load == AGX_SCENE_CLEAR;
            g->st_load = 0;
            if (!g->st_store)
                for (i = 0; i < sc->ndraws; i++)
                    if (sc->draws[i].pipeline < sc->npipes && stencil_active(&sc->pipes[sc->draws[i].pipeline].state))
                        g->st_load = 1;
            if (g->st_load)                          /* CAPTURE-G-GEN 10: a pass that tests / writes a stencil it does not clear loads it (ZLS S Load) and stores it */
                g->st_store = 1;
            /* KREJ3 (DLOADNOST, retired; KREJ3-DECODE.md 3.1): a pass WITH colour that Loads the depth of a D24S8 / D32S8 view and neither clears nor tests / writes its stencil would go out as ZLS 0x88154 +
             * 0x7d8 0x101010000 with the stencil plane attached, a word no capture has (the KMD validator refuses it: vstatus 24, SubD11 / SimpleBezier11 / HDRToneMappingCS11).  The stencil plane is neither
             * read nor written either way, so the pass is built as the captured D32 Load pass of g3_rgba8_l_d32_ls (ZLS 0x00088044, 0x7d8 0x01010000, no stencil words); the depth plane and its tag
             * plane sit first in the D32S8 allocation (agx_gen1_zls_size) */
            if (!g->nocol && g->z_load && !g->st_store && !g->st_load && !g->ms && !sc->depth.zv.on)
                g->has_stencil = 0;
        }
    }
    /* D.25: a pass may mix pipelines of the general pixel texture path (arrays by register, gentex) and of the template path, and its draws may bind other views between draws: every binding
     * (a template texture, or a register set of the scene with the launch's pack) is a launch key, and every launch has its own D5 slot (P: g_r_tex9, g_e_2pso_tex) */
    g->gentex = 0;
    for (i = 0; i < g->npack; i++)
        if (g->pps[i]->fs_gentex)
            g->gentex = 1;
    if (sc->ps_sets_over)
        return g_fail_split(g, "more than %u distinct sets of pixel t / s registers in one pass", AGX_SCENE_MAX_PSSETS);
    /* D.24: the pass is textured when any draw has a texture (the class lookup of agx_gen1_generate takes the same rule); D.25: or a draw of the general path has t registers bound */
    g->textured = 0;
    for (i = 0; i < sc->ndraws; i++) {
        const agx_scene_draw *d = &sc->draws[i];

        const agx_progpack *dp = g->pps[g->pipe_pack[d->pipeline < AGX_SCENE_MAX_PIPES ? d->pipeline : 0]];
        const uint64_t tm = ps_set_tmask(sc, d->ps_set);

        if ((d->has_texture && !((agx_gg_bits() & (AGX_GG_OITCHAIN | AGX_GG_VKD3DPSNOTEX)) && dp->fs_ps_img && !dp->fs_gentex && !dp->fs_tex_reg1 && dp->fs_has_tex != 1)) || (dp->fs_gentex && tm) || (dp->fs_tex_reg1 && dp->fs_tex_reg1 <= AGX_SCENE_MAX_TEX && ps_tbit(sc, d->ps_set, dp->fs_tex_reg1 - 1)))
            g->textured = 1;
    }
    if (G1_NOFS(g))
        g->textured = 0;                 /* a pipeline with no pixel shader samples nothing: textures bound to the pass are not part of the class */
    if (g->textured) {
        /* the distinct (texture, sampler) pairs of the template draws in order of first use; the first textured draw's is texture 0 (CAPTURE-G-GEN item 2: g_e_2pso_tex, A B A).
         * D.24: a draw without a texture, or whose (derived) pixel program does not sample, takes the binding of the draw before it (the first binding before the first bound draw): its launch
         * keeps a valid D5 slot the program never reads, and it starts no fragment-only launch of its own (DWM's passes mix textured and untextured quads).
         * D.25: a draw of the general path takes the key G1_TEX_SET | its register set */
        int first = -1;

        for (i = 0; i < sc->ndraws; i++) {
            const agx_scene_draw *d = &sc->draws[i];
            uint32_t j;
            const agx_progpack *dp = g->pps[g->pipe_pack[d->pipeline < AGX_SCENE_MAX_PIPES ? d->pipeline : 0]];
            const agx_scene_texture *dt;
            const agx_scene_sampler *ds;
            int has_t, has_s;

            if (dp->fs_gentex) {
                if (d->ps_set >= AGX_SCENE_MAX_PSSETS || d->ps_set >= ps_nsets(sc))
                    return g_fail_draw(g, i, "draw %u: register set %u of %u", i, d->ps_set, ps_nsets(sc));
                if (dp->fs_load_sampler + 1 > G1_MAX_SMP)
                    return g_fail(g, "the pixel program's Load sampler element %u is outside the sampler array (%u elements)", dp->fs_load_sampler, G1_MAX_SMP);
                g->draw_tex[i] = (uint16_t)(G1_TEX_SET | d->ps_set);
                g->sets_used |= 1ull << d->ps_set;
                if (first < 0)
                    first = (int)i;
                continue;
            }
            /* D.25: the template program names t<r> / s<q> (agx3c_result.tex_reg1 / smp_reg1): the view of that register in the draw's set, else the draw's texture / sampler (register 0,
             * or the one bound register) */
            {
                uint64_t tm, sm;
                const agx_scene_texture *tx;
                const agx_scene_sampler *sx;

                const uint32_t sk = d->ps_set < ps_nsets(sc) && d->ps_set < AGX_SCENE_MAX_PSSETS ? d->ps_set : 0;

                ps_set_get(sc, sk, &tm, &sm, &tx, &sx);
                dt = &d->texture; ds = &d->sampler; has_t = (int)d->has_texture; has_s = (int)d->has_sampler;
                if (dp->fs_tex_reg1 && dp->fs_tex_reg1 <= AGX_SCENE_MAX_TEX && ps_tbit_raw(sc, sk, dp->fs_tex_reg1 - 1)) {
                    dt = &tx[dp->fs_tex_reg1 - 1];
                    has_t = 1;
                }
                if (dp->fs_smp_reg1 && dp->fs_smp_reg1 <= AGX_SCENE_MAX_SMP && (sm >> (dp->fs_smp_reg1 - 1) & 1ull)) {
                    ds = &sx[dp->fs_smp_reg1 - 1];
                    has_s = 1;
                }
            }
            if (!has_t || (dp->fs_has_tex == 2 && !tex_usable(g, dt, has_s))) {
                g->draw_tex[i] = first >= 0 ? g->draw_tex[i - 1] : 0xffffu;      /* 0xffff: before the first binding (filled in below) */
                continue;
            }
            if (first < 0)
                first = (int)i;
            for (j = 0; j < g->ntex; j++)
                if (g->tex[j].draw >= 0 && !memcmp(dt, tex_src(g, &g->tex[j]), sizeof *dt) && !memcmp(ds, tex_smp(g, &g->tex[j]), sizeof *ds))
                    break;
            if (j == g->ntex) {
                const agx_scene_texture *t = dt;
                struct g1_tex *T;

                if (j == G1_MAX_TEXS)
                    return g_fail(g, "more than %u distinct textures / samplers in one pass", G1_MAX_TEXS);
                T = &g->tex[j];
                T->draw = (int)i;
                T->srcp = dt;
                T->smpp = ds;
                /* py build.py:_check_sampled (H): one 2-D texture and one sampler at slot 0 per launch, no blend constant, no sub-range colour target */
                T->fmt = agx_gen1_tex_format(t->null_view ? AGX_DXGI_R8G8B8A8_UNORM : t->dxgi_format);
                if (t->null_view) {
                    if (!has_s || !T->fmt)
                        return g_fail(g, "sampled texture: a NULL view without a sampler");
                } else if (t->desc_valid) {     /* GG2C3: a GPU-tiled texture: the scene's descriptor is written as it is, the row is a placeholder */
                    T->fmt = agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM);
                    if (!has_s || !T->fmt)
                        return g_fail(g, "sampled texture: a GPU-tiled texture without a sampler");
                } else if (has_s && rendered_source(t)) {
                    if (check_rendered(g, t, 0, &T->fmt))
                        return -1;
                } else if (!has_s || !T->fmt || (t->view_format != AGX_DXGI_UNKNOWN && t->view_format != t->dxgi_format) ||
                    t->most_detailed_mip != 0 || t->mip_levels == 0 || (!agx_gen1_tex_buildable(T->fmt, t->width, t->height, t->mip_levels) && !tex_inplace_form(t, T->fmt)))
                    return g_fail(g, "sampled texture: the generator builds 2-D textures of a format of agx_gen1_tex_format (the view in the texture's own format) of at most %ux%u, or up to %u "
                                  "per side when the storage fits 0x%x bytes of the constants pool, or sampled in place (D3D11-PATH D.14), with a sampler (py texstate.SAMPLED_FORMATS: the other formats' rows are not ported)",
                                  AGX_GEN1_MAX_TEX, AGX_GEN1_MAX_TEX, AGX_GEN1_MAX_DIM, AGX_GEN1_TEX_POOL_BUDGET);
                if (!t->null_view && t->swizzle != 0 && t->swizzle != 0x1688u)       /* D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING (0 = a scene that carries none) */
                    return g_fail(g, "sampled texture: a shader component mapping 0x%x other than the default (the state's swizzle is the format's)", t->swizzle);
                T->w = t->null_view ? 1u : t->width;
                T->h = t->null_view ? 1u : t->height;
                T->levels = t->null_view ? 1u : t->mip_levels;
                g->ntex++;
            }
            g->draw_tex[i] = (uint16_t)j;
        }
        if (first < 0) {
            /* D.24: textures are bound, but no draw whose program samples has one the generator builds: texture 0 is a 1x1 of zeros (the NULL-view form of 100) with a point / clamp sampler,
             * which no program of the pass reads */
            struct g1_tex *T = &g->tex[0];

            T->draw = -1;
            T->fmt = agx_gen1_tex_format(AGX_DXGI_R8G8B8A8_UNORM);
            T->w = T->h = T->levels = 1;
            g->ntex = 1;
        }
        for (i = 0; i < sc->ndraws && g->draw_tex[i] == 0xffffu; i++)
            g->draw_tex[i] = first >= 0 ? g->draw_tex[first] : 0;
        /* the general path's views: one texture per distinct view of the sets the draws name (set 0's first, in register order) */
        for (i = 0; i < ps_nsets(sc) && i < AGX_SCENE_MAX_PSSETS; i++) {
            uint64_t tm, sm;
            uint32_t r, q;
            const agx_scene_texture *tx;
            const agx_scene_sampler *sx;

            memset(g->set_gt[i], 0xff, sizeof g->set_gt[i]);
            if (!(g->sets_used >> i & 1u))
                continue;
            ps_set_get(sc, i, &tm, &sm, &tx, &sx);
            for (r = 0; r < AGX_SCENE_MAX_TEX; r++) {
                if (!ps_tbit_raw(sc, i, r))
                    continue;
                for (q = 0; q < g->ngt && memcmp(g->gt_src[q], &tx[r], sizeof tx[r]); q++)
                    ;
                if (q == g->ngt) {
                    if (q == G1_MAX_TEXS)
                        return g_fail(g, "more than %u distinct texture views of the general pixel texture path in one pass", G1_MAX_TEXS);
                    if (check_tex(g, &tx[r], r, &g->gt[q].fmt))
                        return -1;
                    g->gt[q].w = tx[r].null_view ? 1u : tx[r].width; g->gt[q].h = tx[r].null_view ? 1u : tx[r].height; g->gt[q].levels = tx[r].null_view ? 1u : tx[r].mip_levels;
                    g->gt_src[q] = &tx[r];
                    g->ngt++;
                }
                g->set_gt[i][r] = (uint8_t)q;
            }
            /* TEXFIX: a register below the set's texture count (gt_dims: the highest bound + 1, at least 1) with no view (an unbound or NULL SRV of a fresh list sends no op) is the
             * NULL view's 1x1 texture of zeros, not an all-zero state: an all-zero state samples nothing and the sample's destination kept the coordinates (Wine test_texture NULL rows:
             * 0x00002020 / 0x00002060 ..., the pixel position) */
            static const agx_scene_texture null_src = { .null_view = 1, .mip_levels = 1 };
            uint32_t nt = 1;

            for (r = 0; r < AGX_SCENE_MAX_TEX; r++)
                if (ps_tbit_raw(sc, i, r))
                    nt = r + 1;
            for (r = 0; r < nt; r++) {
                if (ps_tbit_raw(sc, i, r))
                    continue;
                for (q = 0; q < g->ngt && g->gt_src[q] != &null_src; q++)
                    ;
                if (q == g->ngt) {
                    if (q == G1_MAX_TEXS)
                        return g_fail(g, "more than %u distinct texture views of the general pixel texture path in one pass", G1_MAX_TEXS);
                    if (check_tex(g, &null_src, r, &g->gt[q].fmt))
                        return -1;
                    g->gt[q].w = g->gt[q].h = g->gt[q].levels = 1u;
                    g->gt_src[q] = &null_src;
                    g->ngt++;
                }
                g->set_gt[i][r] = (uint8_t)q;
            }
        }
        /* the 103 layout (byte for byte): every draw of the one pipeline of the general path names set 0 */
        g->gt_one = g->gentex && g->npack == 1 && g->ntex == 0 && g->sets_used == 1u;
        g->multitex = !g->gt_one && (g->ntex > 1 || g->gentex);      /* a template pass with one texture keeps its one slot at +0xb80 */
    }
    /* CAPIMPL2 (g4_vtex_* C): the vertex program's texture elements are views of the pass like the pixel ones (placed by build_texture); one array set per pass, written into D0 behind its table */
    g->vtex = 0;
    for (i = 0; i < g->npack; i++)
        if (g->pps[i]->vs_tex) {
            if (!g->pp->vs_tex || g->pps[i]->vs_ntex != g->pp->vs_ntex || g->pps[i]->vs_nsmp != g->pp->vs_nsmp)
                return g_fail(g, "vertex programs that sample in a pass whose first pipeline has another vertex texture map (CAPIMPL2: one D0 array set per pass)");
            g->vtex = 1;
        }
    if (g->vtex) {
        static const agx_scene_texture null_src = { .null_view = 1, .mip_levels = 1 };
        uint32_t k, q;

        if (sc->vs_varies)
            return g_fail_split(g, "a later draw binds other vertex-stage textures or samplers (CAPIMPL2: one D0 array set per pass)");
        memset(g->vs_gt, 0xff, sizeof g->vs_gt);
        for (k = 0; k < g->pp->vs_ntex; k++) {
            const agx_scene_texture *t = (sc->vs_tex_mask >> k & 1ull) ? &sc->vs_tex[k] : &null_src;

            for (q = 0; q < g->ngt && memcmp(g->gt_src[q], t, sizeof *t); q++)
                ;
            if (q == g->ngt) {
                if (q == G1_MAX_TEXS)
                    return g_fail(g, "more than %u distinct texture views in one pass", G1_MAX_TEXS);
                if (check_tex(g, t, k, &g->gt[q].fmt))
                    return -1;
                g->gt[q].w = t->null_view ? 1u : t->width; g->gt[q].h = t->null_view ? 1u : t->height; g->gt[q].levels = t->null_view ? 1u : t->mip_levels;
                g->gt_src[q] = t;
                g->ngt++;
            }
            g->vs_gt[k] = (uint8_t)q;
        }
    }
    if (sc->npipes == 0 || sc->ndraws == 0)
        return g_fail(g, "the pass has no pipeline or no draw");
    for (i = 0; i < sc->ndraws; i++) {
        const agx_scene_draw *d = &sc->draws[i];
        const agx_pso_state *a = &sc->pipes[d->pipeline == 0xffffffffu ? 0 : d->pipeline].state;

        if (d->pipeline == 0xffffffffu)
            return g_fail_draw(g, i, "draw %u: no pipeline in force", i);
        if (a->scissor_enable && !d->has_scissor)
            return g_fail_draw(g, i, "draw %u: scissor enabled with an empty rectangle (D3D11: no RSSetScissorRects = everything clipped; the draw is dropped)", i);
        /* LINES.md: triangle list / strip, line list / strip natively (py rules.primitive_class).  Points need a point-size vertex output, which agx3c has no slot for
         * (tools/agx3c/tests/test_s2a_vertex.py test_point_size_is_refused; py build.py: r_points has 9 outputs, the size one of them) */
        if (d->topology == AGX_TOPO_POINTLIST && !pipe_psize(g, d->pipeline))
            return g_fail_draw(g, i, "draw %u: point list (the AGX point primitive needs a point-size vertex output; agx3c has no point-size slot: LINES.md points)", i);
        if ((d->topology < AGX_TOPO_TRIANGLELIST || d->topology > AGX_TOPO_LINESTRIP) && d->topology != AGX_TOPO_POINTLIST)
            return g_fail_draw(g, i, "draw %u: topology %u (%s): no AGX primitive", i, d->topology, agx_gen1_topology_name(d->topology));
        /* generator v2: a draw without any vertex buffer is a class of its own (r2_t0 / r3_geo_*: no buffer, the constants heap starts with the driver tables: inline bytes 0, rule const_inline;
         * D0 +0xa0 stays 0); every draw of the pass must agree with draw 0 */
        {
            const uint32_t want = sc->pipes[d->pipeline].vs_stride ? sc->pipes[d->pipeline].vs_stride : 48u;

            if (!d->has_viewport)
                return g_fail_draw(g, i, "draw %u: no viewport in force (the class has one viewport)", i);
            /* a draw without a vertex buffer (a vertex-ID program) may follow draws with one (it names draw 0's cell and reads nothing); a draw WITH one in a pass whose draw 0 has none is another class */
            if (d->vb_mask != 0u && sc->draws[0].vb_mask == 0u)
                return g_fail_draw(g, i, "draw %u: a vertex buffer in a pass whose draw 0 has none (the class without a vertex buffer has no cell for it)", i);
            const agx_scene_pipeline *p1 = &sc->pipes[d->pipeline];

            if (p1->vt.n) {      /* GG4U2 V.2: every used slot is bound and has the stride the program was compiled for (stride_variant makes the variant) */
                for (uint32_t q = 0; q < p1->vt.n; q++) {
                    const uint32_t s = p1->vt.slot[q];

                    if (!d->vtab[q])
                        return g_fail_draw(g, i, "draw %u: the pipeline reads vertex buffer slot %u and no buffer is bound there (D3D11 reads zeros; the zero-page form is not built)", i, s);
                    if (p1->vt.step[q] != 1 && d->vb[s].stride_bytes != p1->vt.stride[q])
                        return g_fail_draw(g, i, "draw %u: the vertex buffer of slot %u has stride %u, the pipeline was compiled for %u (a slot table program bakes the strides)", i, s, d->vb[s].stride_bytes, p1->vt.stride[q]);
                }
            } else
            /* P9HANG round 23: slot 1 is read by a program compiled for it (its VA in U6/8 of the vertex window), with the stride it was compiled for */
            if (p1->vs_stride1) {
                if (!(d->vb_mask & 2u) || d->vb[1].gpu_va == 0)
                    return g_fail_draw(g, i, "draw %u: the pipeline fetches from vertex buffer slot 1 and no buffer is bound there (the fetch would read address 0)", i);
                if (d->vb[1].stride_bytes != p1->vs_stride1)
                    return g_fail_draw(g, i, "draw %u: the vertex buffer of slot 1 has stride %u, the pipeline was compiled for %u (the elements' extent)", i, d->vb[1].stride_bytes, p1->vs_stride1);
                if (g->pps[g->pipe_pack[d->pipeline]]->vs_uni_words < 8u)
                    return g_fail_draw(g, i, "draw %u: slot 1's VA needs U6/8 of the vertex window, the table of this pack holds %u words", i, g->pps[g->pipe_pack[d->pipeline]]->vs_uni_words);
            }
            if (!p1->vt.n && d->vb_mask > (p1->vs_stride1 ? 3u : 1u))
                return g_fail_draw(g, i, "draw %u: vertex buffers in slot mask 0x%x: only slot 0 is read (py build.py Plan: several vertex buffers)", i, d->vb_mask);
            if (!p1->vt.n && (d->vb_mask & 1u) && d->vb[0].stride_bytes != 0u && d->vb[0].stride_bytes != want)
                return g_fail_draw(g, i, "draw %u: the vertex buffer of slot 0 has stride %u, the pipeline was compiled for %u (general vertex mode bakes it into the fetch; 48 for the base captures: a stride variant has to be compiled)", i, d->vb[0].stride_bytes, want);
        }
        if (d->vb_mask != 0u && !vsrc_same(d, &sc->draws[0]) && !g->pps[g->pipe_pack[d->pipeline]]->vs_uni_words)
            return g_fail_draw(g, i, "draw %u: another vertex buffer (address / size) than draw 0: the pack's own vertex block has one buffer cell, a later launch needs the generator-v2 vertex block", i);
        if (d->count == 0 || d->instance_count == 0)
            return g_fail_draw(g, i, "draw %u: a count of zero", i);
        if (d->first_instance != sc->draws[0].first_instance && !sc->pipes[d->pipeline].vt.n && g->pps[g->pipe_pack[d->pipeline]]->vs_uni_words < AGX_BIND_UNI_WORDS)
            return g_fail_draw(g, i, "draw %u: several draws with different base instances (py build.py Plan); the table of this pack holds %u words, U9 (base instance) needs %u", i, g->pps[g->pipe_pack[d->pipeline]]->vs_uni_words, AGX_BIND_UNI_WORDS);
        /* cull mode, winding and depth clip may change between draws (a state-only PSO change: the cull record is re-emitted, emit_cull); the fill mode and the shaders may not */
        if (!g->multi && (sc->pipes[d->pipeline].vs_key != sc->pipes[sc->draws[0].pipeline].vs_key || sc->pipes[d->pipeline].ps_key != sc->pipes[sc->draws[0].pipeline].ps_key))
            return g_fail_draw(g, i, "draw %u: another shader pair or raster state than draw 0 (py build.py Plan: several pipelines are not ported)", i);
        if (d->indexed && (d->ib.format != AGX_INDEX_U16 && d->ib.format != AGX_INDEX_U32))
            return g_fail_draw(g, i, "draw %u: indexed without an index buffer", i);
    }
    for (i = 0; i < sc->npipes; i++) {
        const agx_scene_pipeline *p = &sc->pipes[i];

        /* GG4SPEC R: wireframe (fill 2) and a depth bias are built */
        if ((p->state.fill_mode != 3 && p->state.fill_mode != 2) || (p->state.cull_mode < 1 || p->state.cull_mode > 3) ||
            (p->state.have_blend && p->state.blend[0].logic_enable) || (p->state.alpha_to_coverage && !AGX_A2C_OK(p->sample_count)) || (p->sample_count > 1 && p->sample_count != g->ms) || (g->ms && p->sample_count != g->ms))   /* GG3M: the pipeline's sample count is the target's (rule msaa_pass) */
            return g_fail_draw(g, first_draw_of_pipe(g, i), "pipeline %u: fill other than solid, depth bias, logic operation, alpha to coverage or MSAA (py build.py Plan; not in the class)", i);   /* MSAAFIX3: single-sample alpha to coverage is the program's discard frame */
        if (g->has_stencil && p->state.stencil_enable) {
            const struct agx_stencil_face *f[2] = { &p->state.stencil_front, &p->state.stencil_back };

            for (int k = 0; k < 2; k++)
                if (f[k]->func < 1 || f[k]->func > 8 || f[k]->fail_op < 1 || f[k]->fail_op > 8 || f[k]->depth_fail_op < 1 || f[k]->depth_fail_op > 8 || f[k]->pass_op < 1 || f[k]->pass_op > 8)
                    return g_fail_draw(g, first_draw_of_pipe(g, i), "pipeline %u: stencil face %d with function %u / ops %u %u %u outside D3D12's", i, k, f[k]->func, f[k]->fail_op, f[k]->depth_fail_op, f[k]->pass_op);
        }
        /* BLEND.md: blending and a colour write mask are the pixel PROGRAM (and the FR2 pass type / mask): only a pipeline compiled at run time with its blend state has them */
        int hi_bm = 0;      /* GG3B (AGX_GG_MRT): a blended / masked target other than 0 is part of the program too */
        if (p->state.have_blend)
            for (uint32_t t = 1; t < p->num_rt && t < AGX_SCENE_MAX_RT; t++) {
                const agx_scene_blend_rt *bt = p->state.independent_blend ? &p->state.blend[t] : &p->state.blend[0];

                if (bt->enable || (bt->write_mask & 15u) != 15u)
                    hi_bm = 1;
            }
        if (p->state.have_blend && (p->state.blend[0].enable || (p->state.blend[0].write_mask & 15u) != 15u || hi_bm) && !g->pps[g->pipe_pack[i]]->fs_blend_key)   /* D.24: the pipeline's own pack */
            return g_fail_draw(g, first_draw_of_pipe(g, i), "pipeline %u: blending / a colour write mask needs the pixel program compiled with the blend state (a program pack's pixel program does not blend; BLEND.md)", i);
        if (g->has_depth && p->state.depth_enable && (p->state.depth_func < 1 || p->state.depth_func > 8))
            return g_fail_draw(g, first_draw_of_pipe(g, i), "pipeline %u: depth function %u", i, p->state.depth_func);
    }
    if (agx_gg_bits() & AGX_GG_ALPHASPLIT) {
        /* ALPHA2DRAW (PTRPASS.md: ptrpass variant A with one scissor): in ONE pass an opaque pipeline's draw followed by a draw whose pipeline reads the tile colour (blend, pass type Translucent) lost the
         * blend of every fractional-alpha pixel on hardware (the pointer's 25 percent shadow stayed the old destination; the opaque pixels were right).  The same two draws in two passes (a scissor change
         * splits them: variant A1 / B) and the blending draw first (variant E) were right, and the stream of the second launch group equals Apple's captured opaque-then-blend pass (g8_ms4_blend3,
         * MSAA-DECODE.md 3.1) word for word, so the cause is not a missing record.  Split before every tile-reading draw whose pipeline differs from the previous draw's (variant A: opaque then blend; variant D, ALPHASPLIT first round did not fire: both pipelines read the tile, still 3/24); the next segment starts with it as its draw 0. */
        for (i = 1; i < sc->ndraws; i++) {
            const agx_scene_draw *d = &sc->draws[i], *pd = &sc->draws[i - 1];

            if (d->pipeline >= AGX_SCENE_MAX_PIPES || pd->pipeline >= AGX_SCENE_MAX_PIPES || d->pipeline == pd->pipeline)
                continue;
            if (g->pps[g->pipe_pack[d->pipeline]]->fs_blend_tile) {   /* ALPHASPLIT2: ANY pipeline change before a tile-reading draw (ptrpass variant D: both pipelines blend, 3/24 without the split, HW 2026-11-30) */
                if (g->img) {
                    g->img->fail_kind = AGX_G1F_SPLIT;
                    g->img->fail_draw = i;
                }
                if (g->why && g->whycap)
                    snprintf(g->why, g->whycap, "a blending pipeline (tile read, Translucent) after a pipeline change in one pass (ALPHASPLIT: split at draw %u)", i);
                return -1;
            }
        }
    }
    return fetch_data(g);
}

/* GG3M: the MSAA class bits of a pack's key: 32 / 64 / 128 for "samples":2 / 4 / 8 (agxgen's key of the r_ms* donors), 0 for the single-sample packs */
static int pack_ms_class_pp(const agx_progpack *pp);
static int key_has(const agx_progpack *pp, const char *text)
{
    size_t n = strlen(text), i;

    for (i = 0; i + n <= pp->key_len; i++)
        if (memcmp(pp->key + i, text, n) == 0)
            return 1;
    return 0;
}

/* ---- PERF.md 11.7: which pass gets the history (later-pass) form of a dual pack ----
 * knob ClearHist (AGXUMD_CLEARHIST / HKLM\SOFTWARE\AgxUmd ClearHist, read once per process; agx_gen1_force_clearhist for tests), bits:
 *   1  the history form for the PROVEN formats in the plain class: rgba8_unorm (macOS r2_clrdraw_C_S + hardware 053: 16 gpubench hashes), bgra8_unorm / bgrx8 (hardware 053:
 *      fmt_bgrx PASS; the same pass bytes as bgra8: the read swizzle of a texture view is the only difference, not part of the pass)
 *   2  + the DERIVED formats: rgba8 sRGB, bgra8 sRGB, rgb10a2 unorm.  Hardware 053 showed their end-of-tile store right (the triangle of fmt_bgra_srgb / fmt_rgb10a2 passed,
 *      only the 2588 cleared pixels failed): only the clear colour pack of the background (and the load) program is rgba8.  Here it is the format's own pack, the same
 *      instructions as Apple's pixel epilogue of that format (FORMATS.md 4: packflt modes 0x10 / 0x11 for sRGB, packflt 14568 + lstcol 13995 #0x12 for rgb10a2)
 *   4  + the textured and the indexed class (the pass programs belong to the attachments, not the pipeline: macOS r3_rt_mip1 / r3_rt_cube3 run the same later-pass programs as
 *      r2_clrdraw_C_S under another pipeline, fs_vary against fs_min)
 * Never: a depth target (the later-pass form with depth, r2_clrd_*, is another program set and D1 layout), a Load pass (its own pack is already the later-pass form, LOAD.md),
 * the float formats (rgba16f, rg16f, r16f, r32f, rgba32f: hardware 053 failed every pixel, the end-of-tile block store op11834 #0x20018a0 is not theirs; the generic program
 * picks the store per format in a compare tree over the attachment descriptor, not decoded), rgba8 snorm, r8, rg8 (no evidence). */
static int g_clrh_bits = -1;

void agx_gen1_force_clearhist(int bits) { g_clrh_bits = bits; }

int agx_gen1_clearhist_bits(void)
{
    if (g_clrh_bits < 0)
        g_clrh_bits = (int)agx_kmt_knob("AGXUMD_CLEARHIST", "ClearHist", AGXUMD_DEF_CLEARHIST);
    return g_clrh_bits;
}

/* P9HANG.md round 8 test switches, read once per process (agx_gen1_force_p9tile for tests): 0 ClearHistStage, 1 TileTpr, 2 HistBg40 */
static int g_p9t[3] = { -1, -1, -1 };

void agx_gen1_force_p9tile(int stage, int tpr, int bg40) { g_p9t[0] = stage; g_p9t[1] = tpr; g_p9t[2] = bg40; }

static int p9tile_knob(int k)
{
    static const char *const env[3] = { "AGXUMD_CLEARHIST_STAGE", "AGXUMD_TILETPR", "AGXUMD_HISTBG40" }, *const reg[3] = { "ClearHistStage", "TileTpr", "HistBg40" };

    if (g_p9t[k] < 0)
        g_p9t[k] = agx_kmt_knob(env[k], reg[k], 0);
    return g_p9t[k];
}

/* SHDRGUARD (RE-ANSWER-CLASS37.md section 4.2, RECLASS37): every ldshdr site (AGX_PP_FORM_SHDR) of a placed item must still hold the address the resolver decided, after every per-item patch (tile_bpp_patch,
 * nv12_eot_patch, loadmx_patch, hist_patch, the p9tile knob).  The ldshdr (10 bytes) holds VA bits 6..7 in byte 0 (| 0x07), bits 8..15 in byte 1, the size class of the target record in byte 2 (0x40 | class << 3,
 * class = min(3, size / 128 - 1): checked as 0x58 for records of 512 bytes or more, else it must keep the pack's byte) and VA bits 16..47 in bytes 6..9.  A hand patch of +0x7c / +0x7e / +0x84 of an end-of-tile block (TXDEPTHEOT, CLASS37B, abandoned) moved the program pointer into the middle of the code:
 * a hang candidate.  A mismatch refuses the pass (no submit).  Always on: correct pointers pass, so the default output is byte-equal. */
static uint64_t shdr_decode(const uint8_t *b)
{
    return (uint64_t)(b[0] & 0xc0) | (uint64_t)b[1] << 8 | ((uint64_t)b[6] | (uint64_t)b[7] << 8 | (uint64_t)b[8] << 16 | (uint64_t)b[9] << 24) << 16;
}

/* test switch (agx_gen1_test_corrupt_shdr): flip bit 6 of byte 1 of the ldshdr at this item offset, after the patches and before the guard; 0 = off */
static uint32_t g_shdr_corrupt;

void agx_gen1_test_corrupt_shdr(uint32_t site_offset) { g_shdr_corrupt = site_offset; }

static int shdr_guard(g1 *g, uint32_t idx, uint8_t *buf)
{
    const agx_progpack *pp = g->pp;
    const agx_pp_item *it = &pp->items[idx];
    uint32_t j;

    for (j = 0; j < it->n_sites; j++) {
        const agx_pp_site *st = &pp->sites[it->first_site + j];
        uint64_t want = 0, got;
        uint8_t cls;
        int r;

        if (st->form != AGX_PP_FORM_SHDR || st->offset + 10u > it->length)
            continue;
        if (g_shdr_corrupt && st->offset == g_shdr_corrupt)
            buf[st->offset + 1] ^= 0x40;
        r = res_site_va(g, it, st, &want);
        if (r == -2)
            return -1;                               /* g->why was set by the resolver */
        if (r != 0) {
            const int ro = role_of_store(g, st->role);

            if (ro < 0)
                return g_fail(g, "item %s: ldshdr site +0x%x has no role %s (SHDRGUARD)", it->local, st->offset, st->role);
            want = rva(g, ro) + st->target;
        }
        got = shdr_decode(buf + st->offset);
        if (got != want)
            return g_fail(g, "item %s (%s): the ldshdr at +0x%x holds VA 0x%llx but the resolver placed 0x%llx: a hand patch moved the program pointer (SHDRGUARD, RECLASS37)", it->local, it->tag,
                          st->offset, (unsigned long long)got, (unsigned long long)want);
        cls = it->payload[st->offset + 2];           /* nothing rewrites the size-class byte: it is the pack's (a pack's small records keep the donor's class even when a compiled record grew: hardware-proven) */
        if ((st->flags & AGX_PP_SITE_RECORD) && st->ref_item >= 0 && (uint32_t)st->ref_item < pp->nitems &&
            (g->it_len[st->ref_item] ? g->it_len[st->ref_item] : pp->items[st->ref_item].length) >= 512)
            cls = 0x40 | 3 << 3;                     /* a record of 512 bytes or more (the 0x5fc0 uber end-of-tile program): size class 3, 0x58 */
        if (buf[st->offset + 2] != cls)
            return g_fail(g, "item %s (%s): the ldshdr at +0x%x has size-class byte 0x%02x, the target record needs 0x%02x (SHDRGUARD, RECLASS37)", it->local, it->tag, st->offset, buf[st->offset + 2], cls);
    }
    return 0;
}

/* P9HANG.md round 8 test switch D0C8 (AGXUMD_D0C8 = 1, HKLM D0C8), read once per process: D0 +0xc8 / +0xcc / +0xd0 = the +0x8 / +0xc / +0x10 words (Apple's second L5 triple) */
static int g_d0c8 = -1;

void agx_gen1_force_d0c8(int on) { g_d0c8 = on; }

static int d0c8_knob(void)
{
    if (g_d0c8 < 0)
        g_d0c8 = agx_kmt_knob("AGXUMD_D0C8", "D0C8", 0);
    return g_d0c8;
}

/* SECS6 (SECS6-DESIGN 4.1, the render twin of AGXUMD_SECPROBE_SLOT0 of agxumd_cfront.c): AGXUMD_SECPROBE_VB0=<hex va> replaces D0 +0xa0 (vertex_buffer_va) of the first draw, the address the vertex
 * shader loads its attributes from.  The declared extents, the user block and the vertex data are not touched: the job reads an address with no buffer behind it, which the KMD never validates (the
 * stream is the submitter's own capability).  Read per call with GetEnvironmentVariableA so an in-process SetEnvironmentVariable works.  Unset (the default) = nothing changes.  Returns 1 and *va
 * when set to 1..16 hex digits (an optional 0x), else 0.  The same parse as agx_cs_secprobe_parse (agxumd_cs.c), kept here so this file needs no compute object. */
#ifdef _MSC_VER
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char *name, char *buf, unsigned long size);
#endif
int agx_gen1_secprobe_vb0_parse(const char *text, uint64_t *va)
{
    uint64_t v = 0;
    unsigned n = 0;

    if (text == NULL || va == NULL)
        return 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text += 2;
    for (; *text != 0; text++, n++) {
        const char c = *text;
        const unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;

        if (d > 15 || n >= 16)
            return 0;
        v = v << 4 | d;
    }
    if (n == 0)
        return 0;
    *va = v;
    return 1;
}

static int secprobe_vb0(uint64_t *va)
{
#ifdef _MSC_VER
    char b[64];
    const unsigned long n = GetEnvironmentVariableA("AGXUMD_SECPROBE_VB0", b, sizeof b);

    return n > 0 && n < sizeof b && agx_gen1_secprobe_vb0_parse(b, va);
#else
    return agx_gen1_secprobe_vb0_parse(getenv("AGXUMD_SECPROBE_VB0"), va);
#endif
}

/* P9HANG.md round 9 switches, read once per process (agx_gen1_force_ldpar for tests):
 *   LoadCls (AGXUMD_LOADCLS = 1, HKLM LoadCls): pipeline_class_838 = 3 in a Load pass (Apple's rendered-then-Load pass; the Load pack's 2 is its framebuffer-fetch donor's)
 *   LoadApple (AGXUMD_LOADAPPLE, HKLM LoadApple): pipelines derived from the Load template get the ESL blocks of Apple's Load pass (= its Clear pass):
 *     1 both blocks, 2 only the vertex launch block, 3 only the pixel block */
static int g_ldpar[2] = { -1, -1 };

void agx_gen1_force_ldpar(int cls, int apple) { g_ldpar[0] = cls; g_ldpar[1] = apple; }

static int ldpar_knob(int k)
{
    static const char *const env[2] = { "AGXUMD_LOADCLS", "AGXUMD_LOADAPPLE" }, *const reg[2] = { "LoadCls", "LoadApple" };

    if (g_ldpar[k] < 0)
        g_ldpar[k] = agx_kmt_knob(env[k], reg[k], 0);
    return g_ldpar[k];
}

/* P9HANG.md round 10, UmaApple (AGXUMD_UMAAPPLE, HKLM UmaApple), read once per process: the 3D pool request of a pass with a staging pixel program
 *   1 = Apple's words for its kx8 pass (uma3d_ideal_pool 0x37b0000, uma3d_word2 0x2b1, CAPTURE-LOAD-DIFF.md) wherever ours asks for more;
 *   2 = the request of the same pass without the pixel stage's staging bytes */
static int g_uma_apple = -1;

void agx_gen1_force_uma_apple(int v) { g_uma_apple = v; }

static int uma_apple_knob(void)
{
    if (g_uma_apple < 0)
        g_uma_apple = agx_kmt_knob("AGXUMD_UMAAPPLE", "UmaApple", 0);
    return g_uma_apple;
}

/* the largest specTPR X (staging words / 2) of the pass's pixel programs, read from their ESL blocks */
static uint32_t pass_fs_x(const g1 *g)
{
    uint32_t i, x = 0;

    for (i = 0; i < g->npack; i++) {
        const agx_progpack *pk = g->pps[i];
        const int32_t fi = pk->npipes == 1 ? pk->pipes[0].fs_esl : -1;
        const int q = fi >= 0 ? agx_pipe_fs_esl_tex_word(pk->items[fi].payload, pk->items[fi].length) : -1;

        if (q >= 0) {
            const uint32_t v = (uint32_t)(pk->items[fi].payload[q] | pk->items[fi].payload[q + 1] << 8) >> 6;

            if (v > x)
                x = v;
        }
    }
    return x;
}

/* 0 = the generic (first-use) form, 1 = the history form, 2 = the history form with the format's own background colour pack */
static int hist_form(const g1 *g)
{
    const int bits = agx_gen1_clearhist_bits();
    /* P9HANG.md round 8: a pixel program staging more than ClearHistStage words got nothing stored under the history programs and a near-correct picture under the generic ones (156) */
    const uint32_t stage_max = (uint32_t)p9tile_knob(0);

    if (!g->dual || !(bits & 1) || g->load || g->has_depth || !g->rtf || g->ncolor > 1)   /* CAPTURE-G-GEN 10: the history programs are r2_clrdraw_C_S's one-target pair */
        return 0;
    if (stage_max && 2 * pass_fs_x(g) > stage_max)
        return 0;
    if ((g->textured || g->indexed) && !(bits & 4))
        return 0;
    switch (g->rtf->abi) {
    case AGX_FMT_RGBA8_UNORM:
    case AGX_FMT_BGRA8_UNORM:
    case AGX_FMT_BGRX8_UNORM:
        return 1;
    case AGX_FMT_RGBA8_SRGB:
    case AGX_FMT_BGRA8_SRGB:
    case AGX_FMT_RGB10A2_UNORM:
        return (bits & 2) ? 2 : 0;
    default:
        return 0;
    }
}

/* The colour pack + store + end of the two background programs of r2_clrdraw_C_S (captured bytes of the rgba8 form, checked before the patch) and the format variants (our encoding:
 * tools/agx3asm/agx3mcasm.py `asm` on Apple's MC emitter, sources and the round-trip check in tools/agxfill/hist-bg.py).  Background (code/7c6af222, +0x80): packflt x2 of the clear colour U2..U5, lstcol, end;
 * load (code/3d1c9fb5, +0xd2: behind the sample of the target into R0..R3): packflt x2 of R0..R3, lstcol, end.  40 bytes each; a shorter variant is padded with zero bytes (behind end). */
#define HIST_PATCH_LEN 40u
/* op10246 R0L, #0x40, #0x10, U2/4, U3/4; op10246 R0H, #0x0, #0x11, U4/4, U5/4; op13971 R0, #0x10, #0xf0; end */
/* op10246 R0L, #0x1000000, #0x10, R0, R1; op10246 R0H, #0x0, #0x11, R2, R3; op13971 R0, #0x10, #0xf0; end */
/* op14568 R0, #0x40, #0x8, U2/4, U3/4, U4/4, U5/4; op13995 R0, #0x10, #0x12; end */
/* op14568 R0, #0x1000000, #0x8, R0, R1, R2, R3; op13995 R0, #0x10, #0x12; end */

/* the variant of one background code record (load = the partial background / load program), NULL = keep the record's rgba8 bytes */
const uint8_t *agx_gen1_hist_bg_variant(uint32_t abi, int load, uint32_t *at)
{
    *at = load ? 0xd2u : 0x80u;
    switch (abi) {
    case AGX_FMT_RGBA8_SRGB:
    case AGX_FMT_BGRA8_SRGB:
        return load ? hist_ld_srgb : hist_bg_srgb;
    case AGX_FMT_RGB10A2_UNORM:
        return load ? hist_ld_rgb10a2 : hist_bg_rgb10a2;
    default:
        return NULL;
    }
}

static int hist_patch(g1 *g, const agx_pp_item *it, uint8_t *buf)
{
    const int load = !strcmp(it->tag, "partial_background_code");
    uint32_t at;
    const uint8_t *v;

    if (!load && strcmp(it->tag, "background_args_code") != 0)
        return 0;
    v = agx_gen1_hist_bg_variant(g->clrh_abi, load, &at);
    if (!v)
        return 0;
    if (it->length < at + HIST_PATCH_LEN || memcmp(buf + at, load ? hist_ld_rgba8 : hist_bg_rgba8, HIST_PATCH_LEN) != 0)
        return g_fail(g, "history pass program %s: the rgba8 colour pack is not at +0x%x (not r2_clrdraw_C_S's record): no format variant", it->local, at);
    memcpy(buf + at, v, HIST_PATCH_LEN);
    return 0;
}

/* py s1.rechain / rule usc_chain (H): a code record that grew pushes the records behind it; here only as far as needed (a gap the donor left behind a record absorbs the growth: the
 * M2 vertex record 320 -> 512 bytes fits as before): items of the USC pool in donor order, each at its donor offset plus the shift so far, the shift grows by the overlap with the previous item */
static int pass_set_skipped(const g1 *g, const agx_pp_item *it)
{
    /* a dual pack (PERF.md 11.7): the set of pass programs this pass does not place */
    return g->dual && !strcmp(it->kind, g->clrh ? "pass_program" : "pass_program_hist");
}

/* SHDRGUARD test switch (agx_gen1_test_usc_pad): every USC record from canonical offset 0x2000 up moves behind this many extra bytes (a different heap placement of the end-of-tile record, as the
 * allocation order of a real process gives); 0 = off (the default: the layout is unchanged) */
static uint32_t g_usc_pad;

void agx_gen1_test_usc_pad(uint32_t bytes) { g_usc_pad = bytes & ~0x3fu; }

static void usc_chain_shifts(const g1 *g, const agx_progpack *pp, uint32_t *shift)
{
    uint32_t order[AGX_PP_MAX_ITEMS], n = 0, i, j, sh = 0, prev_end = 0;

    for (i = 0; i < pp->nitems && i < AGX_PP_MAX_ITEMS; i++) {
        shift[i] = 0;
        if (!strcmp(pp->items[i].role, "USC") && strcmp(pp->items[i].family, "esl") != 0 && !pass_set_skipped(g, &pp->items[i]))
            order[n++] = i;
    }
    for (i = 0; i < n; i++)
        for (j = i + 1; j < n; j++)
            if (pp->items[order[j]].offset < pp->items[order[i]].offset) {
                uint32_t t = order[i];

                order[i] = order[j];
                order[j] = t;
            }
    for (i = 0; i < n; i++) {
        const agx_pp_item *it = &pp->items[order[i]];
        uint32_t off = it->offset + sh;

        if (g_usc_pad && it->offset >= 0x2000 && (i == 0 || pp->items[order[i - 1]].offset < 0x2000)) {
            sh += g_usc_pad;
            off = it->offset + sh;
        }
        if (prev_end > off) {
            sh += (prev_end - off + 0x3f) & ~0x3fu;
            off = it->offset + sh;
        }
        shift[order[i]] = sh;
        prev_end = off + it->length;
    }
}

/* the vertex uniform words of draw i with the root-constant slots' CBV pairs pointing at their copies in the constants pool */
static void draw_uni(const g1 *g, uint32_t i, uint32_t w[AGX_BIND_UNI_WORDS])
{
    memcpy(w, g->sc->draws[i].vs_uni, AGX_BIND_UNI_WORDS * sizeof w[0]);
    for (uint32_t s = 0; s < AGX_BIND_CBV_SLOTS; s++)
        if (g->draw_rc[i][s] != 0xffffffffu) {
            uint64_t va = g->img->pool[R_CONST].va + g->draw_rc[i][s];

            w[AGX_BIND_UNI_CBV(s)] = (uint32_t)va;
            w[AGX_BIND_UNI_CBV(s) + 1] = (uint32_t)(va >> 32);
        }
}

/* launches: a new one starts at a draw whose vertex buffer or loaded vertex-uniform words (U2.., the words the table of the pack holds) differ from the draw before; one launch with one table
 * is what the pack's own vertex block can serve.  Without a table (pack's own block) the draws cannot differ (plan refused) and there is one launch. */
static int fs_words_differ(const g1 *g, uint32_t a, uint32_t b)
{
    const agx_progpack *p = g->pps[g->pipe_pack[g->sc->draws[b].pipeline]];

    return p->fs_uni_words && (memcmp(g->sc->draws[a].fs_uni + 4, g->sc->draws[b].fs_uni + 4, (AGX_BIND_PS_UNI_WORDS - 4) * sizeof(uint32_t)) != 0 ||
                               (p->fs_xl && memcmp(g->sc->draws[a].fs_unix, g->sc->draws[b].fs_unix, sizeof g->sc->draws[a].fs_unix) != 0));
}

/* A launch whose vertex side is the same as the draw before but whose pixel side differs (another pixel CBV table, another texture / sampler) is a FRAGMENT-ONLY launch: macOS emits just a
 * PppFs with a fresh fragment ESL block copy and no vertex state (P: g_e_fsbuf_offs: one vdm_state, three PppFs at D3+0x700 / 0x7c0 / 0x880; g_e_2pso_tex: PppFs only, D5 slot per launch) */
/* D.25: the arrays of a slot of the general path for the pixel program of pack pk and register set `set`: nt texture states (element r = t<r>, at least one), ns user samplers (element r = s<r>
 * of the samplers the program names, smask), ne sampler elements in all (the driver's default at ns, the Load sampler at pk->fs_load_sampler) */
static void gt_dims(const g1 *g, const agx_progpack *pk, uint32_t set, uint32_t *nt, uint32_t *ns, uint32_t *ne, uint64_t *smask)
{
    uint64_t tm, sm;
    uint32_t r;
    const agx_scene_texture *tx;
    const agx_scene_sampler *sx;

    ps_set_get(g->sc, set, &tm, &sm, &tx, &sx);
    /* a D3D11On12 draw binds s0..s15 (null samplers in the unused ones): only the samplers the compiled pixel program names are built, so the Load sampler element behind them is free */
    if (pk->fs_smp_used)
        sm &= pk->fs_smp_used;
    /* run 152 (DWM, BIND+0xda2): element fs_load_sampler is the Load sampler, so the program names no user sampler there; a bound s<fs_load_sampler> (D3D11 apps bind s0 next to a Load-only
     * program: fs_load_sampler 0, no sampler named) is not built, it would overwrite the Load sampler's record with another byte */
    if (pk->fs_load_sampler < 32)
        sm &= ~(1ull << pk->fs_load_sampler);
    *nt = 1;
    *ns = 0;
    for (r = 0; r < AGX_SCENE_MAX_TEX; r++) {
        if (ps_tbit_raw(g->sc, set, r))
            *nt = r + 1;
        if (r < AGX_SCENE_MAX_SMP && (sm >> r & 1ull))
            *ns = r + 1;
    }
    *ne = pk->fs_load_sampler + 1 > *ns + 1 ? pk->fs_load_sampler + 1 : *ns + 1;
    *smask = sm;
}

/* D.25: the binding table at D5 tab (texture-state array at ta, sampler array at sa) of the general path for pack pk and register set `set` (CAPTURE-G-COMPILER.md 12.3): element r = the view bound
 * to t<r> / s<r> (zero for an unbound register), sampler element ns = the driver's default sampler (the template's element 1 behind its one sampler), element fs_load_sampler = the default Load
 * sampler (point, clamp; Apple's captured word, INTEGRATION.md 013).  first: the scene block's sampler record (+0x40) is this slot's s0, or the Load form without an s0 */
/* CAPIMPL2 (g4_vtex_vb C: +0xa0 states, +0xa8 samplers, +0xb0 the stage_in buffer): turn a D0 table (entry 0 the vertex buffer, entries 1..15 = U2..U31 of agx_pipe_d0_table_xl) into the table of a
 * vertex program that samples: entry 0 = the texture-state array, entry 1 = the sampler array (both behind the table of the D0 at d0_va), entry e >= 2 = the old entry e - 2 (U(w + 4) = old U(w)) */
static void vtex_table(uint8_t tab[AGX_PIPE_D0_TABLE_XL_LEN], uint64_t d0_va, const agx_progpack *pk)
{
    const uint64_t ta = d0_va + 0x120u, sa = ta + 0x20u * pk->vs_ntex;
    uint32_t k;

    memmove(tab + 0x10, tab, AGX_PIPE_D0_TABLE_XL_LEN - 0x10);
    for (k = 0; k < 8; k++) {
        tab[k] = (uint8_t)(ta >> (8 * k));
        tab[8 + k] = (uint8_t)(sa >> (8 * k));
    }
}

/* CAPIMPL2: D0 of a pass whose vertex program samples: the table (vtex_table on D0 + 0xa0), the texture states at D0 + 0x120 (element k = view vs_gt[k]), the samplers behind them (element j = the
 * vertex s register of element j, a NULL sampler = zeros) and the Load sampler at element vs_nsmp (Apple's word 0x0000071b680f0000, g4_vtex_lod C: the vertex stage has no default sampler slot) */
static int vtex_d0(g1 *g, uint8_t *b, uint32_t d0_off)
{
    const agx_progpack *pk = g->pp;
    const agx_scene_sampler *sx = g->sc->vs_smp;
    const uint64_t lw = 0x0000071b680f0000ull;
    struct agx3_tex_state_read ts;
    uint32_t k, w[8];
    uint8_t *st = b + 0x120, *sp = st + 0x20 * pk->vs_ntex;

    vtex_table(b + 0xa0, rva(g, R_DESC) + d0_off, pk);
    for (k = 0; k < pk->vs_ntex; k++) {
        const struct g1_tex *T = &g->gt[g->vs_gt[k]];

        if (g->gt_src[g->vs_gt[k]]->desc_valid)
            memcpy(st + 0x20 * k, g->gt_src[g->vs_gt[k]]->desc, AGX3_TEX_STATE_READ_LENGTH);
        else {
            tex_state(g, T, &ts);
            agx3_tex_state_read_pack(w, &ts);
            pack_words_to(st + 0x20 * k, w, AGX3_TEX_STATE_READ_LENGTH / 4);
        }
    }
    for (k = 0; k < pk->vs_nsmp; k++) {
        if (!(g->sc->vs_smp_mask >> k & 1ull))
            continue;
        uint64_t sw;

        if (smp_word_gg(g, &sx[k], &sw))
            return -1;
        smp_word_bytes(sp + 0x20 * k, sw);
    }
    memcpy(sp + 0x20 * pk->vs_nsmp, &lw, 8);
    return 0;
}

static int gt_write(g1 *g, const agx_progpack *pk, uint32_t set, uint32_t tab, uint32_t ta, uint32_t sa, const struct agx3_sampler *dflt, int first)
{
    struct agx3_d5_bind_table bt;
    struct agx3_tex_state_read ts;
    smpl sm;
    uint64_t smask, tm, sm0;
    uint32_t nt, ns, ne, r, w[8];
    uint8_t b[32];
    const agx_scene_texture *tx;
    const agx_scene_sampler *sx;

    gt_dims(g, pk, set, &nt, &ns, &ne, &smask);
    ps_set_get(g->sc, set, &tm, &sm0, &tx, &sx);
    memset(&bt, 0, sizeof bt);
    bt.tex_array_va = rva(g, R_BIND) + ta;
    bt.sampler_array_va = rva(g, R_BIND) + sa;
    agx3_d5_bind_table_pack(w, &bt);
    pack_words_to(b, w, AGX3_D5_BIND_TABLE_LENGTH / 4);
    if (put(g, R_BIND, tab, b, AGX3_D5_BIND_TABLE_LENGTH, "D5 binding table"))
        return -1;
    for (r = 0; r < nt; r++) {
        const int tfx = g->set_gt[set][r] != 0xffu;      /* TEXFIX: an unbound register below nt names the NULL view's texture */
        if ((tfx || ps_tbit_raw(g->sc, set, r)) && g->set_gt[set][r] != 0xffu && g->gt_src[g->set_gt[set][r]]->desc_valid) {
            memcpy(b, g->gt_src[g->set_gt[set][r]]->desc, AGX3_TEX_STATE_READ_LENGTH);     /* GG2C3: the descriptor of agx_texdesc_read */
        } else if ((tfx || ps_tbit_raw(g->sc, set, r)) && g->set_gt[set][r] != 0xffu) {
            tex_state(g, &g->gt[g->set_gt[set][r]], &ts);
            agx3_tex_state_read_pack(w, &ts);
            pack_words_to(b, w, AGX3_TEX_STATE_READ_LENGTH / 4);
        } else
            memset(b, 0, AGX3_TEX_STATE_READ_LENGTH);
        if (put(g, R_BIND, ta + 32 * r, b, AGX3_TEX_STATE_READ_LENGTH, "texture state"))
            return -1;
    }
    if (first)
        g->sampler_word = 0;
    for (r = 0; r < ns; r++) {
        if (r == pk->fs_load_sampler)
            continue;                          /* the Load sampler's element (written below), never a user sampler's or a null one */
        if ((smask >> r & 1ull)) {
            uint64_t sw;

            if (smp_word_gg(g, &sx[r], &sw))
                return -1;
            smp_word_bytes(b, sw);
            if (r == 0 && first)
                g->sampler_word = sw;
        } else
            memset(b, 0, 8);
        if (put(g, R_BIND, sa + 0x20 * r, b, 8, "sampler state"))
            return -1;
    }
    agx3_sampler_pack(w, dflt);
    pack_words_to(b, w, 2);
    if (put(g, R_BIND, sa + 0x20 * ns, b, 8, "the driver's default sampler"))
        return -1;
    memset(&sm, 0, sizeof sm);                 /* point, clamp to edge, lod 0..15: the Load sampler, and the scene block's record without an s0 */
    sm.lod_max = 15.0f;
    if (first && (!(sm0 & 1ull) || pk->fs_load_sampler == 0))     /* the Load sampler is also s0's element when the program has no sampler of its own */
        g->sampler_word = sampler_word(&sm);
    {
        const uint64_t lw = 0x0000071b680f0000ull;     /* INTEGRATION.md 013: Apple's word for the implicit sampler of `read` (capture c_tex_read; agxumd_cs.h AGX_CS_LOAD_SAMPLER_WORD) */

        memcpy(b, &lw, 8);
    }
    if (pk->fs_load_sampler != ns && put(g, R_BIND, sa + 0x20 * pk->fs_load_sampler, b, 8, "the Load sampler"))
        return -1;
    (void)ne;
    return 0;
}

static int assign_launches(g1 *g)
{
    const agx_scene *sc = g->sc;
    uint32_t i, w;

    g->nlaunch = 1;
    g->launch[0].vb = 0;
    g->launch[0].pack = 0;
    g->launch[0].frag_only = 0;
    g->launch[0].draw0 = 0;
    g->launch[0].tex = g->draw_tex[0];
    g->draw_launch[0] = 0;
    for (i = 1; i < sc->ndraws; i++) {
        uint32_t pk = g->pipe_pack[sc->draws[i].pipeline], pk0 = g->pipe_pack[sc->draws[i - 1].pipeline];
        int differ = g->draw_vb[i] != g->draw_vb[i - 1] || pk != pk0;       /* another shader pair = a launch group of its own (r2_t_2pso_*) */
        int fdiffer;

        w = g->pps[pk]->vs_uni_words;

        if (w > 2 && !differ)
            differ = memcmp(sc->draws[i].vs_uni + 2, sc->draws[i - 1].vs_uni + 2, ((w > AGX_BIND_UNI_WORDS ? AGX_BIND_UNI_WORDS : w) - 2) * sizeof(uint32_t)) != 0;
        if (w == AGX_PIPE_UNI_WORDS_XL && !differ)                           /* BINDLIM: U10..U31 */
            differ = memcmp(sc->draws[i].vs_unix, sc->draws[i - 1].vs_unix, sizeof sc->draws[i].vs_unix) != 0;
        for (uint32_t s = 0; s < AGX_BIND_CBV_SLOTS && !differ; s++)      /* root constants: other values = other table (only the slots the table loads) */
            if (AGX_BIND_UNI_CBV(s) < w)
                differ = sc->draws[i].rc_n[s] != sc->draws[i - 1].rc_n[s] || memcmp(sc->draws[i].rc_w[s], sc->draws[i - 1].rc_w[s], sc->draws[i].rc_n[s] * sizeof(uint32_t)) != 0;
        fdiffer = fs_words_differ(g, i - 1, i) || g->draw_tex[i] != g->draw_tex[i - 1];
        if (differ || fdiffer) {
            g->launch[g->nlaunch].vb = g->draw_vb[i];
            g->launch[g->nlaunch].pack = pk;
            g->launch[g->nlaunch].frag_only = !differ;
            g->launch[g->nlaunch].draw0 = i;
            g->launch[g->nlaunch].tex = g->draw_tex[i];
            g->nlaunch++;
        }
        g->draw_launch[i] = g->nlaunch - 1;
    }
    /* D.25: the D5 slots, back to back from 0xb80 (P: g_r_tex9 D5 +0xd80 / +0xe40, g_e_2pso_tex +0xb80 / +0xc00 / +0xc80): a template slot is 0x80 bytes, a slot of the general path holds its
     * binding table, its texture-state array and its sampler array (gt_dims) */
    g->slots_end = 0xb80u + 0x80u;
    if (g->multitex) {
        uint32_t off = 0xb80u, k;

        for (k = 0; k < g->nlaunch; k++) {
            uint32_t nt, ns, ne;
            uint64_t sm;

            g->launch[k].slot = off;
            if (g->launch[k].tex & G1_TEX_SET) {
                gt_dims(g, g->pps[g->launch[k].pack], g->launch[k].tex & ~G1_TEX_SET, &nt, &ns, &ne, &sm);
                off += 0x20u + 0x20u * nt + 0x20u * ne;
            } else
                off += 0x80u;
        }
        g->slots_end = off;
    }
    return 0;
}

static uint32_t round_up_10000(uint64_t n) { return (uint32_t)((n + 0xffffu) & ~(uint64_t)0xffffu); }

/* P-3 (M2-PREP 68 follow-up, many_draws_10k): the pool sizes of a pass that has more draws or launches than the proven scenes (<= 64 draws, <= 16 launches).  A pass inside those limits keeps the base
 * sizes and so every address of the proven layouts.  Bounds, per item (a bound, not the exact use: the placement checks every reserve against the pool):
 *   stream: the first launch group is 29 words, a later group <= 19, a draw <= 11 (restart, index list, buffer, count / instances / start / extra, trailer) plus two state re-emits (6): 192 bytes a draw + 1 KiB;
 *   STATE: a later launch group writes fs 28 + os 20 + fr 28 + fr2 20 + cull 8 = 104 bytes of records, 0x80 each;
 *   ESLV / ESLF / ETAB / DESC: the later launch's copies (reserve sites in agx_g1_build_multi), 0x40 aligned;
 *   CONST: the inline copies (vertex buffers, one per distinct root-constant set) shift every donor item of the pool, so the pool grows by the inline bytes. */
static void grow_pools(g1 *g)
{
    const agx_scene *sc = g->sc;
    uint64_t stbytes = 0x400u + 192ull * sc->ndraws, eslv = 0, eslf = 0, etab = 0;
    uint32_t k;

    if (stbytes > g->psize[R_STREAM])
        g->psize[R_STREAM] = round_up_10000(stbytes);
    if (g->inline_bytes > 0x10000u)
        g->psize[R_CONST] += round_up_10000(g->inline_bytes);
    if (g->region && g->indexed && icopy_bytes(g) > 0x4000u)    /* P9HANG round 18: the region regime's copies behind +0x4d00 (inline_bytes 0) grow the pool too, now that every index buffer below 2^40 is copied */
        g->psize[R_CONST] += round_up_10000(round_up_100(vcopy_bytes(g)) + icopy_bytes(g));
    if (g->region && g->xvb_region_bytes)    /* REGIONVTAB */
        g->psize[R_CONST] += round_up_10000(g->xvb_region_bytes);
    {   /* D.24: many shader pairs / launches.  USC: the pipeline records of every pack after the first go behind the first pack's items (0x40 aligned); BIND: a D5 slot of 0x80 per launch from 0xb80.
         * A pass inside the old limits (4 pairs) keeps the base sizes: the growth starts only past the base pool */
        uint64_t usc = 0, usc0 = 0, bind = g->multitex ? (uint64_t)g->slots_end + 0x80u : 0;
        uint32_t j, i;

        for (j = 0; j < g->npack; j++)
            for (i = 0; i < g->pps[j]->nitems; i++) {
                const agx_pp_item *it = &g->pps[j]->items[i];

                if (!strcmp(it->role, "USC") && j == 0 && it->offset + it->length > usc0)
                    usc0 = it->offset + it->length;          /* the first pack: its items at their donor offsets (+ the record growth: the 0x2000 slack below) */
                else if (!strcmp(it->role, "USC") && j > 0 && !strncmp(it->local, "pipeline", 8))
                    usc += (it->length + 0x7fu) & ~0x3fu;    /* the others: behind everything of the first pack */
            }
        usc += usc0;
        /* the pack's code needs more than the base pool: the pool grows and moves behind the last pool (the base gap at 2^40 stays, so the render targets keep their VA, like CONST / ETAB);
         * a USC pool away from 2^40 is proven on hardware by pairs12 (shader fields are 2^40-relative, 28 bits of 64 bytes) */
        if (g->npack > 4 && usc + 0x2000u > g->psize[R_USC]) {   /* a pass inside the old 4-pair limit keeps its layout byte for byte */
            g->psize[R_USC] = round_up_10000(usc + 0x2000u);
            g->usc_moved = 1;
        } else if (g->npack <= 4) {
            /* run 152 (DWM: 2..5 packs of 0xb00 / 0x900 byte code behind a first pack that already reaches 0xe000+): up to 4 packs the base pool stays while the exact need fits (the proven layouts
             * are unchanged); when it does not, the pool grows like the many-pair pass instead of the list being refused.  The exact need: the first pack's items with their chain shifts, then
             * every later pack's pipeline items at 0x40 alignment (the reserve sites of agx_g1_build_multi) */
            uint32_t sh[AGX_PP_MAX_ITEMS], need = 0;

            usc_chain_shifts(g, g->pps[0], sh);
            for (i = 0; i < g->pps[0]->nitems && i < AGX_PP_MAX_ITEMS; i++) {
                const agx_pp_item *it = &g->pps[0]->items[i];

                if (!strcmp(it->role, "USC") && strcmp(it->family, "esl") != 0 && !pass_set_skipped(g, it) && it->offset + sh[i] + it->length > need)
                    need = it->offset + sh[i] + it->length;
            }
            for (j = 1; j < g->npack; j++)
                for (i = 0; i < g->pps[j]->nitems; i++) {
                    const agx_pp_item *it = &g->pps[j]->items[i];

                    if (!strcmp(it->role, "USC") && strcmp(it->family, "esl") != 0 && !strncmp(it->local, "pipeline", 8))
                        need = ((need + 0x3fu) & ~0x3fu) + it->length;
                }
            if (need > g->psize[R_USC]) {
                g->psize[R_USC] = round_up_10000(need + 0x2000u);
                g->usc_moved = 1;
            }
        }
        if (bind > g->psize[R_BIND])
            g->psize[R_BIND] = round_up_10000(bind);
    }
    if (g->nlaunch <= G1_BASE_LAUNCH)
        return;
    for (k = 1; k < g->nlaunch; k++) {
        const agx_progpack *pk = g->pps[g->launch[k].pack];
        const agx_pp_pipe *pl = &pk->pipes[0];

        eslv += (pk->items[pl->vs_esl].length + 0x7fu) & ~0x3fu;
        eslf += pl->fs_esl >= 0 ? (pk->items[pl->fs_esl].length + 0x7fu) & ~0x3fu : 0u;
        etab += (pl->vs_const >= 0 ? ((pk->items[pl->vs_const].length + 0x7fu) & ~0x3fu) : 0) + 0xc0u;
    }
    g->psize[R_STATE] += round_up_10000(0x80ull * g->nlaunch);
    g->psize[R_ESLV] += round_up_10000(eslv);
    g->psize[R_ESLF] += round_up_10000(eslf);
    g->psize[R_ETAB] += round_up_10000(etab);
    g->psize[R_DESC] += round_up_10000(0x20ull * g->nlaunch);
}

/* PERF.md section 8 (GenFast bit 2): the placed bytes of a later launch's items, per pack, for the next launch of that pack (byte for byte what place_item writes):
 *   the vertex uniform record before its table: the same for every launch of the pack (no override is set while it is placed);
 *   the fragment ESL block: the same for the same D5 slot and pixel record (ov_slot, ov_fs_rec);
 *   the vertex ESL block: its sites resolve to the launch's record copy (const_off) or cell (cell_off) plus a constant, or to a fixed VA.  Two placements (launches A and B) give each site's class
 *   (fixed / follows const_off / follows cell_off); A rebuilt for B from that must equal B, else the memo is off for the pass.  Then a launch is A's bytes with its sites written again. */
struct g1_lmemo {
    uint8_t *vsc;  uint32_t vsc_len; int vsc_ok;
    uint8_t *fs;   uint32_t fs_len, fs_slot, fs_rec; int fs_ok;
    uint8_t *ev;   uint32_t ev_len, ev_const, ev_cell; int ev_state;      /* 0 nothing, 1 launch A placed, 2 classes known, -1 off */
    uint64_t *ev_va; uint8_t *ev_cls;                                     /* per site: A's VA, class 0 fixed, 1 const_off, 2 cell_off */
};

static void lmemo_free(struct g1_lmemo *m)
{
    free(m->vsc);
    free(m->fs);
    free(m->ev);
    free(m->ev_va);
    free(m->ev_cls);
    memset(m, 0, sizeof *m);
}

/* the fragment ESL block of a later launch (g->ov_slot / ov_fs_rec set by the caller): from the memo when the slot and record are the memo's, else placed (and kept); m NULL = placed */
static int place_fs_esl(g1 *g, struct g1_lmemo *m, uint32_t idx, uint8_t *buf)
{
    const uint32_t len = g->pp->items[idx].length;

    if (m && m->fs_ok && m->fs_len == len && m->fs_slot == g->ov_slot && m->fs_rec == g->ov_fs_rec) {
        memcpy(buf, m->fs, len);
        return 0;
    }
    if (place_item(g, idx, buf, 0x80000))
        return -1;
    if (m) {
        uint8_t *n = (uint8_t *)realloc(m->fs, len ? len : 1);

        m->fs_ok = 0;
        if (n) {
            m->fs = n;
            memcpy(m->fs, buf, len);
            m->fs_len = len;
            m->fs_slot = g->ov_slot;
            m->fs_rec = g->ov_fs_rec;
            m->fs_ok = 1;
        }
    }
    return 0;
}

/* the vertex ESL block of the launch with record copy at const_off and cell at cell_off, from the memo; 1 = written to buf, 0 = not possible (place it) */
static int lmemo_ev_build(const g1 *g, const struct g1_lmemo *m, uint32_t idx, uint32_t const_off, uint32_t cell_off, uint8_t *buf)
{
    const agx_pp_item *it = &g->pp->items[idx];

    if (m->ev_state != 2 || m->ev_len != it->length)
        return 0;
    memcpy(buf, m->ev, m->ev_len);
    for (uint32_t j = 0; j < it->n_sites; j++) {
        const agx_pp_site *st = &g->pp->sites[it->first_site + j];
        uint64_t va;

        if (!m->ev_cls[j])
            continue;
        va = m->ev_cls[j] == 1 ? m->ev_va[j] + (uint64_t)((int64_t)const_off - (int64_t)m->ev_const) : m->ev_va[j] + (uint64_t)((int64_t)cell_off - (int64_t)m->ev_cell);
        if (agx_pp_site_encode(st->form, buf + st->offset, va) != 0)
            return 0;
    }
    return 1;
}

/* place the vertex ESL block (overrides set by the caller) with the site log on, and learn from it (launch A, then B); the bytes are in buf either way */
static int lmemo_ev_place(g1 *g, struct g1_lmemo *m, uint32_t idx, uint32_t const_off, uint32_t cell_off, uint8_t *buf, size_t cap)
{
    const agx_pp_item *it = &g->pp->items[idx];
    const uint32_t ns = it->n_sites;
    uint64_t *va = (uint64_t *)calloc(ns ? ns : 1, sizeof *va);
    uint8_t *set = (uint8_t *)calloc(ns ? ns : 1, 1);
    int r;

    if (!va || !set) {
        free(va);
        free(set);
        m->ev_state = -1;
        return place_item(g, idx, buf, cap);
    }
    g->site_va = va;
    g->site_set = set;
    r = place_item(g, idx, buf, cap);
    g->site_va = NULL;
    g->site_set = NULL;
    if (r == 0 && m->ev_state == 0) {
        m->ev = (uint8_t *)malloc(it->length ? it->length : 1);
        m->ev_cls = (uint8_t *)calloc(ns ? ns : 1, 1);
        if (m->ev && m->ev_cls) {
            memcpy(m->ev, buf, it->length);
            m->ev_len = it->length;
            m->ev_const = const_off;
            m->ev_cell = cell_off;
            m->ev_va = va;
            va = NULL;
            for (uint32_t j = 0; j < ns; j++)
                m->ev_cls[j] = (uint8_t)(set[j] ? 3 : 0);     /* 3 = noted in A, class not known yet */
            m->ev_state = 1;
        } else {
            m->ev_state = -1;
        }
    } else if (r == 0 && m->ev_state == 1) {
        const int64_t dc = (int64_t)const_off - (int64_t)m->ev_const, dl = (int64_t)cell_off - (int64_t)m->ev_cell;
        int ok = dc != dl;

        for (uint32_t j = 0; j < ns && ok; j++) {
            const int a = m->ev_cls[j] == 3;
            int64_t d;

            if (a != (set[j] != 0)) {          /* decided by the resolver in one launch, by the plain rule in the other */
                ok = 0;
                break;
            }
            if (!a)
                continue;
            d = (int64_t)(va[j] - m->ev_va[j]);
            m->ev_cls[j] = (uint8_t)(d == 0 ? 0 : d == dc ? 1 : d == dl ? 2 : 4);
            ok = m->ev_cls[j] != 4;
        }
        m->ev_state = ok ? 2 : -1;
        if (ok) {   /* the self-check: A rebuilt for B's offsets is B */
            uint8_t *chk = (uint8_t *)malloc(it->length ? it->length : 1);

            if (!chk || !lmemo_ev_build(g, m, idx, const_off, cell_off, chk) || memcmp(chk, buf, it->length) != 0)
                m->ev_state = -1;
            free(chk);
        }
    }
    free(va);
    free(set);
    return r;
}

/* CSM11 HUDDEPTH: the depth-less pack idx of a pass with a depth target is of this pass's class when every pipeline that uses it has depth and stencil off (the lookup only hands one out for such a pipeline) */
static int hud_pack_ok(const g1 *g, uint32_t idx)
{
    uint32_t d, n = 0;

    if (!(agx_gg_bits() & AGX_GG_HUDDEPTH))
        return 0;
    for (d = 0; d < g->sc->ndraws; d++) {
        const uint32_t pl = g->sc->draws[d].pipeline;

        if (pl >= AGX_SCENE_MAX_PIPES || g->pipe_pack[pl] != idx)
            continue;
        if (!agx_gen1_hud_depth_off(&g->sc->pipes[pl], 2))
            return 0;
        n++;
    }
    return n != 0;
}

int agx_g1_build_multi(const agx_progpack *const *packs, uint32_t npack, const uint8_t *pipe_pack, const agx_scene *sc, const agx_gen1_config *cfg, void *rd_user, int (*rd)(void *u, uint64_t va, size_t len, void *out),
                       agx_g1_image *img, char *why, size_t whycap)
{
    const agx_progpack *pp = packs[0];
    g1 g;
    sg *x = NULL;
    uint32_t i, k, rc = 0;
    uint32_t d0_off = 0, stream_off = 0, vs_esl_off = 0, fs_esl_off = 0, const_shift, inline_end_donor = pp->inline_end, scene_block_off;
    int esl_v_item = -1, fs_esl_item = -1, sb = -1;
    int esl_f_tag[6] = { -1, -1, -1, -1, -1, -1 };    /* partial_background, background_args, eot_a, eot_b, partial_eot_a, partial_eot_b */
    uint8_t *tmp = NULL;
    uint32_t pass_id = cfg && cfg->pass_id ? cfg->pass_id : 0x0a0509afu;
    int fail_code = -1;
    static const char *const esl_f_name[6] = { "partial_background", "background_args", "eot_a", "eot_b", "partial_eot_a", "partial_eot_b" };
    uint32_t usc_shift[AGX_PP_MAX_ITEMS];
    uint32_t ct_off[2][2] = { { 0, 0 }, { 0, 0 } };    /* the two const_table items reached by D0: donor offset, placed (role is CONST) */
    int nct = 0;
    struct g1_lmemo lm[G1_MAX_PACKS];                   /* PERF.md section 8: GenFast bit 2 */
    int lmemo_on;

    if (g_gen_memo < 0)
        g_gen_memo = (agx_kmt_knob("AGXUMD_GENFAST", "GenFast", AGXUMD_DEF_GENFAST) >> 2) & 1;
    lmemo_on = g_gen_memo;
    memset(lm, 0, sizeof lm);

    {
        agx_g1_arena *ar = img->arena;

        memset(img, 0, sizeof *img);
        memset(&g, 0, sizeof g);
        img->arena = ar;
        g.ar = ar;
    }
    g.ov_item = -1;
    g.ov_fs_item = -1;
    memcpy(g.psize, pool_size_base, sizeof g.psize);
    g.pps[0] = pp;
    g.npack = npack ? npack : 1;
    if (g.npack > G1_MAX_PACKS) {
        if (why && whycap)
            snprintf(why, whycap, "more than %u shader pairs in one pass", G1_MAX_PACKS);
        return -1;
    }
    for (i = 1; i < g.npack; i++)
        g.pps[i] = packs[i];
    g.multi = pipe_pack != NULL;
    for (i = 0; i < AGX_SCENE_MAX_PIPES; i++)
        g.pipe_pack[i] = pipe_pack && pipe_pack[i] < g.npack ? pipe_pack[i] : 0;
    g.pp = pp; g.sc = sc; g.cfg = cfg; g.img = img; g.rd_user = rd_user; g.rd = rd; g.why = why; g.whycap = whycap;
    if (why && whycap)
        why[0] = 0;
    for (i = 0; i < AGX_PP_MAX_ITEMS; i++)
        g.it_role[i] = -1;
    if (g.npack > 1)
        for (i = 0; i < g.npack; i++) {
            g.pctx[i] = (struct g1_pctx *)calloc(1, sizeof *g.pctx[i]);
            if (!g.pctx[i]) {
                g_fail(&g, "out of memory");
                goto out;
            }
            for (k = 0; k < AGX_PP_MAX_ITEMS; k++)
                g.pctx[i]->it_role[k] = -1;
        }
    {   /* P-3: the per-draw / per-launch tables are sized by the pass (a launch needs at least one draw) */
        const uint32_t nd = sc->ndraws ? sc->ndraws : 1;

        g.launch = (struct g1_launch *)ar_tab(g.ar, 0, nd * sizeof *g.launch);
        g.draw_launch = (uint32_t *)ar_tab(g.ar, 1, nd * sizeof *g.draw_launch);
        g.draw_vb = (uint8_t *)ar_tab(g.ar, 2, nd);
        g.draw_rc = (uint32_t(*)[AGX_BIND_CBV_SLOTS])ar_tab(g.ar, 3, nd * sizeof *g.draw_rc);
        g.draw_tex = (uint16_t *)ar_tab(g.ar, 4, nd * sizeof *g.draw_tex);
        g.draw_sce = (uint16_t *)calloc(nd, sizeof *g.draw_sce);      /* GG4SPEC P.1: not in the arena (two small tables) */
        g.draw_dbe = (uint16_t *)calloc(nd, sizeof *g.draw_dbe);
        if (!g.launch || !g.draw_launch || !g.draw_vb || !g.draw_rc || !g.draw_tex || !g.draw_sce || !g.draw_dbe) {
            g_fail(&g, "out of memory");
            goto out;
        }
    }
    if (plan(&g))
        goto out;
    /* the pack must be the pack of this class (py blobpack key) */
    g.dual = !g.load && key_has(pp, "\"passprog\":\"dual_history\"");
    if (key_has(pp, "\"passprog\":\"clear_history\"")) {
        g_fail(&g, "a history-only Clear pack (053 make-clearh-pack.py): rebuild it as a dual pack (PERF.md 11.7)");
        goto out;
    }
    {
        const int form = hist_form(&g);

        g.clrh = form != 0;
        g.clrh_abi = form == 2 ? g.rtf->abi : 0;
        img->pass_form = (uint32_t)form;
    }
    if (g.noatt != (key_has(pp, "\"noatt\":true") != 0)) {     /* CAPIMPL3 P2: the no-attachment template serves exactly the passes without attachments */
        g_fail(&g, "the program pack's key does not match the pass's attachments (no attachment %d): %.*s", g.noatt, (int)pp->key_len, pp->key);
        goto out;
    }
    if (!g.noatt && !key_has(pp, g.load ? "\"load\":\"load\"" : "\"load\":\"clear\"")) {
        g_fail(&g, "the program pack's key does not match the scene's colour load action (%s): %.*s", g.load ? "Load: it needs a Load program pack (LOAD.md)" : "Clear", (int)pp->key_len, pp->key);
        goto out;
    }
    /* D.24: the indexed bit of the key is not checked (the index list, data and placement are generated; the indexed and plain templates differ by the inline size only), and a textured pass
     * takes the Load template derived for the textured Load class (tex_load) */
    /* G4A G4 (G4DEC 4, g4_ms4_d32 C): Apple's 4x pass with depth runs the 4x uber programs of the colour-only pass (20327f18 / 33306f82), the depth words are the generator's: the MSAA pack serves it */
    if (!(g.has_depth ? key_has(pp, "\"depth\":{") || pp->depth_load || ((g.ms || hud_pack_ok(&g, 0)) && key_has(pp, "\"depth\":null")) : key_has(pp, "\"depth\":null") && !pp->depth_load) || !(g.textured ? (key_has(pp, "\"texture\":true") || pp->tex_load) : key_has(pp, "\"texture\":false")) ||
        !key_has(pp, "\"launches\":1") || !key_has(pp, g.ms == 2 ? "\"samples\":2" : g.ms == 4 ? "\"samples\":4" : g.ms == 8 ? "\"samples\":8" : "\"samples\":1")) {   /* GG3M: the pack of the pass's sample count */
        g_fail(&g, "the program pack's key does not match the scene's class (depth %d, texture %d, indexed %d): %.*s", g.has_depth, g.textured, g.indexed, (int)pp->key_len, pp->key);
        goto out;
    }
    if (g.mrt2ld != (key_has(pp, "\"ntargets\":2") != 0) || (key_has(pp, "\"view\":\"slice\"") && !(g.rtv && !g.rtv->type3d && g.rtv->layers > 1)) || (key_has(pp, "\"view\":\"3d\"") && !(g.rtv && g.rtv->type3d))) {
        g_fail(&g, "the program pack is a capture-derived form (2 targets / array slice / 3-D plane) the scene does not have: %.*s", (int)pp->key_len, pp->key);
        goto out;
    }
    if (pp->npipes != 1) {
        g_fail(&g, "the pack has %u pipeline launches, the pass needs 1 (py build.py:run NeedsRule)", pp->npipes);
        goto out;
    }
    for (i = 1; i < g.npack; i++) {
        const agx_progpack *pk = g.pps[i];

        /* MSPASS: every pack of a multisample pass is of the first pack's sample class (pack_ms_class_pp: 2 / 4 / 8 samples, Load / Resolve), as the single-sample pass takes single-sample packs; the 4x depth pass
         * runs the colour-only 4x programs (the "depth":null pack, the first pack's rule above) */
        if (!(g.has_depth ? key_has(pk, "\"depth\":{") || pk->depth_load || ((g.ms || hud_pack_ok(&g, i)) && key_has(pk, "\"depth\":null")) : key_has(pk, "\"depth\":null") && !pk->depth_load) || !(g.textured ? (key_has(pk, "\"texture\":true") || pk->tex_load) : key_has(pk, "\"texture\":false")) ||
            !key_has(pk, "\"launches\":1") || pack_ms_class_pp(pk) != pack_ms_class_pp(pp) || !key_has(pk, g.ms == 2 ? "\"samples\":2" : g.ms == 4 ? "\"samples\":4" : g.ms == 8 ? "\"samples\":8" : "\"samples\":1") || pk->npipes != 1 || pk->inline_end != pp->inline_end || pk->tex_load != pp->tex_load || (pk->depth_load != pp->depth_load && !hud_pack_ok(&g, i) && !hud_pack_ok(&g, 0))) {   /* CSM11 HUDDEPTH: the depth-off pipeline's pack is of the class without depth, the others of the depth class: only the depth_load mark differs */
            g_fail(&g, "the program pack of shader pair %u is not of the pass's class (depth %d, texture %d, indexed %d, one launch, the same inline size as the first pack)", i, g.has_depth, g.textured, g.indexed);
            goto out;
        }
    }
    for (i = 0; i < g.npack; i++) {   /* D3D11-PATH D.27: a sampling pixel program must say so in its ESL block (the op16926 texture bit); without it the M5 samples zeros (dwm_quads on 104) */
        const agx_progpack *pk = g.pps[i];
        const int32_t fi = pk->npipes == 1 ? pk->pipes[0].fs_esl : -1;

        if (g.textured && (pk->fs_has_tex == 1 || pk->fs_gentex) && fi >= 0) {     /* D.29: a general-path program samples with fs_has_tex 2 (the compiler's has_tex is the template's) */
            const int q = agx_pipe_fs_esl_tex_word(pk->items[fi].payload, pk->items[fi].length);

            if (q < 0 || !((pk->items[fi].payload[q] & 0xc0) || pk->items[fi].payload[q + 1])) {     /* agx-tex8c: the texture bit 0x40 is X bit 0 of specTPR; any X != 0 says the program stages */
                g_fail(&g, "the pixel ESL block of sampling shader pair %u has no texture bit in its op16926 word (%s): the GPU would sample zeros", i, q < 0 ? "no such word" : "0x07");
                goto out;
            }
        }
    }
    if (assign_launches(&g))
        goto out;
    grow_pools(&g);

    /* ---- the layout: pool sizes, VAs (py layout.Layout.addr_map) ---- */
    for (i = 0; i < R_COUNT; i++) {
        img->pool[i].size = g.psize[i];
        img->pool[i].present = i != R_DRV58 && (i != R_RTD || g.has_depth) && (i < R_RT1 || i >= R_MS0 || (uint32_t)(i - R_RT1) + 1u < g.ncolor) && !(g.nocol && i == R_RT0) && (i < R_MS0 || (g.ms && (uint32_t)(i - R_MS0) < g.ncolor));   /* nocol: the RT0 slot is the colour target's hole the DDI's depth placement counts on (agx_gen1_depth_va), no pool */
    }
    {
        const uint32_t pset = g.cfg ? g.cfg->set : 0u;   /* CHAINBLOB: the rotating pool set of this pass (0 = the proven layout) */
        uint64_t va = pset ? AGX_GEN1_SET_LOW(pset) : next_va(0, g.psize[R_VA0]);
        int rts_done = 0, moved[R_COUNT] = { 0 };

        if (pset && (pset >= AGX_GEN1_NSETS || (g.load && !g.cfg->set_load) || (g.region && !g.cfg->set_load) || g.cfg->high_base)) {
            img->set_refused = 1;
            img->set_why = pset >= AGX_GEN1_NSETS ? AGX_G1_NOSET_RANGE : g.cfg->high_base ? AGX_G1_NOSET_HIBASE : g.load ? AGX_G1_NOSET_LOAD : AGX_G1_NOSET_REGION;   /* DWMCHAIN: the first reason */
            g_fail(&g, "CHAINBLOB: pool set %u does not take %s (the donor's VAs; ChainLoad 1 lets a Load / region pass try): set 0", (unsigned)pset,
                   pset >= AGX_GEN1_NSETS ? "a set number past the last" : g.cfg->high_base ? "a CodeVaRotate layout" : g.load ? "a Load pack" : "a region-regime pack");
            goto out;
        }
        img->pool[R_VA0].va = 0;
        for (i = R_STREAM; i <= R_CTXSW; i++) {
            img->pool[i].va = va;
            va = next_va(va, g.psize[i]);
        }
        if (pset && va > AGX_GEN1_SET_LOW(pset) + AGX_GEN1_SET_LOW_STRIDE) {
            img->set_refused = 1;
            img->set_why = AGX_G1_NOSET_RANGE;
            g_fail(&g, "CHAINBLOB: the low pools of set %u end at 0x%llx, past its window: set 0", (unsigned)pset, (unsigned long long)va);
            goto out;
        }
        if (pset && g.usc_moved) {                   /* a grown code pool sits behind everything: no set takes it (and the pipeline records name the code by 2^40-relative fields: the pool stays where the donor has it) */
            img->set_refused = 1;
            img->set_why = AGX_G1_NOSET_USC;
            g_fail(&g, "CHAINBLOB: the code pool of this pass outgrew its base size: set 0");
            goto out;
        }
        img->pool[R_USC].va = DH;
        va = next_va(DH, g.usc_moved ? pool_size_base[R_USC] : g.psize[R_USC]);
        for (i = 0; i < sizeof role_order; i++) {
            int r = role_order[i];

            if (r < R_CONST)
                continue;
            if (r == R_RTD && !g.has_depth)
                continue;
            if (r >= R_MS0 && r <= R_MS7) {        /* GG3M: the multisample surface is the application's allocation where it is (the colour target of the scene); the chain keeps the room of its size */
                if (!img->pool[r].present)
                    continue;
                img->pool[r].va = sc->rt[r - R_MS0].gpu_va;
                va = next_va(va, g.psize[r]);
                continue;
            }
            if (r == R_RTD && agx_gen1_rt_at_own_va(sc->depth.gpu_va, g.psize[R_RTD])) {
                /* GG3Z Z.3 (AGX_GG_ZPLACE): the plane VAs are user-block registers (#1691), so the depth plane is the application's allocation where it is (like a colour target at its own VA); the chain keeps its
                 * layout range, the pools behind keep their VAs (POOLFIX moves them off live resources).  A depth plane that sits at the layout VA takes this branch with the same result */
                img->pool[r].va = sc->depth.gpu_va;
                va = next_va(va, g.psize[r]);
                continue;
            }
            if (r >= R_RT1 && r <= R_RT7) {
                /* CAPTURE-G-GEN 10: colour target k >= 1 is the application's allocation where it is (the DDI puts every target after the first at a VA of its own: the swapchain window or any
                 * VA, agx_heap_alloc).  Without a depth target the pools behind the targets keep py's layout (RT_COLOR0..n-1 one behind the other, layout.Layout): the VA range of target k is
                 * reserved in the chain even when the target sits elsewhere, so the container equals py's when the targets are where py puts them.  With a depth target the depth plane
                 * stays where the DDI maps it (agx_gen1_depth_va: right behind target 0) and the chain takes no gap (py builds no such pass) */
                if (!img->pool[r].present)
                    continue;
                img->pool[r].va = g.ms ? (g.res_j[r - R_RT1 + 1] ? sc->rt[r - R_RT1 + 1].ms.res_va : va) : sc->rt[r - R_RT1 + 1].gpu_va;   /* G3FB I7: an MSAA target's R_RTk is its resolve target (or the spare allocation) */
                if (!g.has_depth || g.mrt2ld)   /* PACKS G3 (g4_mrt2_d32_ld C): the depth plane sits behind the last target at its own VA, the chain keeps room for every target */
                    va = next_va(va, g.psize[r]);
                continue;
            }
            if (r == R_PIPE && pset) {   /* CHAINBLOB: the set's pools behind the targets, above every target of the proven layout */
                if (va > AGX_GEN1_SET_HIGH(pset)) {
                    img->set_refused = 1;
                    img->set_why = AGX_G1_NOSET_RANGE;
                    g_fail(&g, "CHAINBLOB: the render targets end at 0x%llx, past the pools of set %u at 0x%llx: set 0", (unsigned long long)va, (unsigned)pset, (unsigned long long)AGX_GEN1_SET_HIGH(pset));
                    goto out;
                }
                va = AGX_GEN1_SET_HIGH(pset);
            }
            if ((r == R_CONST || r == R_ETAB) && pset) { /* behind the set's high pools; the targets keep their VA (the gap of the base size stays), as for a grown pool */
                moved[r] = 1;
                va = next_va(va, pool_size_base[r]);
                continue;
            }
            if (r == R_PIPE && g.cfg && g.cfg->high_base) { /* TLB.md (a): the pools behind the targets move to the rotation slot the generator picked */
                if (g.cfg->high_base < va) {
                    g_fail(&g, "AGXUMD_CODEVA_ROTATE: the slot 0x%llx is below the end of the render targets 0x%llx", (unsigned long long)g.cfg->high_base, (unsigned long long)va);
                    goto out;
                }
                va = g.cfg->high_base;
            }
            if ((r == R_CONST || r == R_ETAB) && g.psize[r] != pool_size_base[r]) { /* grown: the targets keep their VA (the gap of the base size stays), the pool goes behind the last one */
                moved[r] = 1;
                va = next_va(va, pool_size_base[r]);
                continue;
            }
            if (r == R_RT0 && g.noatt) {           /* CAPIMPL3 P2 (g4_psuav_noatt C): no segment in the hole, so no 64 KB page rounding behind it: the pools behind sit where Apple's do */
                va = (va + g.psize[r] + 0x4000 + 0x7fff) & ~0x7fffull;
                continue;
            }
            if (r == R_RT0 && g.ms) {              /* GG3M: R_RT0 = the resolve target at its own VA, or the generator's own spare allocation of a store-only pass (at the layout VA) */
                if (g.res_j[0]) {
                    img->pool[r].va = sc->rt[0].ms.res_va;
                    va = next_va(va, g.psize[r]);
                    continue;
                }
                if (g.cfg && g.cfg->spare_va && (agx_gg_bits() & AGX_GG_MS4SPARE)) {   /* MSLOOP4B (MS4SPARE): the spare allocation off the live resource the layout VA meets; the chain keeps its room */
                    img->pool[r].va = g.cfg->spare_va;
                    va = next_va(va, g.psize[r]);
                    continue;
                }
            } else if (r == R_RT0 && (agx_gen1_rt_in_swap_window(sc->rt[0].gpu_va, g.psize[R_RT0]) || agx_gen1_rt_at_own_va(sc->rt[0].gpu_va, g.psize[R_RT0]))) {
                img->pool[r].va = sc->rt[0].gpu_va; /* agx-p1: a swapchain back buffer (F6FIX Q2: or a target at any VA of its own): the target where it is, the pools behind keep the layout's VAs (POOLFIX moves them off live resources) */
                va = next_va(va, g.psize[r]);
                continue;
            }
            img->pool[r].va = va;
            va = next_va(va, g.psize[r]);
            (void)rts_done;
        }
        for (i = R_CONST; i <= R_ETAB; i++)
            if (moved[i]) {
                img->pool[i].va = va;
                va = next_va(va, g.psize[i]);
            }
        if (g.usc_moved) {                           /* D.24 (grow_pools): the grown code pool behind everything */
            img->pool[R_USC].va = va;
            va = next_va(va, g.psize[R_USC]);
        }
        if (pset && va > AGX_GEN1_SET_HIGH(pset) + AGX_GEN1_SET_HIGH_STRIDE) {
            img->set_refused = 1;
            img->set_why = AGX_G1_NOSET_RANGE;
            g_fail(&g, "CHAINBLOB: the pools of set %u end at 0x%llx, past its window: set 0", (unsigned)pset, (unsigned long long)va);
            goto out;
        }
    }
    {   /* the 64 KB rule on the finished layout: no two pools share a page VidMm would map (the same test as the validator's) */
        for (i = 0; i < sizeof role_order; i++)
            for (uint32_t j = i + 1; j < sizeof role_order; j++) {
                const agx_g1_pool *a = &img->pool[role_order[i]], *b = &img->pool[role_order[j]];
                uint64_t ab, ae, bb, be;

                if (!a->present || !b->present)
                    continue;
                agx_vidmm_range(a->va, a->size, &ab, &ae);
                agx_vidmm_range(b->va, b->size, &bb, &be);
                if (ab < be && bb < ae) {
                    g_fail(&g, "pools %s (0x%llx +0x%x) and %s (0x%llx +0x%x) share a 64 KB page: VidMm would refuse the second mapping", role_name[role_order[i]], (unsigned long long)a->va, a->size,
                           role_name[role_order[j]], (unsigned long long)b->va, b->size);
                    goto out;
                }
            }
    }
    if (g.ms ? (sc->rt[0].gpu_va != img->pool[R_MS0].va || (g.res_j[0] && sc->rt[0].ms.res_va != img->pool[R_RT0].va)) :
        (!g.nocol && sc->rt[0].gpu_va != img->pool[R_RT0].va) || (g.has_depth && sc->depth.gpu_va != img->pool[R_RTD].va)) {
        g_fail(&g, "the render target is at 0x%llx (depth 0x%llx), the layout puts it at 0x%llx (depth 0x%llx): a target with a depth plane, or one not 64 KB-aligned, is placed only at the layout VA (AGX UNRESOLVED(rt-placement))",
               (unsigned long long)sc->rt[0].gpu_va, (unsigned long long)sc->depth.gpu_va, (unsigned long long)img->pool[R_RT0].va, (unsigned long long)img->pool[R_RTD].va);
        goto out;
    }

    /* ---- the items of the pack (py build.py:_items, :_place_items) ---- */
    const_shift = g.inline_bytes - inline_end_donor;                 /* may wrap: used as a signed shift below */
    usc_chain_shifts(&g, pp, usc_shift);
    scene_block_off = 0x500 + inline_end_donor;                       /* py :_scene_block_offset */
    for (i = 0; i < pp->nitems; i++) {
        const agx_pp_item *it = &pp->items[i];
        int role = role_of_store(&g, it->role);

        if (pass_set_skipped(&g, it))
            continue;                          /* PERF.md 11.7: the other pass-program set of a dual pack (it_role stays -1: not placed, not a record target) */
        if (g.load && ((!strcmp(it->family, "esl") && !strcmp(it->tag, "extra")) || (!strcmp(it->kind, "scene") && !strcmp(it->role, "ATT")))) {
            g.esl[i] = 1;                      /* the earlier pass's TA kernel / end-of-tile pair and its argument blocks: not items of this pass (py prefill._drop_leftovers) */
            continue;
        }
        if (!strcmp(it->family, "esl")) {
            g.esl[i] = 1;
            if (!strcmp(it->tag, "vs_esl") || !strcmp(it->tag, "kernel")) {
                if (!strcmp(it->tag, "kernel") || esl_v_item >= 0) {
                    g_fail(&g, "ESL item %s (%s): not a plain triangle program (py :_place_items NotSupported)", it->local, it->tag);
                    goto out;
                }
                esl_v_item = (int)i;
            } else if (!strcmp(it->tag, "fs_esl")) {
                if (fs_esl_item >= 0) {
                    g_fail(&g, "two fragment ESL blocks");
                    goto out;
                }
                fs_esl_item = (int)i;
            } else {
                for (k = 0; k < 6; k++)
                    if (!strcmp(it->tag, esl_f_name[k]))
                        break;
                if (k == 6 || esl_f_tag[k] >= 0) {
                    g_fail(&g, "ESL item %s (%s) of the pack is not a plain triangle program (py :_place_items)", it->local, it->tag);
                    goto out;
                }
                esl_f_tag[k] = (int)i;
            }
            continue;
        }
        if (role < 0) {
            g_fail(&g, "item %s: role %s is not one this port places", it->local, it->role);
            goto out;
        }
        /* py :_items: the donor's buffer data in the constants heap is generated, not taken */
        if (role == R_CONST && (!strcmp(it->kind, "scene") || !strcmp(it->kind, "template")) && !strcmp(it->family, "ctable") && it->offset < inline_end_donor)
            continue;
        /* py :_items: the sampled texture's memory was classified as table items of the donor: the builder generates it */
        if (role == R_CONST && g.textured && it->offset >= 0x4f00 && it->offset != 0x2d00)
            continue;
        g.it_role[i] = role;
        g.it_len[i] = (g.region && role == R_CONST && it->offset == 0x2d00) ? 0x2000u : it->length;          /* py :_items / region_table: payload[:REGION_TABLES], the donor's own vertex data behind it is not used */
        g.it_off[i] = it->offset + (role == R_CONST ? const_shift : 0) + (role == R_USC ? usc_shift[i] : 0);
        if (fixed(&g, role, g.it_off[i], g.it_len[i], it->local))
            goto out;
        if (role == R_CONST && !strcmp(it->kind, "template") && !strcmp(it->tag, "const_table") && it->offset < 0x2d00 && it->offset != scene_block_off) {
            if (nct < 2) {
                ct_off[nct][0] = it->offset;
                ct_off[nct][1] = g.it_off[i];
            }
            nct++;
        }
    }
    /* ESL blocks: bump allocation with 0x40 alignment in a fixed order (py :_place_items, rule esl_order) */
    if (esl_v_item < 0 || (fs_esl_item < 0 && !G1_NOFS(&g)) || (fs_esl_item >= 0 && G1_NOFS(&g))) {
        g_fail(&g, G1_NOFS(&g) ? "the zonly pack must have a vertex ESL block and no fragment ESL block" : "the pack has no vertex / fragment ESL block of the pipeline");
        goto out;
    }
    g.it_role[esl_v_item] = R_ESLV;
    if (reserve(&g, R_ESLV, pp->items[esl_v_item].length, 0x40, &vs_esl_off, pp->items[esl_v_item].local))
        goto out;
    g.it_off[esl_v_item] = vs_esl_off;
    {   /* the driver compiles the pass programs in an order that depends on the pass key: the donor's order (sorted by donor offset) */
        int order[6], n = 0, a, b;

        for (k = 0; k < 6; k++)
            if (esl_f_tag[k] >= 0)
                order[n++] = esl_f_tag[k];
        for (a = 0; a < n; a++)
            for (b = a + 1; b < n; b++)
                if (pp->items[order[b]].offset < pp->items[order[a]].offset) {
                    int t = order[a];

                    order[a] = order[b];
                    order[b] = t;
                }
        for (a = 0; a < n; a++) {
            uint32_t o;

            if (reserve(&g, R_ESLF, pp->items[order[a]].length, 0x40, &o, pp->items[order[a]].local))
                goto out;
            g.it_role[order[a]] = R_ESLF;
            g.it_off[order[a]] = o;
        }
        if (!G1_NOFS(&g)) {
            g.it_role[fs_esl_item] = R_ESLF;
            if (reserve(&g, R_ESLF, pp->items[fs_esl_item].length, 0x40, &fs_esl_off, pp->items[fs_esl_item].local))
                goto out;
            g.it_off[fs_esl_item] = fs_esl_off;
        }
    }
    if (pp->pipes[0].vs_esl != esl_v_item || pp->pipes[0].fs_esl != fs_esl_item) {
        g_fail(&g, "the pack's pipeline table names other ESL blocks than the items tagged vs_esl / fs_esl");
        goto out;
    }

    x = (sg *)calloc(1, sizeof *x);
    if (g.ar) {
        if (!g.ar->tmp)
            g.ar->tmp = (uint8_t *)malloc(0x80000);
        tmp = g.ar->tmp;
        if (x) {
            x->st.buf = g.ar->st;          /* the stream restarts at 0 in the kept buffer (st_put grows it with realloc) */
            x->st.cap = g.ar->st_cap;
            g.ar->st = NULL;
            g.ar->st_cap = 0;
        }
    } else {
        tmp = (uint8_t *)malloc(0x80000);
    }
    if (!x || !tmp) {
        g_fail(&g, "out of memory");
        goto out;
    }

    /* ---- generated objects first (they reserve the offsets): attachment + store sets, D0's place ---- */
    for (k = 0; k < 6; k++)
        g.esl_tags[k] = esl_f_tag[k];
    if (g.nocol ? build_attach_nocolour(&g, &d0_off) : (g.load || g.clrh) ? build_attach_load(&g, &d0_off) : build_attach_and_desc(&g, &d0_off))
        goto out;
    /* the other packs of the pass: their pipeline items (code, CF table) get memory behind everything of the main pack; their ESL blocks and uniform record are per launch */
    for (uint32_t j = 1; j < g.npack; j++) {
        const agx_progpack *pk = g.pps[j];

        use_pack(&g, j);
        for (i = 0; i < pk->nitems; i++) {
            const agx_pp_item *it = &pk->items[i];
            int role;

            g.esl[i] = !strcmp(it->family, "esl");
            if (g.esl[i] || strncmp(it->local, "pipeline", 8) != 0 || (int)i == pk->pipes[0].vs_const)
                continue;
            role = role_of_store(&g, it->role);
            if (role != R_USC && role != R_ETAB) {
                g_fail(&g, "pack %u: pipeline item %s is in role %s: only USC / ETAB records are placed for a second shader pair", j, it->local, it->role);
                use_pack(&g, 0);
                goto out;
            }
            g.it_role[i] = role;
            if (reserve(&g, role, it->length, 0x40, &g.it_off[i], it->local)) {
                use_pack(&g, 0);
                goto out;
            }
        }
        if (pk->pipes[0].vs_const >= 0)
            g.it_role[pk->pipes[0].vs_const] = role_of_store(&g, pk->items[pk->pipes[0].vs_const].role);
        use_pack(&g, 0);
    }
    g.fs_rec0 = AGX_PIPE_FS_ETAB_OFF;
    {
        uint32_t pt_any = pp->fs_uni_words != 0;

        if (!pt_any && (agx_gg_bits() & AGX_GG_PIXTAB))     /* PIXTAB: a later launch's pack reads the table: the pass's record goes behind the pack's ETAB items too (the Load donor has an item at +0x200) */
            for (k = 1; k < g.nlaunch; k++)
                if (g.pps[g.launch[k].pack]->fs_uni_words)
                    pt_any = 1;
        if (pt_any) {
        /* D3D11-PATH D.14: AGX_PIPE_FS_ETAB_OFF is free in the plain / textured packs; the Load donor (r2_f_fbfetch) has an ETAB item there: the pass's record goes behind the pack's items */
        for (i = 0; i < pp->nitems; i++)
            if (g.it_role[i] == R_ETAB && !g.esl[i] && g.it_off[i] < AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_ETAB_LEN &&
                g.it_off[i] + (g.it_len[i] ? g.it_len[i] : pp->items[i].length) > AGX_PIPE_FS_ETAB_OFF)
                break;
        if (i < pp->nitems && reserve(&g, R_ETAB, AGX_PIPE_FS_ETAB_LEN, 0x40, &g.fs_rec0, "the pass's pixel uniform table (behind the pack's ETAB items)"))
            goto out;
        }
    }
    for (k = 1; k < g.nlaunch; k++) {                /* the memory of the later launches (placed with the items below) */
        struct g1_launch *L = &g.launch[k];
        const agx_progpack *pk = g.pps[L->pack];
        int vsc = pk->pipes[0].vs_const;

        if ((agx_gg_bits() & AGX_GG_PIXTAB) && !pp->fs_uni_words && pk->fs_uni_words &&
            (!g.fs_tab_owner || fs_words_differ(&g, g.launch[g.fs_tab_owner].draw0, L->draw0) )) {
            /* PIXTAB (PIPESWITCH2): launch 0's pack reads no pixel constant buffer, so nothing writes the pass's pixel table; the first launch whose pack does owns it, a later one with other words has its own */
            if (!g.fs_tab_owner) {
                g.fs_tab_owner = k;
                L->fs_rec_off = 0;
                if (fixed(&g, R_ETAB, g.fs_rec0, AGX_PIPE_FS_ETAB_LEN, "the pass's pixel uniform table"))
                    goto out;
            } else if (reserve(&g, R_ETAB, AGX_PIPE_FS_ETAB_LEN, 0x40, &L->fs_rec_off, "pixel uniform table of a launch"))
                goto out;
        } else if (pk->fs_uni_words && fs_words_differ(&g, 0, L->draw0) &&
                   !((agx_gg_bits() & AGX_GG_PIXTAB) && !pp->fs_uni_words && g.fs_tab_owner)) {     /* CAPTURE-G-GEN item 3: this launch's pixel CBV words are not launch 0's: a record of its own behind the pack's items */
            if (fixed(&g, R_ETAB, g.fs_rec0, AGX_PIPE_FS_ETAB_LEN, "the pass's pixel uniform table") ||
                reserve(&g, R_ETAB, AGX_PIPE_FS_ETAB_LEN, 0x40, &L->fs_rec_off, "pixel uniform table of a launch"))
                goto out;
        } else {
            L->fs_rec_off = 0;
        }
        if (L->frag_only && !G1_NOFS(&g)) {
            if (reserve(&g, R_ESLF, pk->items[pk->pipes[0].fs_esl].length, 0x40, &L->fs_esl_off, "fragment ESL block of a later launch"))
                goto out;
            continue;
        }
        if (vsc < 0 || role_of_store(&g, pk->items[vsc].role) < 0) {
            g_fail(&g, "the pack has no vertex uniform record to copy for a later launch");
            goto out;
        }
        if (reserve(&g, R_ESLV, pk->items[pk->pipes[0].vs_esl].length, 0x40, &L->vs_esl_off, "vertex ESL block of a later launch") ||
            (!G1_NOFS(&g) && reserve(&g, R_ESLF, pk->items[pk->pipes[0].fs_esl].length, 0x40, &L->fs_esl_off, "fragment ESL block of a later launch")) ||
            reserve(&g, role_of_store(&g, pk->items[vsc].role), pk->items[vsc].length, 0x40, &L->const_off, "vertex uniform record of a later launch") ||
            reserve(&g, R_DESC, pk->vs_d0_table ? AGX_PIPE_D0_TABLE_XL_LEN : 0x20u, 0x10, &L->cell_off, "vertex buffer cell of a later launch"))   /* CAPIMPL: the launch's D0 table (16 entries) */
            goto out;
    }

    /* ---- D5 (py :1346-1400) ---- */
    {
        uint32_t bind_off;
        struct agx3_sampler smp;
        uint32_t w[8];
        uint8_t b[32];

        const uint32_t nimg = !G1_NOFS(&g) ? g.pp->fs_ps_img : 0u;

        if (reserve(&g, R_BIND, g.multitex ? g.slots_end : nimg ? psimg_d5_end(nimg, psf_form(&g)) : 0xc00u, 1, &bind_off, "fragment data pool"))
            goto out;
        if (nimg && psimg_d5(&g, nimg))
            goto out;
        memset(&smp, 0, sizeof smp);
        smp.wrap_s = AGX3_RULE_DEFAULT_SAMPLER_WRAP_S;
        smp.wrap_t = AGX3_RULE_DEFAULT_SAMPLER_WRAP_T;
        smp.wrap_r = AGX3_RULE_DEFAULT_SAMPLER_WRAP_R;
        smp.pixel_coords = AGX3_RULE_DEFAULT_SAMPLER_PIXEL_COORDS;
        smp.compare_unk = AGX3_RULE_DEFAULT_SAMPLER_COMPARE_UNK;
        if (g.textured && g.pp->fs_blend_const && !g.pp->fs_blend_win) {    /* D3D11-PATH D.7: D5 +0xba0 is the texture binding there; the r_bl_const block reads the constants from that slot (round 28: a textured pack takes the window block) */
            g_fail(&g, "a blend constant (BLEND_FACTOR) in a textured pass: the constants' D5 slot is the texture binding table there (no capture)");
            goto out;
        }
        if (G1_NOFS(&g) || nimg) {
            /* rule nocolour_attach: no fragment stage, the D5 pool exists (user +0x6c0 names it) and holds nothing; CAPIMPL5: the RW-texture block (psimg_d5) fills it */
        } else if (!g.textured) {                           /* the driver's default sampler at +0xb80 (H: 0xb80 for one launch) */
            agx3_sampler_pack(w, &smp);
            pack_words_to(b, w, 2);
            if (put(&g, R_BIND, 0xb80, b, 8, "D5 default sampler"))
                goto out;
            if (g.pp->fs_blend_const && !g.pp->fs_blend_win) {              /* BLEND.md (P: r_bl_const, D5+0xba0 = the four blend constants of the single launch; the block's lddev adds 0x20 to the pair at 0xb80); clamped to [0, 1]: the saturating
                                                      * moves of the block's tail do the same for U4..U6, the alpha word U3 is loaded raw */
                uint32_t bw[4], q;

                if (g.nlaunch > 1) {
                    g_fail(&g, "a blend constant with several pipeline launches (the constants sit behind the launch slots of D5: not captured)");
                    goto out;
                }
                for (q = 1; q < sc->ndraws; q++)
                    if (sc->draws[q].has_blend_factor != sc->draws[0].has_blend_factor || memcmp(sc->draws[q].blend_factor, sc->draws[0].blend_factor, sizeof sc->draws[0].blend_factor)) {
                        g_fail(&g, "draw %u: another blend factor than draw 0 (one D5 constant slot per launch)", q);
                        goto out;
                    }
                for (q = 0; q < 4; q++) {
                    float f = sc->draws[0].has_blend_factor ? sc->draws[0].blend_factor[q] : 1.0f;

                    f = !(f > 0.0f) ? 0.0f : f > 1.0f ? 1.0f : f;      /* NaN -> 0 */
                    memcpy(&bw[q], &f, 4);
                }
                pack_words_to(b, bw, 4);
                if (put(&g, R_BIND, G1_D5_BLEND_CONST_OFF, b, 16, "D5 blend constants"))
                    goto out;
            }
        } else if (g.gt_one) {
            /* the general pixel texture path (CAPTURE-G-COMPILER.md 12.3), one pipeline and one register set (the 103 layout): the binding table at +0xb80 is the template's, the arrays are
             * behind the fragment data pool */
            uint32_t nt, ns, ne, ta, sa;
            uint64_t sm;

            gt_dims(&g, g.pp, 0, &nt, &ns, &ne, &sm);
            if (nt > 16u) {
                /* G7IMPLB3 (g7_frag_tex50 C): more than 16 textures are one contiguous array of 32 B states with the sampler array right behind the last state (no indirection, no count) */
                if (reserve(&g, R_BIND, 0x20 * (nt + ne), 0x100, &ta, "texture-state + sampler array"))
                    goto out;
                sa = ta + 0x20 * nt;
            } else if (reserve(&g, R_BIND, 32 * nt, 0x100, &ta, "texture-state array") || reserve(&g, R_BIND, 0x20 * ne, 0x100, &sa, "sampler array"))
                goto out;
            if (gt_write(&g, g.pp, 0, 0xb80, ta, sa, &smp, 1))
                goto out;
        } else {
            /* py :_sampled_texture (H, 31 textured scenes): binding table at +0xb80 {texture array +0xba0, sampler array +0xbc0}, the texture state at +0xba0, the user sampler at
             * +0xbc0 and the driver's default sampler at +0xbe0; the texture memory (data plane then tag plane) in the constants pool.  A pass with several bindings (multitex) gives
             * every launch its own self-contained slot at launch[k].slot (P: g_e_2pso_tex D5 +0xb80 / +0xc00 / +0xc80: binding table, texture state, sampler, default sampler).
             * D.25: a launch of the general path has a slot of its own shape there: binding table, its texture-state array, its sampler array (P: g_r_tex9 D5 +0xd80: two states, two samplers
             * and the default sampler, the next slot at +0xe40) */
            uint32_t nslot = g.multitex ? g.nlaunch : 1u, sl;

            if (g.multitex && g.slots_end > g.psize[R_BIND]) {
                g_fail(&g, "%u launches with their own D5 slots do not fit the fragment data pool", nslot);
                goto out;
            }
            for (sl = 0; sl < nslot; sl++) {
                const uint32_t sb0 = g.multitex ? g.launch[sl].slot : 0xb80u, key = g.multitex ? g.launch[sl].tex : 0u;
                const struct g1_tex *T = &g.tex[key & G1_TEX_SET ? 0u : key];
                struct agx3_d5_bind_table bt;
                struct agx3_tex_state_read ts;
                struct agx3_sampler s0;
                smpl sm = { 0 };

                if (key & G1_TEX_SET) {
                    uint32_t nt, ns, ne;
                    uint64_t sm2;

                    gt_dims(&g, g.pps[g.launch[sl].pack], key & ~G1_TEX_SET, &nt, &ns, &ne, &sm2);
                    if (gt_write(&g, g.pps[g.launch[sl].pack], key & ~G1_TEX_SET, sb0, sb0 + 0x20u, sb0 + 0x20u + 0x20u * nt, &smp, sl == 0))
                        goto out;
                    continue;
                }
                uint64_t sw_gg = 0;

                if (smp_word_gg(&g, tex_smp(&g, T), &sw_gg))
                    goto out;
                memset(&sm, 0, sizeof sm);
                memset(&bt, 0, sizeof bt);
                bt.tex_array_va = rva(&g, R_BIND) + sb0 + 0x20;
                bt.sampler_array_va = rva(&g, R_BIND) + sb0 + 0x40;
                agx3_d5_bind_table_pack(w, &bt);
                pack_words_to(b, w, AGX3_D5_BIND_TABLE_LENGTH / 4);
                if (put(&g, R_BIND, sb0, b, AGX3_D5_BIND_TABLE_LENGTH, "D5 binding table"))
                    goto out;
                memset(&ts, 0, sizeof ts);                /* py texstate.state_spec of a 2-D texture of the sampled format */
                ts.type = AGX3_TEX_TYPE_TEX2_D;
                ts.format_hi = T->fmt->hi;
                ts.format_lo = T->fmt->lo;
                ts.swz_r = (enum agx3_swizzle3)T->fmt->swz[0]; ts.swz_g = (enum agx3_swizzle3)T->fmt->swz[1]; ts.swz_b = (enum agx3_swizzle3)T->fmt->swz[2]; ts.swz_a = (enum agx3_swizzle3)T->fmt->swz[3];
                if (T->fmt->srgb)
                    ts.unk_00c_b12 = 1;                   /* sampled sRGB: word 3 bit 12 (capture r_texf_srgb), not bit 29 */
                ts.width_m1 = T->w - 1;
                ts.height_m1 = T->h - 1;
                if (T->levels > 1) {
                    ts.multi_level = 1;
                    ts.levels_m1 = T->levels - 1;
                }
                if (T->fmt->bw <= 1 && !T->plain) {       /* a colour texture is allocated with a tag plane and marked compressed; the block formats are plain memory (py texstate.is_compressed); D.29: a small rendered target is plain */
                    ts.compressed_w1 = 1;
                    ts.compressed_w3 = 1;
                }
                ts.base = T->ext_va ? T->ext_va : rva(&g, R_CONST) + T->off;
                ts.tag = T->fmt->bw <= 1 && !T->plain ? ts.base + T->data : 0;
                if (T->pitch && T->ext_va)                /* DISPLAY.md 12.9: a linear rendered target */
                    linear_read_state(&ts, T->pitch);
                agx3_tex_state_read_pack(w, &ts);
                pack_words_to(b, w, AGX3_TEX_STATE_READ_LENGTH / 4);
                if (tex_src(&g, T)->desc_valid)
                    memcpy(b, tex_src(&g, T)->desc, AGX3_TEX_STATE_READ_LENGTH);     /* GG2C3: the descriptor of agx_texdesc_read */
                if (put(&g, R_BIND, sb0 + 0x20, b, AGX3_TEX_STATE_READ_LENGTH, "D5 texture 0"))
                    goto out;
                memset(&s0, 0, sizeof s0);                /* py texstate.sampler_spec */
                s0.mag_filter = sm.mag_lin ? AGX3_FILTER_LINEAR : AGX3_FILTER_NEAREST;
                s0.min_filter = sm.min_lin ? AGX3_FILTER_LINEAR : AGX3_FILTER_NEAREST;
                s0.mip_filter = sm.mip_lin ? AGX3_MIP_FILTER_LINEAR : AGX3_MIP_FILTER_NONE;
                s0.wrap_s = (enum agx3_wrap_mode)sm.wrap[0];
                s0.wrap_t = (enum agx3_wrap_mode)sm.wrap[1];
                s0.wrap_r = (enum agx3_wrap_mode)sm.wrap[2];
                s0.max_lod = (double)sm.lod_max < 15.0 ? (double)sm.lod_max : 15.0;
                s0.compare_unk = 0xf;
                if (sm.lod_min != 0.0f)
                    s0.min_lod = sm.lod_min;
                smp_word_bytes(b, sw_gg);
                if (put(&g, R_BIND, sb0 + 0x40, b, 8, "D5 sampler 0"))
                    goto out;
                agx3_sampler_pack(w, &smp);
                pack_words_to(b, w, 2);
                if (put(&g, R_BIND, sb0 + 0x60, b, 8, "D5 sampler 1"))
                    goto out;
                if (sl == 0)
                    g.sampler_word = sw_gg;
            }
        }
    }

    /* ---- the stream and its records ---- */
    {
        int32_t clip[4];

        clip_rect(&g, &sc->draws[0], clip);
        if (clip[2] <= clip[0] || clip[3] <= clip[1]) {
            g_fail_empty_clip(&g);
            goto out;
        }
        {
            uint32_t sc_entries_off, db_off, w[8], ke;
            struct agx3_scissor_entry e0, e1;
            struct agx3_depth_bias_entry db;
            uint8_t b[16];

            if (g4_plan(&g))
                goto out;
            if (build_stream(&g, x, vs_esl_off, fs_esl_off, &stream_off))
                goto out;
            if (put(&g, R_STREAM, stream_off, x->st.buf, x->st.n, "control stream"))
                goto out;
            /* the objects: scissor array (entry 0 = the whole target, then the selected one), depth-bias entry 0 (py :_objects_list) */
            agx3_rule_default_scissor_entry(&e0);
            e0.max_x = g.width;
            e0.max_y = g.height;
            if (reserve(&g, R_SCISSOR, 16, 16, &sc_entries_off, "scissor entry 0"))
                goto out;
            agx3_scissor_entry_pack(w, &e0);
            pack_words_to(b, w, 4);
            if (put(&g, R_SCISSOR, sc_entries_off, b, 16, "scissor entry 0"))
                goto out;
            for (ke = 0; ke < g.nsce; ke++) {                   /* py rules.scissor_entry (H): the clip rectangle as integers (r2_t_vp pair); GG4SPEC P.1: one entry per distinct rectangle, in first-use order */
                agx3_rule_default_scissor_entry(&e1);
                e1.min_x = (uint32_t)g.sce[ke][0]; e1.min_y = (uint32_t)g.sce[ke][1]; e1.max_x = (uint32_t)g.sce[ke][2]; e1.max_y = (uint32_t)g.sce[ke][3];
                e1.min_z = g.sce_z[ke][0]; e1.max_z = g.sce_z[ke][1];
                if (reserve(&g, R_SCISSOR, 16, 16, &sc_entries_off, "scissor entry"))
                    goto out;
                agx3_scissor_entry_pack(w, &e1);
                pack_words_to(b, w, 4);
                if (put(&g, R_SCISSOR, sc_entries_off, b, 16, "scissor entry"))
                    goto out;
            }
            memset(&db, 0, sizeof db);
            if (g.has_depth && agx_gen1_zs_class(sc->depth.dxgi_format) == 3)
                db.constant = 1.0f / 65535.0f;               /* py rule d16_depth_bias (H, r_dep_d16 / r3_d16_only): one D16 step when no bias is set (a bias is refused in the class) */
            if (reserve(&g, R_DBIAS, 12, 4, &db_off, "depth bias entry 0"))
                goto out;
            agx3_depth_bias_entry_pack(w, &db);
            pack_words_to(b, w, 3);
            if (put(&g, R_DBIAS, db_off, b, 12, "depth bias entry 0"))
                goto out;
            for (ke = 0; ke < g.ndbe; ke++) {                   /* GG4SPEC R.2: the pass's biases (entry k + 1 at 12 (k + 1)) */
                db.constant = g.dbe[ke][0]; db.slope = g.dbe[ke][1]; db.clamp = g.dbe[ke][2];
                if (g.has_depth && agx_gen1_zs_class(sc->depth.dxgi_format) == 3)
                    db.constant /= 65535.0f;                    /* D24STG: the D16 constant bias is in D3D's unorm unit (r = 1/65535 of depth) as Apple's unbiased D16 entry 0 is (1/65535); unscaled, one unit moved depth by 1.0 (test_depth_bias: bias > 0 left the clear 0xffff, bias < 0 gave 0).  D32 stays raw (hardware float unit) */
                if (reserve(&g, R_DBIAS, 12, 4, &db_off, "depth bias entry"))
                    goto out;
                agx3_depth_bias_entry_pack(w, &db);
                pack_words_to(b, w, 3);
                if (put(&g, R_DBIAS, db_off, b, 12, "depth bias entry"))
                    goto out;
            }
        }
    }

    /* ---- D0 (py :1303-1330) ---- */
    {
        struct agx3_d0_draw d0;
        uint32_t w[64], j;
        uint8_t b[0x120 + 0x20 * (2 * AGX_SCENE_MAX_TEX + 1)];

        memset(b, 0, sizeof b);
        agx3_rule_default_d0_draw(&d0);
        d0.l5_base_008 = d0.l5_base_00c = d0.l5_base_018 = rva(&g, R_CTXSW);
        for (j = 0; j < (g.ms ? g.ms : 1u); j++) {
            uint32_t sx = 8, sy = 8;

            (void)agx_msaa_position(g.ms ? g.ms : 1u, j, &sx, &sy);           /* py rules.sample_positions(n): (8, 8) at 1 sample, the D3D patterns of r_ms2 / r_ms4 / r_ms8 */
            d0.sample_pos_f[2 * j] = (float)sx / 16.0f;
            d0.sample_pos_f[2 * j + 1] = (float)sy / 16.0f;
        }
        if (nct != 2) {
            g_fail(&g, "the pack holds %d constants-heap tables reached by D0 (expected 2; py :1308 NeedsRule)", nct);
            goto out;
        }
        if (ct_off[0][0] > ct_off[1][0]) {
            uint32_t t0 = ct_off[0][0], t1 = ct_off[0][1];

            ct_off[0][0] = ct_off[1][0]; ct_off[0][1] = ct_off[1][1];
            ct_off[1][0] = t0; ct_off[1][1] = t1;
        }
        d0.unk_038_b = rva(&g, R_CONST) + ct_off[0][1];
        d0.unk_030_a = rva(&g, R_CONST) + ct_off[1][1];
        if (sc->draws[0].first_instance)
            d0.unk_08c = sc->draws[0].first_instance;                    /* py rule base_instance (H, one scene) */
        if (g.vsize)                                                     /* py :882: only a bound vertex buffer sets D0 +0xa0 */
            d0.vertex_buffer_va = g.vb_inplace ? sc->draws[0].vb[0].gpu_va : rva(&g, R_CONST) + g.vb_off;   /* D.27: in place = the buffer's own VA (Metal binds a buffer by its address, D0 +0xa0 = buffer + offset) */
        if (g.vsize) {                                                   /* SECS6: AGXUMD_SECPROBE_VB0, unset = nothing */
            uint64_t pva;

            if (secprobe_vb0(&pva))
                d0.vertex_buffer_va = pva;
        }
        if (d0c8_knob() == 1) {
            d0.unk_0c8 = (uint64_t)(uint32_t)d0.l5_base_008 | (uint64_t)(uint32_t)d0.l5_base_00c << 32;
            d0.unk_0d0 = d0.unk_010;
            g.img->d0c8 = 1;
        }
        if (sc->vis_va)                                                  /* GG4U2 Q.2: D0 +0x0 = the visibility slot (C #1316) */
            d0.visibility_buffer_va = sc->vis_va;
        agx3_d0_draw_pack(w, &d0);
        pack_words_to(b, w, AGX3_D0_DRAW_LENGTH / 4);
        if (pp->vs_d0_table) {      /* CAPIMPL (G4DEC 1e, g4_vs_cb14 C): U2..U31 of launch 0 as D0 table entries 1..15 (D0 + 0xa8 .. + 0x120); entry 0 is the vertex buffer word */
            uint32_t uw[AGX_BIND_UNI_WORDS];

            for (k = 0xa8; k < AGX3_D0_DRAW_LENGTH; k++)
                if (b[k]) {
                    g_fail(&g, "the D0 table of the 32-word vertex window (CAPIMPL) meets a D0 word at +0x%x (AGXUMD_D0C8)", k);
                    goto out;
                }
            draw_uni(&g, 0, uw);
            agx_pipe_d0_table_xl(uw, sc->draws[0].vs_unix, b + 0xa8);
        }
        if (pp->vs_tex && vtex_d0(&g, b, d0_off))
            goto out;
        if (put(&g, R_DESC, d0_off, b, pp->vs_tex ? d0_bytes(pp) : pp->vs_d0_table ? AGX3_D0_DRAW_LENGTH + 0x20 : AGX3_D0_DRAW_LENGTH, "D0 descriptor pool"))
            goto out;
    }

    /* ---- the user block (py :_submit, 1217-1308) ---- */
    {
        struct agx3_user_block ub;
        uint64_t prop;
        uint32_t w[AGX3_USER_BLOCK_LENGTH / 4];
        static const char *const grp[5] = { "uma3d", "uma_ta", "f838", "bgword", "pbgword" };
        uint64_t pv[12];
        uint64_t prims = 0;

        (void)grp; (void)prop; (void)pv;
        agx3_rule_default_user_block(&ub);
        ub.stream_va = rva(&g, R_STREAM) + stream_off;
        ub.ctxsw_base_va = rva(&g, R_CTXSW);
        ub.ctxsw_second_va = rva(&g, R_CTXSW) + 0xc0;
        ub.ctxsw_state_va = rva(&g, R_CTXSW) + 0x980;
        ub.scissor_array_va = rva(&g, R_SCISSOR);
        ub.depth_bias_array_va = rva(&g, R_DBIAS);
        ub.d5_fragment_data_va = rva(&g, R_BIND);
        /* USER_DRAW_PASS (py rules.py:176, P / H / U) */
        ub.ptc_gtp_reload = AGX3_RULE_USER_DRAW_PASS_PTC_GTP_RELOAD;
        ub.ptc_frg_reload = AGX3_RULE_USER_DRAW_PASS_PTC_FRG_RELOAD;
        ub.user4b_a738_flag = AGX3_RULE_USER_DRAW_PASS_USER4B_A738_FLAG;
        ub.tile_bg_marker = AGX3_RULE_USER_DRAW_PASS_TILE_BG_MARKER;
        ub.tile_bg_program_flag = AGX3_RULE_USER_DRAW_PASS_TILE_BG_PROGRAM_FLAG;
        ub.tile_program_flag = AGX3_RULE_USER_DRAW_PASS_TILE_PROGRAM_FLAG;
        ub.unk_6ac = AGX3_RULE_USER_DRAW_PASS_UNK_6AC;
        ub.flag_63c_b8 = AGX3_RULE_USER_DRAW_PASS_FLAG_63C_B8;
        ub.flag_63c_b9 = AGX3_RULE_USER_DRAW_PASS_FLAG_63C_B9;
        ub.pass_flag_7d8_b0 = AGX3_RULE_USER_DRAW_PASS_PASS_FLAG_7D8_B0;
        ub.zls_pass_654 = AGX3_RULE_USER_DRAW_PASS_ZLS_PASS_654;
        ub.tile_width = AGX3_RULE_USER_DRAW_PASS_TILE_WIDTH;
        ub.tile_height = AGX3_RULE_USER_DRAW_PASS_TILE_HEIGHT;
        ub.msaa_mode = AGX3_RULE_USER_DRAW_PASS_MSAA_MODE;
        ub.process_tiles = AGX3_RULE_USER_DRAW_PASS_PROCESS_TILES;
        ub.depth_clear_value = AGX3_RULE_USER_DRAW_PASS_DEPTH_CLEAR_VALUE;
        ub.layer_count = g.rtv && g.rtv->layered_n > 1u ? g.rtv->layered_n : AGX3_RULE_USER_DRAW_PASS_LAYER_COUNT;   /* LAYERED4 LAYERPASS: user +0x898 = n (g8_layer_vs_rgba32f 8, g8_layer_vs_rgba8 4) */
        /* py rules.primitive_count_flag (P, hardware fact): at least one draw, every count known, sum of primitives * instances below 5 */
        for (uint32_t i2 = 0; i2 < sc->ndraws; i2++)
            prims += topo_primitives(sc->draws[i2].topology, sc->draws[i2].count) * sc->draws[i2].instance_count;
        ub.tile_bg_program_flag = prims < 5;
        ub.render_width = g.width;
        ub.render_height = g.height;
        ub.target_width = g.width;
        ub.target_height = g.height;
        ub.sample_count = 1;
        ub.sample_pos[0].x = agx3_rule_sample_pos[1][0][0];
        ub.sample_pos[0].y = agx3_rule_sample_pos[1][0][1];
        if (g.ms) {                                   /* py build.py:1217-1226 rules msaa_pass / msaa_store_only / sample_positions */
            uint32_t mm, tw, th, sx, sy;

            agx_msaa_user(g.ms, &mm, &tw, &th);
            ub.sample_count = g.ms;
            ub.msaa_mode = mm;
            ub.tile_width = tw;
            ub.tile_height = th;
            ub.unk_57c = 1;
            ub.pass_flag_7d8_b1 = g.msres ? 1 : 0;
            for (uint32_t s1 = 0; s1 < g.ms; s1++) {
                (void)agx_msaa_position(g.ms, s1, &sx, &sy);
                ub.sample_pos[s1].x = sx;
                ub.sample_pos[s1].y = sy;
            }
        }
        ub.tile_bytes_per_pixel = tile_bpp(&g);      /* py: max(8, colour bytes per pixel * targets) (Q9); CAPTURE-G-GEN 10: a power of two */
        ub.pass_id = pass_id;
        {   /* py rules.f247_flag (P, hardware fact): 1 iff the primitives of the direct draws total < 63 */
            uint64_t tot = 0;

            for (uint32_t i2 = 0; i2 < sc->ndraws; i2++)
                tot += topo_primitives(sc->draws[i2].topology, sc->draws[i2].count);
            ub.f247_flag = tot < 63;
        }
        ub.load_store_flag_645 = (g.load || g.mixed || (g.z_load && !g.z_ro) || psuav_side(&g)) ? 1 : 0;   /* CAPIMPL P1 (g4_psuav_store_e / _late / _noatt / _tex C): a side-effect fragment sets 645 */   /* G4A S3 (g4_dsrv_ro C): a depth Load without a store leaves 645 0 */   /* py rules.flag_645: every attachment Load + Store (the colour is stored always); G3FA mixed pass, G3FB Z Load */
        ub.ta_kernel_clear_646 = 0;          /* py flag_646 (H): a no-draw pass only */
        ub.integer_colour_64d = 0;
        ub.d16_64e = 0;
        if (g.has_depth) {
            /* py rules.depth_user (H): depth32f cleared and stored */
            float cz = g.z_load ? 1.0f : sc->depth.clear_depth;   /* G3DEC 8 (C): a depth Load pass carries the encoder's default clear value 1.0 (0x3f800000), not a zero */
            uint32_t zb;

            memcpy(&zb, &cz, 4);
            ub.zls_width_m1 = g.width - 1;
            ub.zls_height_m1 = g.height - 1;
            ub.zls_pass_654 = 2;
            ub.unk_3c8_b2 = 1;
            ub.z_tag_plane = 1;
            ub.z_store = 1;
            ub.depth_clear_value = zb;
            if (agx_gen1_zs_class(sc->depth.dxgi_format) == 3) {
                /* py rules.depth_user / rule d16_pass (H, r_dep_d16 / r3_d16_only): z_format D16, the device flag (+0x490 bit 18), the D16 byte +0x64e, clear = round(clear * 65535) */
                const float c = cz < 0.0f ? 0.0f : cz > 1.0f ? 1.0f : cz;

                ub.z_format = AGX3_ZLS_FORMAT_D16;
                ub.device_flag_133c = 1;
                ub.d16_64e = 1;
                ub.depth_clear_value = (uint32_t)(c * 65535.0f + 0.5f);
            }
            if (g.z_load) {
                /* GG3Z Z.0 (AGX_GG_ZLOAD): ZLS Z Load = bit 15 of the control word (Mesa's ZLS control layout, which the S Load bit 14 below follows; inside our zero_3c8_b9 field, bits 9..17).  UNPROVEN: no capture has a
                 * draw pass with a depth Load.  No clear value; the load planes are the store planes (written below) */
                ub.zero_3c8_b9 |= 1u << (15 - 9);
                /* G3DEC 8 (C, g3_rgba8_l_d32_ls): bit 15 is confirmed; Apple keeps the clear value (0x3f800000), and sets pass_flag_7d8_b3 (+0x7db) = depth Load (0 in the colour-only Load, 1 in the depth-only
                 * no-draw Load and in colour Load + depth Load) */
                ub.pass_flag_7d8_b3 = 1;
                if (g.z_ro)
                    ub.z_store = 0;                  /* G4A S3 (G4DEC 2, g4_dsrv_ro C): ZLS 0x00008044: Z Load, compressed, tag plane, no z_store */
            }
            if (sc->depth.zv.on && sc->depth.zv.slice > 0) {
                /* G3DEC 6 (C, g3_d32arr4_s2, slice 2 of an array of 4): the user words +0x3f8 and +0x420 (agx3_user.xml zero_reg15400 / zero_reg15420, regs 0x15400 / 0x15420) are 1; a level view (g3_d32chain_l1) leaves them
                 * 0.  Slice 0 of an array is not captured: it keeps 0 (its plane is the plain target's, no offset) */
                ub.zero_reg15400 = 1;
                ub.zero_reg15420 = 1;
                if (sc->depth.zv.levels > 1 && sc->depth.zv.layers > 1)
                    ub.zero_reg15400 = ub.zero_reg15420 = 0x4001;   /* G7IMPLA2 (G7DECA 4, g7_dsrv_arrmip C): slice 2, level 0 and level 1 of an array of 3 x 4 levels: both words 0x4001 (array + mip chain); the validator allows it with ZLS 0x80044 */
            }
            if (g.nocol && sc->depth.zv.on && sc->depth.zv.levels == 2 && sc->depth.zv.layers == 6 && (sc->depth.zv.w << sc->depth.zv.level) == 32 && (sc->depth.zv.h << sc->depth.zv.level) == 32)
                ub.zero_reg15400 = ub.zero_reg15420 = 0xbc000;   /* ZVAL3 (g10_darr_32_m2 / g10_dcube_32_m2, ZLS 0x80045 + flags 0x10001): EVERY colourless pass into a slice / level of a 32 x 32 two-level D32 array / cube of 6, slice 0 too, has both words 0xbc000; the rule behind the value is not decoded, only this shape is captured */
            ub.depth_load_va = ub.depth_store_va = ub.depth_copy_va = rva(&g, R_RTD) + g.zo_d;
            ub.depth_load_tag_va = ub.depth_store_tag_va = ub.depth_copy_tag_va = rva(&g, R_RTD) + g.zo_dt;
            if (g.z_plain) {
                /* G4A S1 (G4DEC 2, g4_dsrv_small setup C): ZLS 0x00080000 = z_store alone; the tag VA words are 0 (Apple's 8x8 plane has none) */
                ub.unk_3c8_b2 = 0;
                ub.z_tag_plane = 0;
                ub.depth_load_tag_va = ub.depth_store_tag_va = ub.depth_copy_tag_va = 0;
            }
            if (g.has_stencil) {
                /* py rules.depth_user, the stencil part (P: r_dep_d32s8 against r_dep_d32, r3_st_*_store against r_st_*): compressed + tag plane bits, the clear value, +0x7dc set when the
                 * stencil is NOT stored; the plane at stencil offset, its tag plane behind the data */
                ub.unk_3c8_b4 = 1;
                ub.s_tag_plane = 1;
                ub.stencil_clear_value = (g.st_store && !g.st_load) ? (sc->depth.clear_stencil & 0xffu) : 0;
                ub.pass_flag_7dc = g.st_store ? 0 : 1;
                if (g.st_load)
                    ub.pass_flag_7dc = 1;            /* G4A G2 (G4DEC 4, g4_dsl C): +0x7dc = 1 with a stencil Load too (the plane is loaded and stored) */
                ub.s_store = g.st_store;
                if (g.st_load)                       /* ZLS bit 14 = S Load (Mesa; inside the field our XML calls zero_3c8_b9, bits 9..17): the plane at the stencil load VAs is read into the tiles */
                    ub.zero_3c8_b9 |= 1u << (14 - 9);
                ub.stencil_load_va = ub.stencil_store_va = ub.stencil_copy_va = rva(&g, R_RTD) + g.zo_s;
                ub.stencil_load_tag_va = ub.stencil_store_tag_va = ub.stencil_copy_tag_va = rva(&g, R_RTD) + g.zo_st;
                if (g.nocol && !g.st_load && !g.st_store) {
                    /* G7IMPLA1 (C, g7_d32s8_dclear_skeep / _sdc): a stencil neither loaded nor stored has only the store VAs; the load and copy VAs are 0 */
                    ub.stencil_load_va = ub.stencil_copy_va = 0;
                    ub.stencil_load_tag_va = ub.stencil_copy_tag_va = 0;
                }
            }
        }
        /* program pointers (py :1251-1270) */
        {
            int esl[6];

            for (k = 0; k < 6; k++)
                esl[k] = esl_f_tag[k];                 /* partial_background, background_args, eot_a, eot_b, partial_eot_a, partial_eot_b */
            {
                int pbg = esl[0] >= 0 ? esl[0] : esl[1], bg = esl[1], ea = esl[2], eb = esl[3] >= 0 ? esl[3] : esl[2], pea = esl[4] >= 0 ? esl[4] : esl[2], peb = esl[5] >= 0 ? esl[5] : eb;
                int all[6] = { bg, ea, eb, pbg, pea, peb };

                for (k = 0; k < 6; k++)
                    if (all[k] < 0) {
                        g_fail(&g, "no program for user word %u (py :1270 NeedsRule)", k);
                        goto out;
                    }
                ub.background_args_va = rva(&g, R_ESLF) + g.it_off[bg];
                ub.eot_a_va = rva(&g, R_ESLF) + g.it_off[ea];
                ub.eot_b_va = rva(&g, R_ESLF) + g.it_off[eb];
                ub.partial_background_va = rva(&g, R_ESLF) + g.it_off[pbg];
                ub.partial_eot_a_va = rva(&g, R_ESLF) + g.it_off[pea];
                ub.partial_eot_b_va = rva(&g, R_ESLF) + g.it_off[peb];
            }
        }
        /* vertex_buffer_va (+0x830): the 64-byte scene block of the constants heap (py :1272-1277) */
        for (i = 0; i < pp->nitems; i++)
            if (!g.esl[i] && g.it_role[i] == R_CONST && pp->items[i].offset == scene_block_off) {
                if (sb >= 0) {
                    g_fail(&g, "two scene constants blocks in the pack");
                    goto out;
                }
                sb = (int)i;
            }
        if (sb < 0) {
            g_fail(&g, "no scene constants block in the pack (py :1275 NeedsRule)");
            goto out;
        }
        ub.vertex_buffer_va = rva(&g, R_CONST) + g.it_off[sb];
        /* program properties (py :1279-1290, progprops.GROUPS): the words that travel with the programs, from the pack */
#define PROP(group, field, dst) do { uint64_t v_; if (agx_pp_prop_get(pp, group, field, &v_) != 0) { g_fail(&g, "the pack holds no program property %s.%s (py progprops NeedsProp)", group, field); goto out; } (dst) = v_; } while (0)
        {
            uint64_t v;

            if (pp->spill_valid) {
                /* the pool request of the pass (agxumd_props.h): the vertex program, the fragment program and the driver's helper program (background / end of tile) of the pass; the tile
                 * terms come from this pass's tile size, samples and bytes per pixel */
                struct agx_uma_words t, d3;

                agx_props_pass(&pp->spill_vs, &pp->spill_fs, ub.tile_width, ub.tile_height, ub.sample_count, ub.tile_bytes_per_pixel, &t, &d3);
                if (uma_apple_knob() == 1 && d3.word2 > 0x2b1u) {
                    d3.ideal_pool = 0x37b0000u;
                    d3.word2 = 0x2b1u;
                } else if (uma_apple_knob() == 2) {
                    struct agx_stage_in fs0 = pp->spill_fs;
                    struct agx_uma_words t0;

                    fs0.scratch = 0;
                    fs0.t438 = 0;
                    agx_props_pass(&pp->spill_vs, &fs0, ub.tile_width, ub.tile_height, ub.sample_count, ub.tile_bytes_per_pixel, &t0, &d3);
                }
                ub.uma3d_min_pool = (uint32_t)d3.min_pool; ub.uma3d_ideal_pool = (uint32_t)d3.ideal_pool;
                ub.uma3d_word2 = (uint32_t)d3.word2; ub.uma3d_self_reserve = (uint32_t)d3.self_reserve;
                ub.ta_uma_min_pool = (uint32_t)t.min_pool; ub.ta_uma_ideal_pool = (uint32_t)t.ideal_pool;
                ub.ta_uma_word2 = (uint32_t)t.word2; ub.ta_uma_self_reserve = (uint32_t)t.self_reserve;
            } else {
                PROP("uma3d", "uma3d_min_pool", v); ub.uma3d_min_pool = (uint32_t)v;
                PROP("uma3d", "uma3d_ideal_pool", v); ub.uma3d_ideal_pool = (uint32_t)v;
                PROP("uma3d", "uma3d_word2", v); ub.uma3d_word2 = (uint32_t)v;
                PROP("uma3d", "uma3d_self_reserve", v); ub.uma3d_self_reserve = (uint32_t)v;
                PROP("uma_ta", "ta_uma_min_pool", v); ub.ta_uma_min_pool = (uint32_t)v;
                PROP("uma_ta", "ta_uma_ideal_pool", v); ub.ta_uma_ideal_pool = (uint32_t)v;
                PROP("uma_ta", "ta_uma_word2", v); ub.ta_uma_word2 = (uint32_t)v;
                PROP("uma_ta", "ta_uma_self_reserve", v); ub.ta_uma_self_reserve = (uint32_t)v;
            }
            PROP("f838", "pipeline_class_838", v); ub.pipeline_class_838 = (uint32_t)v;
            PROP("bgword", "background_program_word", v); ub.background_program_word = v;
            PROP("pbgword", "partial_background_word", v); ub.partial_background_word = v;
        }
#undef PROP
        if (!G1_NOFS(&g) && g.gt_one && g.pp->fs_gentex) {
            /* TEXCOUNT (g8_frag_tex64 / g8_frag_tex100 / g7_frag_tex50 C, TEXCOUNT-DECODE 1a): a general-path textured pass with more than 16 textures or more than one user sampler has
             * +0x838 = 4 (one texture + one sampler: 3, the pack's value) */
            uint32_t tnt, tns, tne;
            uint64_t tsm;

            gt_dims(&g, g.pp, 0, &tnt, &tns, &tne, &tsm);
            if (tnt > 16u || (tsm & (tsm - 1ull)) != 0)
                ub.pipeline_class_838 = 4;
        }
        if (g.nocol) {  /* rule nocolour_attach (H: r2_t_depthonly, r3_d*_only, r3_s8_only; py build.py:1278): background words 0x40, ZLS flag bit 0 with the depth plane, pass flag 7d8 bit 2 */
            ub.background_program_word = ub.partial_background_word = 0x40;
            ub.zls_no_colour_with_depth = g.has_depth != 0;
            ub.pass_flag_7d8_b2 = 1;
        }
        if (g.noatt) {  /* CAPIMPL3 P2 (g4_psuav_noatt C): nothing is cleared, loaded or stored: 7d8 = b2 only (0x00010000), process_tiles 0, 63c b9 0; 3c8 stays 0 (no ZLS) */
            ub.pass_flag_7d8_b0 = 0;
            ub.process_tiles = 0;
            ub.flag_63c_b9 = 0;
        }
        if (g.load) {   /* loadAction = Load after an earlier pass: py prefill.PrefillDrawBuilder._submit (rules load_flags, background_words, NODRAW_COMPRESSED_USER) */
            ub.pass_flag_7d8_b0 = 0;                          /* load_flags: int(load == 'clear') */
            ub.flag_63c_b9 = 1;                               /* load != dontcare */
            ub.background_program_word = ub.partial_background_word = UINT64_C(0xffff800000000000);   /* background_words(load, earlier pass) */
            ub.pass_flag_7d8_b2 = 1;                          /* NODRAW_COMPRESSED_USER */
            ub.process_tiles = 0;
            /* DISPLAY.md 12.9: on a linear target the pair keeps the compressed Load pass's values (the only Load form on hardware; no capture has a Load of an uncompressed target, rule
             * nodraw_pass U).  LinearRtLoadFlags 1 (AGXUMD_LINRT_LDF) gives the uncompressed 1x1 background form instead (b2 0, process_tiles 1): the A/B of the hardware plan */
            if (g.rt_pitch && agx_kmt_knob("AGXUMD_LINRT_LDF", "LinearRtLoadFlags", 0) == 1) {
                ub.pass_flag_7d8_b2 = 0;
                ub.process_tiles = 1;
            }
        }
        if (g.load && g.rtv && g.rtv->layered_n > 1u) {   /* LAYERLOAD (LAYERED6 E-DUMP, run ht1130T055359: our layered Load pass user block against g12_layer_load_rgba32f_32 differs in +0x490 b0, +0x640 b40, +0x7d8, +0x820 and the VA / size words only): Apple's Load pass, layered or not, is the uber form (b0 1, b2 0, process_tiles 1, 645 0, tile_bg_program_flag 1); ours is the NODRAW_COMPRESSED_USER form of the slice-load donor */
            ub.tile_bg_program_flag = 1;
            ub.pass_flag_7d8_b0 = 1;
            ub.pass_flag_7d8_b2 = 0;
            ub.process_tiles = 1;
            ub.load_store_flag_645 = 0;
        }
        if (g.mixed)    /* G3FA I4 (g3_rgba8_l_c): the clear-class flags with b0 = some target is cleared, 645 1 (an attachment is loaded and stored), b2 0, process_tiles 1; the background words stay 0x40 / 0 */
            ub.pass_flag_7d8_b0 = (((1u << g.ncolor) - 1u) & ~g.ld_mask) != 0;
        if (g.nocol && !g.noatt && g.has_depth && g.z_load) {
            /* ZVAL (ZVAL-DECODE.md, C g8_d32_only_dload, g8_d32s8_dload_sload_draw, g8_d32s8_dload_sclear_draw): a colourless pass that LOADS the depth: the clear-class flags are b0 = some attachment is cleared
             * (the stencil of dload_sclear_draw: 0x1010001, + 0x820 b0 = process_tiles 1; nothing cleared: 0x1010000 / 0x101010000, process_tiles 0) and the background words are 0, not 0x40 */
            const int any_clear = g.has_stencil && g.st_store && !g.st_load;

            ub.pass_flag_7d8_b0 = any_clear;
            ub.process_tiles = any_clear;
            ub.background_program_word = ub.partial_background_word = 0;
        }
        if (g.load && g.has_depth && !g.z_load) {
            /* G4A G1 (G4DEC 4, g4_l_dclear C): colour Load + depth Clear: b0 = some attachment (here the depth) is cleared, process_tiles 1; every other word is the Load pass's */
            ub.pass_flag_7d8_b0 = 1;
            ub.process_tiles = 1;
        }
        if (g.load && g.ms && g.msres) {   /* G3FB I3 (G3DEC 3, g3_ms4_lr C): a Load / Resolve pass: +0x645 0, b2 0 and process_tiles 1 (the uber end-of-tile program); b1 = the resolve is the MS block's */
            ub.load_store_flag_645 = 0;
            ub.pass_flag_7d8_b2 = 0;
            ub.process_tiles = 1;
        }
        if (g.load && g.ms && (agx_gg_bits() & AGX_GG_MSLATE)) {              /* msaadec202 (p9diff g3_ms4_lr / g3_ms4_ls against our late Load / Resolve pass, HW: KMD E_USER_VALUE on +0x7d8 = 0x100): both captured 4x Load passes have b0 = 1, b1 = 0 (+0x7d8 = 0x1, a value of the captured set); b1 = 1 is the store-and-resolve pass (g8_ms4_*, svdepth 1x -> 4x) */
            ub.pass_flag_7d8_b0 = 1;
            ub.pass_flag_7d8_b1 = 0;
        }
        if (g.clrh)     /* py rules.background_words('clear', earlier_pass=True): the 0x40 bit only while no earlier pass stored the target (r2_clrdraw_C_S against r2_t0) */
            ub.background_program_word = ub.partial_background_word = UINT64_C(0xffff800000000000);
        if (g.load && ldpar_knob(0) == 1)
            ub.pipeline_class_838 = 3;
        if (!G1_NOFS(&g) && g.pp->fs_ps_img) {   /* G7IMPLB2 P4 (g7_psuav_* C): the per-pass props of a RW-texture program: +0x838 = 4 with RW reads, 3 for write-only / atomics; +0x648 = 1 with plain image ops, 0 for an atomic-only one */
            const uint32_t pf = g.pp->fs_ps_imgf;

            ub.pipeline_class_838 = (pf & (AGX3_PSF_WONLY | AGX3_PSF_ATOMIC)) ? 3u : 4u;
            ub.zero_64c = (pf & AGX3_PSF_PLAIN) ? 1u : 0u;       /* UAV (PSIMGSZ, retired PKG206): G7DECB 2c says +0x648 BYTE 4 (bit 32 of the qword = zero_64c); the old word wrote bit 0 (zero_648), a value no capture has: the KMD gate refuses it (HW ht1129T071413, vstatus 24) */
        }
        if (ms_loop_pass(&g)) {   /* MSLOOP4 (g10_ms4_psatom C, MSAA3-DECODE 61 / MSLOOP4-DECODE 2.6): integer_colour_64d 1, pipeline_class_838 2 (the +0x7d8 word 0x101 of the capture is b0 + the resolve's b1, set above) */
            ub.integer_colour_64d = 1;
            ub.pipeline_class_838 = 2;
        }
        if ((g.clrh || g.load) && p9tile_knob(2) == 1) {    /* P9HANG.md round 8 test: the first-use bit with the later-pass programs */
            ub.background_program_word |= 0x40;
            ub.partial_background_word |= 0x40;
        }
        if (sc->vis_va)                                                  /* GG4U2 Q.2: user +0x6c0 names the same slot (C #1691, r3_occl_count) */
            ub.visibility_buffer_va = sc->vis_va;
        agx3_user_block_pack(w, &ub);
        pack_words_to(img->user, w, AGX3_USER_BLOCK_LENGTH / 4);
    }

    /* ---- place the pack's items, then the generated data regions ---- */
    for (i = 0; i < pp->nitems; i++) {
        const agx_pp_item *it = &pp->items[i];
        uint32_t n, j;
        const agx_pp_hole *h;

        if (g.it_role[i] < 0)
            continue;
        if (place_item(&g, i, tmp, 0x80000))
            goto out;
        if (g.clrh_abi && !strcmp(it->kind, "pass_program_hist") && hist_patch(&g, it, tmp))
            goto out;
        if (!strcmp(it->family, "esl") && ((g.clrh && !strcmp(it->kind, "pass_program_hist")) || (g.load && !strcmp(it->kind, "pass_program"))) &&
            p9tile_knob(1) == 1) {
            /* P9HANG.md round 8 test: the later-pass tile programs declare X 0 / 1 while the pass's pixel program stages up to X 16; raise them to the pixel program's X */
            const int q = agx_pipe_fs_esl_tex_word(tmp, it->length);
            const uint32_t px = pass_fs_x(&g), lo = q >= 0 ? (uint32_t)(tmp[q] | tmp[q + 1] << 8) : 0;

            if (q >= 0 && lo >> 6 < px) {
                const uint32_t v = (lo & 0x3f) | px << 6;

                tmp[q] = (uint8_t)v;
                tmp[q + 1] = (uint8_t)(v >> 8);
                img->tile_tpr_x = px;
            }
        }
        if (shdr_guard(&g, i, tmp))                          /* SHDRGUARD: after every per-item patch above, no ldshdr pointer may differ from the resolver's */
            goto out;
        if (g.it_role[i] == R_VA0 && !strcmp(it->family, "va0")) {
            /* py :_regions: the typed VA-0 records are the bytes of their table entry (Q6: word 1 = varying components); the store's holes are zeroed first */
            h = agx_pp_item_holes(pp, it, &n);
            for (j = 0; j < n; j++)
                if (!strcmp(h[j].kind, "va0.varying_word") || !strcmp(h[j].kind, "unknown"))
                    memset(tmp + h[j].offset, 0, h[j].length);
            for (j = 0; j < x->nva0; j++) {
                const va0rec *r = &x->va0[j];

                if (r->off >= it->length)
                    continue;                        /* D.24: the entry of a pack past the template table (refused before 103): written into the VA-0 pool behind it, below */
                if (r->off + r->len > it->length || memcmp(tmp + r->off, r->b, 4) != 0) {
                    g_fail(&g, "VA-0 table entry at +0x%x does not hold the record header (py :_regions assert)", r->off);
                    goto out;
                }
                for (k = 4; k < r->len; k++)
                    if (tmp[r->off + k]) {
                        g_fail(&g, "VA-0 table entry at +0x%x is not empty behind its header", r->off);
                        goto out;
                    }
                memcpy(tmp + r->off, r->b, r->len);
            }
        }
        if (g.textured && (int)i == sb && !(pp->tex_load && it->length < 0x48)) {   /* py rule sampler_record (P): the driver's sampler record at +0x40 of the scene block, inline regime only.
                                                      * D.24: the Load donor's scene block (region regime) is 0x40 bytes: no record there (UNPROVEN: the textured Load pass is not captured; the D5 slots carry the samplers) */
            if (it->length < 0x48) {
                g_fail(&g, "the scene block is shorter than 0x48 bytes");
                goto out;
            }
            for (k = 0; k < 8; k++)
                tmp[0x40 + k] = (uint8_t)(g.sampler_word >> (8 * k));
        }
        if (pp->vs_uni_words && pp->npipes == 1 && (int)i == pp->pipes[0].vs_const) {
            /* generator v2: the uniform words of the draw (binding contract U2..U9) go into the table the vertex ESL block loads (+0x20 of the record); launch 0 = the draws up to the first change, later launches are placed below */
            {
                uint32_t uw[AGX_BIND_UNI_WORDS];

                draw_uni(&g, 0, uw);
                if (pp->vs_d0_table) {
                    /* CAPIMPL: the ESL block loads U0..U31 from the D0 table (written with D0); the record keeps the pack's bytes */
                } else if (pp->vs_uni_words == AGX_PIPE_UNI_WORDS_XL) {      /* BINDLIM: U2..U31 */
                    if (agx_pipe_uni_table_xl(uw, g.sc->draws[0].vs_unix, tmp, it->length)) {
                        g_fail(&g, "the vs_const record of this pack has 0x%x bytes: the 32-word vertex window (BINDLIM) needs 0x98", it->length);
                        goto out;
                    }
                } else
                agx_pipe_uni_table(uw, pp->vs_uni_words, tmp, it->length);
            }
        }
        if (put(&g, g.it_role[i], g.it_off[i], tmp, g.it_len[i] ? g.it_len[i] : it->length, it->local))
            goto out;
        if (g.it_role[i] == R_VA0 && !strcmp(it->family, "va0"))
            for (j = 0; j < x->nva0; j++)
                if (x->va0[j].off >= it->length &&
                    put(&g, R_VA0, x->va0[j].off, x->va0[j].b, x->va0[j].len, "VA-0 entry of a later shader pair (D.24, UNPROVEN: past the captured table)"))
                    goto out;
    }
    /* the other packs' pipeline items (code, CF table) */
    for (uint32_t j = 1; j < g.npack; j++) {
        use_pack(&g, j);
        for (i = 0; i < g.pp->nitems; i++) {
            const agx_pp_item *it = &g.pp->items[i];

            if (g.esl[i] || g.it_role[i] < 0 || (int)i == g.pp->pipes[0].vs_const)
                continue;
            if (place_item(&g, i, tmp, 0x80000) || put(&g, g.it_role[i], g.it_off[i], tmp, it->length, it->local)) {
                use_pack(&g, 0);
                goto out;
            }
        }
        use_pack(&g, 0);
    }
    /* the later launches: vertex ESL block copy (its first pair at the launch's D0 cell, its table pair(s) at the launch's copy of the vs_const record), that record with the launch's table,
     * the cell (a copy of D0 +0xa0.. with the launch's vertex buffer VA), and the fragment ESL block copy; of the launch's own pack (r2_t_2pso_*: every launch of another pack has its blocks) */
    for (k = 1; k < g.nlaunch; k++) {
        const struct g1_launch *L = &g.launch[k];
        const agx_progpack *pk = g.pps[L->pack];
        int vsc = pk->pipes[0].vs_const, ev = pk->pipes[0].vs_esl, ef = pk->pipes[0].fs_esl;
        uint32_t saved, draw0 = 0;
        uint64_t vbva;
        uint8_t cell[AGX_PIPE_D0_TABLE_XL_LEN];
        const agx_g1_pool *dp = &img->pool[R_DESC];
        int vrc, bad = 0;

        draw0 = L->draw0;
        use_pack(&g, L->pack);
        if (L->frag_only) {                              /* only the fragment ESL block copy (its D5 slot and pixel table follow the launch) */
            g.ov_fs_item = ef;
            g.ov_slot = g.multitex ? k : 0u;
            g.ov_fs_rec = L->fs_rec_off;
            bad = place_fs_esl(&g, lmemo_on ? &lm[L->pack] : NULL, (uint32_t)ef, tmp) || put(&g, R_ESLF, L->fs_esl_off, tmp, pk->items[ef].length, "fragment ESL block of a later launch");
            g.ov_fs_item = -1;
            use_pack(&g, 0);
            if (bad)
                goto out;
            continue;
        }
        saved = g.it_off[vsc];
        vrc = g.it_role[vsc];
        /* the record */
        if (lmemo_on && lm[L->pack].vsc_ok && lm[L->pack].vsc_len == pk->items[vsc].length) {   /* PERF.md section 8: the same bytes as place_item for every launch of the pack */
            memcpy(tmp, lm[L->pack].vsc, lm[L->pack].vsc_len);
        } else {
            bad = place_item(&g, (uint32_t)vsc, tmp, 0x80000);
            if (!bad && lmemo_on && !lm[L->pack].vsc && (lm[L->pack].vsc = (uint8_t *)malloc(pk->items[vsc].length ? pk->items[vsc].length : 1)) != NULL) {
                memcpy(lm[L->pack].vsc, tmp, pk->items[vsc].length);
                lm[L->pack].vsc_len = pk->items[vsc].length;
                lm[L->pack].vsc_ok = 1;
            }
        }
        if (!bad && pk->vs_uni_words) {
            uint32_t uw[AGX_BIND_UNI_WORDS];

            draw_uni(&g, draw0, uw);
            if (pk->vs_d0_table)
                ;                                                     /* CAPIMPL: the launch's words are in its D0 cell */
            else if (pk->vs_uni_words == AGX_PIPE_UNI_WORDS_XL)            /* BINDLIM */
                bad = agx_pipe_uni_table_xl(uw, g.sc->draws[draw0].vs_unix, tmp, pk->items[vsc].length) ? g_fail(&g, "the vs_const record of a later launch is shorter than the 32-word window (BINDLIM)") : 0;
            else
            agx_pipe_uni_table(uw, pk->vs_uni_words, tmp, pk->items[vsc].length);
        }
        if (!bad)
            bad = put(&g, vrc, L->const_off, tmp, pk->items[vsc].length, "vertex uniform record of a later launch");
        /* the cell */
        if (!bad) {
            const uint32_t clen = pk->vs_d0_table ? AGX_PIPE_D0_TABLE_XL_LEN : 0x20u;

            memcpy(cell, dp->data + d0_off + 0xa0, 0x20);
            vbva = L->vb ? (g.xvb[L->vb - 1].inplace ? g.xvb[L->vb - 1].va : rva(&g, R_CONST) + g.xvb[L->vb - 1].off) : g.vb_inplace ? sc->draws[0].vb[0].gpu_va : rva(&g, R_CONST) + g.vb_off;
            for (uint32_t b = 0; b < 8; b++)
                cell[b] = (uint8_t)(vbva >> (8 * b));
            if (pk->vs_d0_table) {                                    /* CAPIMPL: entries 1..15 = this launch's U2..U31 (Apple's per-launch D0 record, g4_vtex_2pso 1c) */
                uint32_t uw[AGX_BIND_UNI_WORDS];

                draw_uni(&g, draw0, uw);
                agx_pipe_d0_table_xl(uw, g.sc->draws[draw0].vs_unix, cell + 8);
                if (pk->vs_tex)
                    vtex_table(cell, rva(&g, R_DESC) + d0_off, pk);      /* CAPIMPL2: the launch names the pass's vertex arrays in D0 */
            }
            bad = put(&g, R_DESC, L->cell_off, cell, clen, "vertex buffer cell of a later launch");
        }
        /* the vertex ESL block */
        if (!bad) {
            g.it_off[vsc] = L->const_off;
            g.ov_item = ev;
            g.ov_cell = L->cell_off;
            if (!lmemo_on || lm[L->pack].ev_state < 0)
                bad = place_item(&g, (uint32_t)ev, tmp, 0x80000);
            else if (!lmemo_ev_build(&g, &lm[L->pack], (uint32_t)ev, L->const_off, L->cell_off, tmp))
                bad = lmemo_ev_place(&g, &lm[L->pack], (uint32_t)ev, L->const_off, L->cell_off, tmp, 0x80000);
            g.ov_item = -1;
            g.it_off[vsc] = saved;
        }
        if (!bad)
            bad = put(&g, R_ESLV, L->vs_esl_off, tmp, pk->items[ev].length, "vertex ESL block of a later launch");
        if (!bad && ef >= 0) {
            g.ov_fs_item = ef;
            g.ov_slot = g.multitex ? k : 0u;
            g.ov_fs_rec = L->fs_rec_off;
            bad = place_fs_esl(&g, lmemo_on ? &lm[L->pack] : NULL, (uint32_t)ef, tmp) || put(&g, R_ESLF, L->fs_esl_off, tmp, pk->items[ef].length, "fragment ESL block of a later launch");
            g.ov_fs_item = -1;
        }
        use_pack(&g, 0);
        if (bad)
            goto out;
    }
    for (i = 0; i < sc->ndraws; i++)
        for (k = 0; k < AGX_BIND_CBV_SLOTS; k++)
            if (g.draw_rc[i][k] != 0xffffffffu) {
                uint8_t rb[64];

                for (uint32_t b = 0; b < sc->draws[i].rc_n[k]; b++)
                    for (uint32_t y = 0; y < 4; y++)
                        rb[4 * b + y] = (uint8_t)(sc->draws[i].rc_w[k][b] >> (8 * y));
                if (put(&g, R_CONST, g.draw_rc[i][k], rb, 4u * sc->draws[i].rc_n[k], "root constants"))
                    goto out;
            }
    if (g.nxvb)
        for (k = 0; k < g.nxvb; k++)
            if (g.xvb[k].size && !g.xvb[k].inplace && put(&g, R_CONST, g.xvb[k].off, g.xvb[k].data, g.xvb[k].size, "buffer vertex (another draw's)"))
                goto out;
    if ((agx_gg_bits() & AGX_GG_PIXTAB) && !pp->fs_uni_words && g.nlaunch > 1) {
        /* PIXTAB (PIPESWITCH2): launch 0's pack has no pixel table, a later launch's does: write the pass's record from the launch that owns it and the records of the launches with words of their own
         * (the same words and overrides the normal path writes for launch 0 / a later launch) */
        for (k = 1; k < g.nlaunch; k++) {
            const agx_progpack *pk = g.pps[g.launch[k].pack];
            uint32_t at = 0, off = 0;
            uint8_t rec[AGX_PIPE_FS_ETAB_LEN];
            uint32_t fw[AGX_BIND_PS_UNI_WORDS];

            if (!pk->fs_uni_words)
                continue;
            if (k == g.fs_tab_owner) { at = g.launch[k].draw0; off = g.fs_rec0; }
            else if (g.launch[k].fs_rec_off) { at = g.launch[k].draw0; off = g.launch[k].fs_rec_off; }
            else
                continue;
            fs_uni_at(&g, at, fw);
            agx_pipe_fs_table(fw, rec, sizeof rec);
            agx_pipe_fs_table_ovr(pk->fs_uni_ovr, pk->fs_uni_ovr_n, rec, sizeof rec);
            if (pk->fs_xl)
                fs_xl_table(&g, at, fw, rec);
            if (put(&g, R_ETAB, off, rec, sizeof rec, k == g.fs_tab_owner ? "pixel uniform table" : "pixel uniform table of a launch"))
                goto out;
        }
    }
    if (pp->fs_uni_words) {
        /* generator v2, PS CBV: the table the pixel ESL block loads (pair r14 -> record + 0x20, rld n=4 -> U4..U7) is a fresh ETAB record; launch 0 and every launch with the same words share
         * the pass's record, a launch whose words differ has a record and a fragment ESL block copy of its own (CAPTURE-G-GEN item 3: g_e_fsbuf_offs) */
        uint8_t rec[AGX_PIPE_FS_ETAB_LEN];

        {
            uint32_t fw[AGX_BIND_PS_UNI_WORDS];

            fs_uni_at(&g, 0, fw);
            agx_pipe_fs_table(fw, rec, sizeof rec);
            agx_pipe_fs_table_ovr(pp->fs_uni_ovr, pp->fs_uni_ovr_n, rec, sizeof rec);     /* P9HANG round 4: the shader override's uniform words */
            if (pp->fs_xl)
                fs_xl_table(&g, 0, fw, rec);
        }
        if (put(&g, R_ETAB, g.fs_rec0, rec, sizeof rec, "pixel uniform table"))
            goto out;
        for (k = 1; k < g.nlaunch; k++)
            if (g.launch[k].fs_rec_off) {
                uint32_t fw[AGX_BIND_PS_UNI_WORDS];

                fs_uni_at(&g, g.launch[k].draw0, fw);
                agx_pipe_fs_table(fw, rec, sizeof rec);
                agx_pipe_fs_table_ovr(g.pps[g.launch[k].pack]->fs_uni_ovr, g.pps[g.launch[k].pack]->fs_uni_ovr_n, rec, sizeof rec);
                if (g.pps[g.launch[k].pack]->fs_xl)
                    fs_xl_table(&g, g.launch[k].draw0, fw, rec);
                if (put(&g, R_ETAB, g.launch[k].fs_rec_off, rec, sizeof rec, "pixel uniform table of a launch"))
                    goto out;
            }
        if (pp->fs_const_words) {
            uint8_t cb[256];

            for (k = 0; k < pp->fs_const_words; k++)
                for (uint32_t y = 0; y < 4; y++)
                    cb[4 * k + y] = (uint8_t)(pp->fs_const_data[k] >> (8 * y));
            if (put(&g, R_CONST, g.fs_cd_off, cb, 4u * pp->fs_const_words, "pixel constant data"))
                goto out;
        }
    }
    /* the placed ESL blocks: same call (their sites are resolved with the ESL placement above) */
    /* buffers (py :_regions / :_vertex_data): vertex data at the start of the constants heap, the index buffer behind it, each rounded up to 0x100 */
    if (g.vsize && !g.vb_inplace && put(&g, R_CONST, g.vb_off, g.vdata, g.vsize, "buffer vertex"))
        goto out;
    for (k = 0; k < g.nxib; k++)
        if (!g.xib[k].inplace && put(&g, R_CONST, g.xib[k].off, g.xib[k].data, g.xib[k].size, "buffer index"))
            goto out;
    for (k = 0; k < g.ntex; k++)
        if (g.tex[k].mem && put(&g, R_CONST, g.tex[k].off, g.tex[k].mem, (size_t)g.tex[k].data + g.tex[k].tag, "texture memory"))
            goto out;
    for (k = 0; k < g.ngt; k++)
        if (g.gt[k].mem && put(&g, R_CONST, g.gt[k].off, g.gt[k].mem, (size_t)g.gt[k].data + g.gt[k].tag, "texture memory (general path)"))
            goto out;

    /* ---- the container's segments: kind, mapped size (py pack.make_container) ---- */
    for (i = 0; i < sizeof role_order; i++) {
        int r = role_order[i];
        agx_g1_pool *p = &img->pool[r];
        uint32_t lo, hi;

        if (!p->present)
            continue;
        img->nseg++;
        if ((is_rt_role(r) && !((r == R_RT0 || (r >= R_RT1 && r <= R_RT7)) && g.ms && !g.res_j[r == R_RT0 ? 0 : r - R_RT1 + 1])) || r == R_RTD) {   /* GG3M: the spare 1x allocation of a store-only MSAA pass is the generator's own */
            p->kind = AGX_RPL_SEG_RT;
            p->mapped = p->size;
            continue;
        }
        if (!p->written) {
            p->kind = AGX_RPL_SEG_ZERO;
            p->mapped = p->size;
            continue;
        }
        lo = p->lo & ~15u;
        hi = (p->hi + 15) & ~15u;
        {
            int heap = r == R_USC || r == R_PIPE, nz = 0;

            if (r == R_USC)
                lo = 0;
            p->mapped = (heap || p->size <= 0x10000) ? p->size : (up32(hi, 0x4000) > 0x10000 ? up32(hi, 0x4000) : 0x10000);
            for (uint32_t b = lo; b < hi && !nz; b++)
                nz = p->data[b] != 0;
            p->kind = (!nz && !heap) ? AGX_RPL_SEG_ZERO : heap ? AGX_RPL_SEG_HEAP : AGX_RPL_SEG_DATA;
        }
    }
    img->stream_pool = R_STREAM;
    img->state_pool = R_STATE;
    img->shaders_pool = R_USC;
    rc = 1;
out:
    for (i = 0; i < G1_MAX_PACKS; i++)
        lmemo_free(&lm[i]);
    if (g.ar) {                            /* PERF.md section 8 GenArena: the buffers stay with the arena */
        if (x && x->st.buf) {
            free(g.ar->st);
            g.ar->st = x->st.buf;
            g.ar->st_cap = x->st.cap;
        }
        free(x);
    } else {
        if (x)
            free(x->st.buf);
        free(x);
        free(tmp);
        free(g.launch);
        free(g.draw_launch);
        free(g.draw_vb);
        free(g.draw_rc);
        free(g.draw_tex);
    }
    free(g.draw_sce);
    free(g.draw_dbe);
    free(g.vdata);
    for (i = 0; i < g.nxib; i++)
        free(g.xib[i].data);
    free(g.xib);
    free(g.draw_ib);
    for (i = 0; i < g.nxvb; i++)
        free(g.xvb[i].data);
    for (i = 0; i < G1_MAX_PACKS; i++)
        free(g.pctx[i]);
    for (i = 0; i < G1_MAX_TEXS; i++)
        free(g.tex[i].mem);
    for (i = 0; i < G1_MAX_TEXS; i++)
        free(g.gt[i].mem);
    for (i = 0; i < R_COUNT; i++)
        if (!ar_owns_wmap(&g, i))
            free(g.wmap[i]);
    if (!rc) {
        agx_g1_image_free(img);
        return fail_code;
    }
    return 0;
}

int agx_g1_build(const agx_progpack *pp, const agx_scene *sc, const agx_gen1_config *cfg, void *rd_user, int (*rd)(void *u, uint64_t va, size_t len, void *out), agx_g1_image *img, char *why, size_t whycap)
{
    return agx_g1_build_multi(&pp, 1, NULL, sc, cfg, rd_user, rd, img, why, whycap);
}

void agx_g1_image_free(agx_g1_image *img)
{
    agx_g1_arena *ar = img->arena;

    for (uint32_t i = 0; i < AGX_G1_NROLE; i++) {
        agx_g1_pool *p = &img->pool[i];

        if (ar && p->data && p->data == ar->pool[i].data) {   /* PERF.md section 8 GenArena: back to the arena, zero again over what the pass wrote (data and write map: put() writes both over [lo, hi)) */
            if (p->written && p->hi > p->lo) {
                memset(ar->pool[i].data + p->lo, 0, p->hi - p->lo);
                memset(ar->pool[i].wmap + p->lo, 0, p->hi - p->lo);
            }
            ar->pool[i].lent = 0;
        } else {
            free(p->data);
        }
        p->data = NULL;
    }
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* the generator object: packs by shader keys, memory through the kmt                                                                                  */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

struct pack_entry { uint64_t vs, ps; agx_progpack pp; int used; int tex; uint64_t last_use; };   /* tex: the pack's class, bit 0 textured, bit 1 depth32 target (pack_class); last_use: LRU tick */

#define AGX_GEN1_ZERO_KEEP 4u              /* GENGAP item 3: zero buffers kept per generator */
#define AGX_GEN1_ZERO_MIN  0x10000u        /* the first one's size */
#define AGX_GEN1_ZERO_MAX  0x4000000u      /* 64 MB: a draw that needs more is refused (the 187 refusal, with the size) */

struct agx_gen1 {
    agx_lock packlock;                 /* the pack table: pipelines of several threads register packs while a pass is built */
    agx_kmt *kmt;
    agx_gen1_config cfg;
    struct pack_entry **pack;          /* D.17: npack entries (each allocated once, reused when unused), grown up to AGX_GEN1_PACK_LIMIT */
    uint32_t npack, packcap, evictions;
    uint64_t use_tick;
    agx_kmt_alloc *buf;                /* CPU-visible allocations the generator can read, grown on demand up to AGX_GEN_MAX_BUFS */
    uint32_t nbuf, bufcap;
    agx_kmt_alloc zero[AGX_GEN1_ZERO_KEEP];   /* GENGAP item 3: the zero buffers for unbound vertex slots, the last one the biggest; the older ones stay mapped (a pass in flight may read them) */
    uint32_t nzero;
    int placed;
    agx_gen_result last;
    char reason[640];
    int fail_draw, fail_kind;          /* GG3L: agx_gen1_fail_draw */
    agx_pipe_lookup_fn lookup;
    void *lookup_user;
    int va_rotate;                     /* TLB.md (a) */
    uint32_t draw_first, draw_count;   /* INTEGRATION.md 028 (AGXUMD_DRAW_FIRST / AGXUMD_DRAW_COUNT): only draws [first, first + count) of a pass are generated (count 0 = to the end); 0 / 0 = all */
    void (*log)(void *user, const char *line);
    void *log_user;
    struct { uint64_t sig; uint64_t base; } rot[AGX_GEN1_ROT_SLOTS];
    uint32_t rot_n;                    /* slots handed out so far (the slot of a new layout is rot_n % AGX_GEN1_ROT_SLOTS) */
    int arena_on;                      /* PERF.md section 8: GenArena bit 0 */
    int code_same;                     /* PERF.md section 8: CodeSame bit 0 */
    agx_g1_arena *arena;               /* the per-pass buffers kept between passes (made at the first pass) */
    agx_scene *scene;                  /* the scene of the last pass, kept for the next (agx_scene_build writes every part it uses: malloc semantics) */
    void (*pre_place)(void *user);     /* PERF.md section 13 (UMD Busy bit 1): called once per pass right before the pools are placed; it must leave the generator unplaced */
    void *pre_place_user;
    /* CHAINBLOB: the rotating pool sets.  placed / last above are the set cur_set; the other sets' are in hold[] and swapped in when a pass takes that set (g1_enter_set) */
    int sets_on;
    uint32_t want_set, cur_set;
    agx_gen1_set_hooks sh;
    uint32_t shmask;                   /* segments of last that are the shared VA0 pool (never released per pass) */
    struct g1_hold { agx_gen_result last; int placed; uint32_t shmask; } hold[AGX_GEN1_NSETS];
    struct g1_shared { agx_kmt_alloc a; uint64_t va, mapped; uint32_t nd; int live; } sh0[2];   /* VA0, USC_HEAP: the pools every set shares */
    agx_gen1_set_stats sst;
    int set_load;                      /* DWMCHAIN: ChainLoad, see agx_gen1_set_load_sets */
    uint32_t nosets_why;               /* DWMCHAIN: the reason class of the last set refusal built (0 other, 1 Load, 2 region, 3 hibase, 4 range, 5 usc), read by the pass that counts it */
};

void agx_gen1_set_draw_window(agx_gen1 *g, uint32_t first, uint32_t count)
{
    if (g) {
        g->draw_first = first;
        g->draw_count = count;
    }
}

void agx_gen1_set_arena(agx_gen1 *g, int on)
{
    if (g)
        g->arena_on = on != 0;
}

void agx_gen1_set_code_same(agx_gen1 *g, int on)
{
    if (g)
        g->code_same = on != 0;
}

void agx_gen1_set_pre_place(agx_gen1 *g, void (*fn)(void *user), void *user)
{
    if (g) {
        g->pre_place = fn;
        g->pre_place_user = user;
    }
}

static void g1_shared_idle(agx_gen1 *g);

/* CHAINBLOB: the segments of a pass, without the shared VA0 pool */
static void g1_free_segs(agx_gen1 *g, agx_gen_result *last, uint32_t shmask)
{
    for (uint32_t i = 0; i < last->nseg; i++)
        if (last->seg[i].alloc.handle && !(i < 32 && (shmask >> i & 1u)))
            (void)agx_kmt_free_keep(g->kmt, &last->seg[i].alloc);
}

/* CHAINBLOB: make `set` the one placed / last describe (the previous set's bookkeeping goes to hold[]) */
static void g1_enter_set(agx_gen1 *g, uint32_t set)
{
    if (set >= AGX_GEN1_NSETS || set == g->cur_set)
        return;
    g->hold[g->cur_set].last = g->last;
    g->hold[g->cur_set].placed = g->placed;
    g->hold[g->cur_set].shmask = g->shmask;
    g->last = g->hold[set].last;
    g->placed = g->hold[set].placed;
    g->shmask = g->hold[set].shmask;
    memset(&g->hold[set], 0, sizeof g->hold[set]);
    g->cur_set = set;
}

void agx_gen1_set_sets(agx_gen1 *g, int on, const agx_gen1_set_hooks *h)
{
    if (!g)
        return;
    g->sets_on = on != 0 && !g->va_rotate;
    if (h)
        g->sh = *h;
}

int agx_gen1_sets_on(const agx_gen1 *g) { return g && g->sets_on; }

void agx_gen1_set_load_sets(agx_gen1 *g, int on)
{
    if (g)
        g->set_load = on != 0;
}

void agx_gen1_use_set(agx_gen1 *g, uint32_t set)
{
    if (g)
        g->want_set = set < AGX_GEN1_NSETS ? set : 0u;
}

int agx_gen1_set_is_placed(const agx_gen1 *g, uint32_t set)
{
    if (!g || set >= AGX_GEN1_NSETS)
        return 0;
    return set == g->cur_set ? g->placed : g->hold[set].placed;
}

void agx_gen1_release_set(agx_gen1 *g, uint32_t set)
{
    if (!g || set >= AGX_GEN1_NSETS)
        return;
    if (set == g->cur_set) {
        if (!g->placed)
            return;
        g1_free_segs(g, &g->last, g->shmask);
        g->placed = 0;
        g1_shared_idle(g);
        return;
    }
    if (!g->hold[set].placed)
        return;
    g1_free_segs(g, &g->hold[set].last, g->hold[set].shmask);
    g->hold[set].placed = 0;
    g1_shared_idle(g);
}

void agx_gen1_set_stats_get(const agx_gen1 *g, agx_gen1_set_stats *out)
{
    if (out) {
        if (g)
            *out = g->sst;
        else
            memset(out, 0, sizeof *out);
    }
}

void agx_gen1_set_va_rotate(agx_gen1 *g, int on)
{
    if (g)
        g->va_rotate = on != 0;
}

void agx_gen1_set_log(agx_gen1 *g, void (*fn)(void *user, const char *line), void *user)
{
    if (g) {
        g->log = fn;
        g->log_user = user;
    }
}

static void g1_log(const agx_gen1 *g, const char *fmt, ...)
{
    char buf[300];
    va_list ap;

    if (!g->log)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g->log(g->log_user, buf);
}

/* QALABELS (LOGREG only, no behaviour change): which pool, VA, size and call made a pass fail at kmt_fail */
static void g1_kmt_fail_log(const agx_gen1 *g, unsigned role, uint64_t va, uint64_t size, const char *call, int rc)
{
    if (agx_gg_bits() & AGX_GG_LOGREG)
        g1_log(g, "gen1: kmt_fail pool role %u va 0x%llx size 0x%llx: %s failed rc %d", role, (unsigned long long)va, (unsigned long long)size, call, rc);
}

/* TLB.md (a): the signature of the pools behind the render targets (presence, size, offset from the first of them) of a built image, and where they start; 0 for none */
static uint64_t rot_sig(const agx_g1_image *img, uint64_t *start, uint64_t *span)
{
    uint64_t h = 0xcbf29ce484222325ull, first = 0, end = 0;
    int seen = 0;

    for (uint32_t i = 0; i < sizeof role_order; i++) {
        const int r = role_order[i];
        const agx_g1_pool *pl = &img->pool[r];
        uint64_t w[3];

        if (r < R_PIPE || is_rt_role(r) || !pl->present)
            continue;
        if (!seen) {
            first = pl->va;
            seen = 1;
        }
        w[0] = (uint64_t)r;
        w[1] = pl->size;
        w[2] = pl->va - first;
        for (uint32_t k = 0; k < 3; k++)
            for (uint32_t b = 0; b < 8; b++) {
                h ^= (w[k] >> (8 * b)) & 0xff;
                h *= 0x100000001b3ull;
            }
        if (pl->va + pl->size > end)
            end = pl->va + pl->size;
    }
    *start = first;
    *span = seen ? end - first : 0;
    return seen ? h : 0;
}

/* the slot base for this layout signature: the slot it had, else the next slot (rotating) */
static uint64_t rot_base(agx_gen1 *g, uint64_t sig)
{
    uint32_t i, n = g->rot_n < AGX_GEN1_ROT_SLOTS ? g->rot_n : AGX_GEN1_ROT_SLOTS, s;

    for (i = 0; i < n; i++)
        if (g->rot[i].sig == sig)
            return g->rot[i].base;
    s = g->rot_n % AGX_GEN1_ROT_SLOTS;
    g->rot[s].sig = sig;
    g->rot[s].base = AGX_GEN1_ROT_BASE + (uint64_t)s * AGX_GEN1_ROT_STRIDE;
    g->rot_n++;
    return g->rot[s].base;
}

/* MSLOOP4B: the lowest 64 KB-aligned base in [AGX_GEN1_RT_VA + 64 MiB, the swapchain window - 32 MiB) whose `span` bytes (plus one page) meet no live application allocation: well clear of the layout's pools
 * and of the top of the window POOLFIX's pool_free_base takes from; 0 = none */
static uint64_t spare_free_base(agx_kmt *k, uint64_t span)
{
    const uint64_t need = span + AGX_VIDMM_PAGE, hi = AGX_GEN1_SWAP_VA_BASE - 0x2000000ull;

    for (uint64_t c = AGX_GEN1_RT_VA + 0x4000000ull; c + need <= hi; c += AGX_VIDMM_PAGE)
        if (!agx_kmt_va_resource(k, c, need))
            return c;
    return 0;
}

/* MSLOOP4B (MS4SPARE): the generator's own spare 1x allocation of a store-only MSAA pass (R_RT0, not the application's resolve target) when its layout VA meets a live application allocation
 * (test_sample_shading: the 4x pass of a UAV draw wants AGX_GEN1_RT_VA, which the 1x backbuffer holds), else 0 */
static int spare_on_resource(agx_kmt *k, const agx_g1_image *img)
{
    const agx_g1_pool *pl = &img->pool[R_RT0];

    if (!pl->present || pl->kind == AGX_RPL_SEG_RT)
        return 0;
    return agx_kmt_va_resource(k, pl->va, pl->mapped ? pl->mapped : pl->size) != 0;
}

/* POOLFIX.md: the first UMD-internal pool of a built image whose mapping meets a live application allocation (agx_kmt_va_resource), as its role, or -1.  The targets (RT0..RT7, depth) are the
 * application's own memory and are not tested.  113: a pass whose target sits in the swapchain window keeps the layout's chain behind AGX_GEN1_RT_VA + its size, which is inside the live target
 * another pass holds at AGX_GEN1_RT_VA (dwm's 3456x2234 at 0x10000080000: PIPE_HEAP .. DEPTHBIAS at 0x10000110000 ..). */
static int pool_on_resource(agx_kmt *k, const agx_g1_image *img)
{
    for (uint32_t i = 0; i < sizeof role_order; i++) {
        const int r = role_order[i];
        const agx_g1_pool *pl = &img->pool[r];

        if (!pl->present || is_rt_role(r) || r == R_RTD)
            continue;
        if (agx_kmt_va_resource(k, pl->va, pl->mapped ? pl->mapped : pl->size))
            return r;
    }
    return -1;
}

/* POOLFIX.md: the VA range the pools behind the targets take (PIPE_HEAP onward, plus the grown CONST / ETAB / USC that go behind everything): [*start, *end), the end widened to 64 KB pages; 0 for none */
static int behind_range(const agx_g1_image *img, uint64_t *start, uint64_t *end)
{
    uint64_t s0 = 0, e0 = 0;
    int seen = 0;

    for (uint32_t i = 0; i < sizeof role_order; i++) {
        const int r = role_order[i];
        const agx_g1_pool *pl = &img->pool[r];

        if (r < R_PIPE || is_rt_role(r) || !pl->present)
            continue;
        s0 = pl->va;
        seen = 1;
        break;
    }
    if (!seen)
        return 0;
    for (uint32_t i = 0; i < sizeof role_order; i++) {
        const int r = role_order[i];
        const agx_g1_pool *pl = &img->pool[r];
        uint64_t b, e;

        if (!pl->present || is_rt_role(r) || r == R_RTD || pl->va < s0)
            continue;
        /* F6FIX.md: the pool's whole VA range (size), not only its mapped part: the 64 KB rule of the layout tests [va, va + size) against the targets (DEPTHBIAS maps 0x10000 of 0xc0000,
         * SCISSOR 0x8000 of 0x100000), and a base chosen from the mapped end let DEPTHBIAS reach into the swapchain window (f6_blur_chain: a 448x320 target at SWAP_BASE + 0x70000 refused) */
        agx_vidmm_range(pl->va, pl->mapped > pl->size ? pl->mapped : pl->size, &b, &e);
        if (e > e0)
            e0 = e;
    }
    *start = s0;
    *end = e0;
    return 1;
}

/* POOLFIX.md: where the pools behind the targets go when their layout VAs meet a live resource: the highest 64 KB-aligned base in [lo, AGX_GEN1_SWAP_VA_BASE) whose range of `span` bytes (plus one
 * page: next_va may round a pool start up by a page at another base) meets no live application allocation.  Below the swapchain window (whose slots the DDI hands to resources), inside the KMD's
 * 2^40 reservation.  Deterministic for the same resources and span, so the same layout gets the same VAs pass after pass (the keep cache takes its parked pools back by exact VA).  0 = none free. */
static int poolfit_parts(void)   /* POOLFIT proof knob PoolFitParts (default 5, see agxumd_kmt_win.c pf_part); read once */
{
    static int v = -1;

    if (v < 0)
        v = agx_kmt_knob("AGXUMD_POOLFIT_PARTS", "PoolFitParts", 5);
    return v;
}

static uint64_t pool_free_base(agx_kmt *k, uint64_t lo, uint64_t span)
{
    const uint64_t need = span + AGX_VIDMM_PAGE;
    uint64_t c;

    if (need > AGX_GEN1_SWAP_VA_BASE - lo)
        return 0;
    c = (AGX_GEN1_SWAP_VA_BASE - need) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
    for (; c >= lo; c -= AGX_VIDMM_PAGE) {
        if (!agx_kmt_va_resource(k, c, need))
            return c;
        if (c - lo < AGX_VIDMM_PAGE)
            break;
    }
    return 0;
}

static int g1_refuse(agx_gen1 *g, int code, const char *text)
{
    snprintf(g->reason, sizeof g->reason, "%s", text);
    return code;
}

agx_gen1 *agx_gen1_create(agx_kmt *kmt, const agx_gen1_config *cfg, int *err)
{
    agx_gen1 *g;
    int dummy;

    if (!err)
        err = &dummy;
    *err = AGX_GEN_E_ARG;
    if (!kmt)
        return NULL;
    g = (agx_gen1 *)calloc(1, sizeof *g);
    if (!g) {
        *err = AGX_GEN_E_NOMEM;
        return NULL;
    }
    g->kmt = kmt;
    g->fail_draw = -1;
    g->va_rotate = agx_kmt_knob("AGXUMD_CODEVA_ROTATE", "CodeVaRotate", 0) != 0; /* TLB.md (a) */
    g->draw_first = (uint32_t)agx_kmt_knob("AGXUMD_DRAW_FIRST", "DrawFirst", 0);
    g->draw_count = (uint32_t)agx_kmt_knob("AGXUMD_DRAW_COUNT", "DrawCount", 0);
    g->arena_on = agx_kmt_knob("AGXUMD_GENARENA", "GenArena", AGXUMD_DEF_GENARENA) & 1;    /* PERF.md section 8 */
    g->code_same = agx_kmt_knob("AGXUMD_CODESAME", "CodeSame", AGXUMD_DEF_CODESAME) & 1;
    AGX_LOCK_INIT(&g->packlock);
    if (cfg)
        g->cfg = *cfg;
    *err = AGX_GEN_OK;
    return g;
}

void agx_gen1_release(agx_gen1 *g)
{
    if (g && g->sets_on)   /* CHAINBLOB: every placed set (the caller knows the GPU is done with all of them) */
        for (uint32_t s = 0; s < AGX_GEN1_NSETS; s++)
            if (s != g->cur_set)
                agx_gen1_release_set(g, s);
    if (!g || !g->placed)
        return;
    const uint64_t pf0 = AGX_LAT3_ON() ? agx_query_now_ticks() : 0;   /* PERF8 LAT3 */

    g1_free_segs(g, &g->last, g->shmask);
    g->placed = 0;
    g1_shared_idle(g);
    if (pf0)
        g_agx_lat3.pl_free += agx_query_now_ticks() - pf0;
}

void agx_gen1_destroy(agx_gen1 *g)
{
    if (!g)
        return;
    agx_gen1_release(g);
    for (uint32_t i = 0; i < 2; i++)
        if (g->sh0[i].live)
            (void)agx_kmt_free(g->kmt, &g->sh0[i].a);
    for (uint32_t i = 0; i < g->nzero; i++)
        (void)agx_kmt_free(g->kmt, &g->zero[i]);
    for (uint32_t i = 0; i < g->npack; i++) {
        if (g->pack[i]->used)
            agx_pp_close(&g->pack[i]->pp);
        free(g->pack[i]);
    }
    free(g->pack);
    free(g->buf);
    AGX_LOCK_FREE(&g->packlock);
    agx_g1_arena_destroy(g->arena);
    free(g->scene);
    free(g);
}

const char *agx_gen1_reason(const agx_gen1 *g) { return g ? g->reason : ""; }

int agx_gen1_fail_draw(const agx_gen1 *g, int *kind)
{
    if (kind)
        *kind = g ? g->fail_kind : AGX_G1F_PASS;
    return g ? g->fail_draw : -1;
}
const agx_gen_result *agx_gen1_last(const agx_gen1 *g) { return g ? &g->last : NULL; }
const agx_scene *agx_gen1_last_scene(const agx_gen1 *g) { return g ? g->scene : NULL; }   /* DWMHANG.md Q4: read only, for the per-pass log record */
int agx_gen1_placed(const agx_gen1 *g) { return g && g->placed; }

void agx_gen1_set_pso_lookup(agx_gen1 *g, agx_pipe_lookup_fn fn, void *user)
{
    if (g) {
        g->lookup = fn;
        g->lookup_user = user;
    }
}

/* the class of a pack image's key text, read before the pack is opened (the duplicate check of add_pack_locked): bit 0 = textured, bit 1 = a depth32 target (agx-depth: a pair may be
 * registered once per class, the pass picks the pack of its own) */
static int key_text_has(const uint8_t *b, size_t len, const char *t)
{
    uint32_t ko, kl;
    size_t i, tl = strlen(t);

    if (len < 0x30)
        return 0;
    ko = (uint32_t)b[0x20] | (uint32_t)b[0x21] << 8 | (uint32_t)b[0x22] << 16 | (uint32_t)b[0x23] << 24;
    kl = (uint32_t)b[0x24] | (uint32_t)b[0x25] << 8 | (uint32_t)b[0x26] << 16 | (uint32_t)b[0x27] << 24;
    if ((uint64_t)ko + kl > len)
        return 0;
    for (i = 0; i + tl <= kl; i++)
        if (memcmp(b + ko + i, t, tl) == 0)
            return 1;
    return 0;
}

static int pack_is_textured(const void *pack, size_t len)
{
    return key_text_has((const uint8_t *)pack, len, "\"texture\":true") | (key_text_has((const uint8_t *)pack, len, "\"depth\":{") ? 2 : 0) | (key_text_has((const uint8_t *)pack, len, "\"indexed\":true") ? 4 : 0) | (key_text_has((const uint8_t *)pack, len, "\"load\":\"load\"") ? 8 : 0) | (key_text_has((const uint8_t *)pack, len, "\"targets\":[]") ? 16 : 0) | (key_text_has((const uint8_t *)pack, len, "\"samples\":2") ? 32 : key_text_has((const uint8_t *)pack, len, "\"samples\":4") ? 64 : key_text_has((const uint8_t *)pack, len, "\"samples\":8") ? 128 : 0) |
           (key_text_has((const uint8_t *)pack, len, "\"load\":\"load\"") && key_text_has((const uint8_t *)pack, len, "\"store\":\"resolve\"") && key_text_has((const uint8_t *)pack, len, "\"samples\":4") ? 256 : 0) |
           (key_text_has((const uint8_t *)pack, len, "\"ntargets\":2") ? 512 : 0) | (key_text_has((const uint8_t *)pack, len, "\"view\":\"slice\"") ? 1024 : key_text_has((const uint8_t *)pack, len, "\"view\":\"3d\"") ? 2048 : 0) |
           (key_text_has((const uint8_t *)pack, len, "\"noatt\":true") ? 4096 : 0) | (key_text_has((const uint8_t *)pack, len, "\"x3st\":true") ? 16384 : 0);   /* MSAA6 B1: the 4x 3-target store-only template (x3st, class bit 16384)   PACKS: the 2-target / slice / 3-D Load packs */   /* CAPIMPL4: the no-attachment template, as pack_view_class_pp (without it its derivation found no entry: "pack lost") */   /* G3FB I3: the Load / Resolve pair of a multisample pass */
}

/* the classes a Load template (class 8) may be registered under: 9 (textured Load, D.24) and, with AGX_GG_GENGAP, 10 / 11 (depth + Load, textured depth + Load: GENGAP.md item 1; the depth words are the
 * generator's, the pass programs are the colour Load pair: G3DEC 8, hardware fact) */
static int gengap_cls_ok(int cls, int tpl)
{
    if (tpl == 1 && cls == 3 && (agx_gg_bits() & AGX_GG_TEXDEPTH3))   /* BBDSV TEXDEPTH3: the textured template as the textured + depth Clear class (GENGAP item 1: the depth words are the generator's) */
        return 1;
    if (tpl != 8)
        return 0;
    return cls == 9 || ((cls == 10 || cls == 11));
}

/* PACKS G3 / R3: the class bits of the capture-derived Load packs (tools/agxpacks/make-view-pack.py key fields): 512 two targets, 1024 one slice of an array, 2048 one plane of a 3-D texture */
static int pack_view_class_pp(const agx_progpack *pp)
{
    return (key_has(pp, "\"ntargets\":2") ? 512 : 0) | (key_has(pp, "\"view\":\"slice\"") ? 1024 : key_has(pp, "\"view\":\"3d\"") ? 2048 : 0) | (key_has(pp, "\"noatt\":true") ? 4096 : 0) | (key_has(pp, "\"x3st\":true") ? 16384 : 0);   /* CAPIMPL3 P2: the no-attachment template (g4_psuav_noatt); MSAA6 B1: the x3st template */
}

static int pack_ms_class_pp(const agx_progpack *pp)
{
    const int c = key_has(pp, "\"samples\":2") ? 32 : key_has(pp, "\"samples\":4") ? 64 : key_has(pp, "\"samples\":8") ? 128 : 0;

    /* G3FB I3: the Load pass of a multisample surface has two program pairs (Load / Store: the specialised end-of-tile program, Load / Resolve: the uber one): class bit 256 = the resolve pair */
    return c && key_has(pp, "\"load\":\"load\"") && key_has(pp, "\"store\":\"resolve\"") ? c | 256 : c;
}

/* a free registry entry: an unused one, else a new one (the table grows), else at AGX_GEN1_PACK_LIMIT the least recently used one is evicted (D.17) */
static struct pack_entry *pack_slot_locked(agx_gen1 *g)
{
    struct pack_entry *e, *lru = NULL;
    uint32_t i;

    for (i = 0; i < g->npack; i++)
        if (!g->pack[i]->used)
            return g->pack[i];
    if (g->npack < AGX_GEN1_PACK_LIMIT) {
        if (g->npack == g->packcap) {
            uint32_t ncap = g->packcap ? g->packcap * 2 : 64;
            struct pack_entry **n = (struct pack_entry **)realloc(g->pack, (size_t)ncap * sizeof *n);

            if (!n)
                return NULL;
            g->pack = n;
            g->packcap = ncap;
        }
        e = (struct pack_entry *)calloc(1, sizeof *e);
        if (!e)
            return NULL;
        g->pack[g->npack++] = e;
        return e;
    }
    for (i = 0; i < g->npack; i++)
        if (!lru || g->pack[i]->last_use < lru->last_use)
            lru = g->pack[i];
    agx_pp_close(&lru->pp);
    lru->used = 0;
    g->evictions++;
    return lru;
}

static struct pack_entry *pack_find_locked(const agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, int tex)
{
    for (uint32_t i = 0; i < g->npack; i++)
        if (g->pack[i]->used && g->pack[i]->vs == vs_key && g->pack[i]->ps == ps_key && (tex < 0 || g->pack[i]->tex == tex))
            return g->pack[i];
    return NULL;
}

static int add_pack_locked(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, const void *vs_record, size_t vs_len, const void *fs_record, size_t fs_len, int cls)
{
    struct pack_entry *pe;
    char why[300];

    if (!g || !pack || !len)
        return AGX_GEN_E_ARG;
    pe = pack_find_locked(g, vs_key, ps_key, cls >= 0 ? cls : pack_is_textured(pack, len));
    if (pe) {
        agx_pp_close(&pe->pp);
        pe->used = 0;
    } else {
        pe = pack_slot_locked(g);
    }
    if (!pe)
        return g1_refuse(g, AGX_GEN_E_NOMEM, "out of memory for the program pack registry");
    if (agx_pp_open(&pe->pp, pack, len, why, sizeof why) != 0) {
        snprintf(g->reason, sizeof g->reason, "program pack refused: %s", why);
        return AGX_GEN_E_ARG;
    }
    if (vs_record || fs_record) {
        agx_progpack *pp = &pe->pp;
        const agx_pp_pipe *pl = pp->npipes == 1 ? &pp->pipes[0] : NULL;
        int32_t vi = pl ? pl->vs_code : -1, fi = pl ? pl->fs_code : -1;

        if ((vs_record && (vi < 0 || vs_len < 0x80 || vs_len > 0x4000)) || (fs_record && (fi < 0 || fs_len < 0x80 || fs_len > 0x4000))) {
            agx_pp_close(pp);
            return g1_refuse(g, AGX_GEN_E_ARG, "the pack has no single pipeline with code records of the sizes given (the compiled record replaces the pipeline's vs_code / fs_code item)");
        }
        /* the opened pack points into the caller's image; the item table is ours to change.  The record items carry no relocation sites or holes (checked on the pack on hand). */
        if (vs_record) {
            if (pp->items[vi].n_sites || pp->items[vi].n_holes) {
                agx_pp_close(pp);
                return g1_refuse(g, AGX_GEN_E_ARG, "the pack's vertex code record has sites / holes: it cannot be replaced by bytes");
            }
            pp->items[vi].payload = (const uint8_t *)vs_record;
            pp->items[vi].length = (uint32_t)vs_len;
        }
        if (fs_record) {
            if (pp->items[fi].n_sites || pp->items[fi].n_holes) {
                agx_pp_close(pp);
                return g1_refuse(g, AGX_GEN_E_ARG, "the pack's fragment code record has sites / holes: it cannot be replaced by bytes");
            }
            pp->items[fi].payload = (const uint8_t *)fs_record;
            pp->items[fi].length = (uint32_t)fs_len;
        }
    }
    pe->vs = vs_key;
    pe->ps = ps_key;
    pe->tex = key_has(&pe->pp, "\"texture\":true") | (key_has(&pe->pp, "\"depth\":{") ? 2 : 0) | (key_has(&pe->pp, "\"indexed\":true") ? 4 : 0) | (key_has(&pe->pp, "\"load\":\"load\"") ? 8 : 0) | (key_has(&pe->pp, "\"targets\":[]") ? 16 : 0) | pack_ms_class_pp(&pe->pp) | pack_view_class_pp(&pe->pp);
    if (cls >= 0) {              /* D.24: the textured Load class of the Load template (agx_gen1_add_pack_derived_cls) */
        pe->tex = cls;
        pe->pp.tex_load = (cls & 9) == 9 && !key_has(&pe->pp, "\"texture\":true");
        pe->pp.depth_load = ((cls & 10) == 10 || cls == 3) && !key_has(&pe->pp, "\"depth\":{");   /* BBDSV TEXDEPTH3: class 3 = the textured template under a depth Clear pass */   /* GENGAP: the Load template as the depth + Load class */
    }
    pe->used = 1;
    pe->last_use = ++g->use_tick;
    return AGX_GEN_OK;
}

int agx_gen1_add_pack_ex(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, const void *vs_record, size_t vs_len, const void *fs_record, size_t fs_len)
{
    int rc;

    if (!g)
        return AGX_GEN_E_ARG;
    AGX_LOCK(&g->packlock);
    rc = add_pack_locked(g, vs_key, ps_key, pack, len, vs_record, vs_len, fs_record, fs_len, -1);
    AGX_UNLOCK(&g->packlock);
    return rc;
}

int agx_gen1_add_pack_derived(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, const void *vs_record, size_t vs_len, const void *fs_record, size_t fs_len,
                              const agx_pipe_in *in, agx_pipe_out *out)
{
    return agx_gen1_add_pack_derived_cls(g, vs_key, ps_key, pack, len, vs_record, vs_len, fs_record, fs_len, in, out, -1);
}

int agx_gen1_add_pack_derived_cls(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, const void *vs_record, size_t vs_len, const void *fs_record, size_t fs_len,
                                  const agx_pipe_in *in, agx_pipe_out *out, int cls)
{
    static const uint32_t apple_bits[4] = { 0, 3, 1, 2 };   /* LoadApple 1 both blocks, 2 the vertex launch block, 3 the pixel block */
    agx_pipe_in *li = NULL;
    int rc, k;
    char why[300];

    if (!g || !in || !out)
        return AGX_GEN_E_ARG;
    if (cls >= 0 && !gengap_cls_ok(cls, pack_is_textured(pack, len))) {
        snprintf(g->reason, sizeof g->reason, "derivation refused: class %d of a template of class %d (only the textured Load class 9 of the Load template is derived under another class; "
                 "with AGX_GG_GENGAP also the depth + Load classes 10 / 11)", cls, pack_is_textured(pack, len));
        return AGX_GEN_E_ARG;
    }
    k = ldpar_knob(1);
    if (pack_is_textured(pack, len) == 8 && k > 0 && k < 4) {
        li = (agx_pipe_in *)malloc(sizeof *li);
        if (!li)
            return AGX_GEN_E_ARG;
        *li = *in;
        li->load_apple = apple_bits[k];
        in = li;
    }
    AGX_LOCK(&g->packlock);
    rc = add_pack_locked(g, vs_key, ps_key, pack, len, vs_record, vs_len, fs_record, fs_len, cls);
    if (rc == AGX_GEN_OK) {
        struct pack_entry *pe = pack_find_locked(g, vs_key, ps_key, cls >= 0 ? cls : pack_is_textured(pack, len));

        if (!pe || agx_pipe_apply(&pe->pp, in, out, why, sizeof why) != 0) {
            snprintf(g->reason, sizeof g->reason, "derivation refused: %s", !pe ? "pack lost" : why);
            if (pe) {
                agx_pp_close(&pe->pp);
                pe->used = 0;
            }
            rc = AGX_GEN_E_ARG;
        }
    }
    AGX_UNLOCK(&g->packlock);
    free(li);
    return rc;
}

int agx_gen1_add_pack(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len)
{
    return agx_gen1_add_pack_ex(g, vs_key, ps_key, pack, len, NULL, 0, NULL, 0);
}

int agx_gen1_add_pack_cls(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, int cls)
{
    int rc;

    if (!g || !pack || !gengap_cls_ok(cls, pack_is_textured(pack, len)))
        return AGX_GEN_E_ARG;
    AGX_LOCK(&g->packlock);
    rc = add_pack_locked(g, vs_key, ps_key, pack, len, NULL, 0, NULL, 0, cls);
    AGX_UNLOCK(&g->packlock);
    return rc;
}

/* PACKS: the capture-derived class bits (512 / 1024 / 2048) of the packs registered for a shader pair */
uint32_t agx_gen1_pack_view_classes(const agx_gen1 *g, uint64_t vs_key, uint64_t ps_key)
{
    uint32_t m = 0, i;

    if (!g)
        return 0;
    AGX_LOCK((agx_lock *)&g->packlock);
    for (i = 0; i < g->npack; i++)
        if (g->pack[i]->used && g->pack[i]->vs == vs_key && g->pack[i]->ps == ps_key && g->pack[i]->tex >= 0)
            m |= (uint32_t)g->pack[i]->tex & (512u | 1024u | 2048u);
    AGX_UNLOCK((agx_lock *)&g->packlock);
    return m;
}

uint32_t agx_gen1_pack_classes(const agx_gen1 *g, uint64_t vs_key, uint64_t ps_key)
{
    uint32_t m = 0, i;

    if (!g)
        return 0;
    AGX_LOCK((agx_lock *)&g->packlock);
    for (i = 0; i < g->npack; i++)
        if (g->pack[i]->used && g->pack[i]->vs == vs_key && g->pack[i]->ps == ps_key && g->pack[i]->tex >= 0 && g->pack[i]->tex < 32)
            m |= 1u << g->pack[i]->tex;
    AGX_UNLOCK((agx_lock *)&g->packlock);
    return m;
}

int agx_gen1_has_pack(const agx_gen1 *g, uint64_t vs_key, uint64_t ps_key)
{
    int found = 0;

    if (!g)
        return 0;
    AGX_LOCK((agx_lock *)&g->packlock);
    found = pack_find_locked(g, vs_key, ps_key, -1) != NULL;
    AGX_UNLOCK((agx_lock *)&g->packlock);
    return found;
}

uint32_t agx_gen1_drop_packs(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key)
{
    uint32_t n = 0;
    struct pack_entry *pe;

    if (!g)
        return 0;
    AGX_LOCK(&g->packlock);
    while ((pe = pack_find_locked(g, vs_key, ps_key, -1)) != NULL) {
        agx_pp_close(&pe->pp);
        pe->used = 0;
        n++;
    }
    AGX_UNLOCK(&g->packlock);
    return n;
}

uint32_t agx_gen1_pack_count(const agx_gen1 *g)
{
    uint32_t n = 0;

    if (!g)
        return 0;
    AGX_LOCK((agx_lock *)&g->packlock);
    for (uint32_t i = 0; i < g->npack; i++)
        n += g->pack[i]->used != 0;
    AGX_UNLOCK((agx_lock *)&g->packlock);
    return n;
}

uint32_t agx_gen1_pack_evictions(const agx_gen1 *g) { return g ? g->evictions : 0; }

int agx_gen1_register_buffer(agx_gen1 *g, const agx_kmt_alloc *a)
{
    if (!g || !a || !a->handle)
        return AGX_GEN_E_ARG;
    for (uint32_t i = 0; i < g->nbuf; i++)
        if (g->buf[i].handle == a->handle) {
            g->buf[i] = *a;
            return AGX_GEN_OK;
        }
    if (g->nbuf == g->bufcap) {
        uint32_t ncap = g->bufcap ? g->bufcap * 2u : 64u;
        agx_kmt_alloc *nb;

        if (g->nbuf >= AGX_GEN_MAX_BUFS)
            return AGX_GEN_E_NOMEM;
        if (ncap > AGX_GEN_MAX_BUFS)
            ncap = AGX_GEN_MAX_BUFS;
        nb = (agx_kmt_alloc *)realloc(g->buf, (size_t)ncap * sizeof *nb);
        if (!nb)
            return AGX_GEN_E_NOMEM;
        g->buf = nb;
        g->bufcap = ncap;
    }
    g->buf[g->nbuf++] = *a;
    return AGX_GEN_OK;
}

void agx_gen1_unregister_buffer(agx_gen1 *g, uint64_t handle)
{
    if (!g || !handle)
        return;
    for (uint32_t i = 0; i < g->nbuf; i++)
        if (g->buf[i].handle == handle) {
            g->buf[i] = g->buf[--g->nbuf];
            memset(&g->buf[g->nbuf], 0, sizeof g->buf[g->nbuf]);
            return;
        }
}

/* ---- the texture and sampler states for the compute path (agxumd_cfront.c): the same port, outside a pass ---- */
int agx_gen1_tex_build(const agx_scene_texture *t, void *rd_user, int (*rd)(void *u, uint64_t va, size_t len, void *out), uint64_t va, agx_gen1_tex_image *out, char *why, size_t whycap)
{
    g1 *g = (g1 *)calloc(1, sizeof *g);
    struct g1_tex o;
    struct agx3_tex_state_read ts;
    uint32_t w[8], cursor = 0;
    int rc = -1;

    memset(out, 0, sizeof *out);
    memset(&o, 0, sizeof o);
    if (!g) {
        if (why && whycap)
            snprintf(why, whycap, "out of memory");
        return -1;
    }
    g->why = why; g->whycap = whycap; g->rd = rd; g->rd_user = rd_user;
    g->psize[R_CONST] = 0x40000000u;            /* no pool: the caller places the memory (and checks its own room) */
    if (check_tex(g, t, 0, &o.fmt) == 0) {
        o.w = t->width; o.h = t->height; o.levels = t->mip_levels;
        if (build_texture_one(g, t, &o, &cursor) == 0) {
            tex_state_at(&o, o.ext_va ? o.ext_va : va, &ts);   /* a rendered target: its own planes, nothing to copy (out->mem NULL, bytes 0) */
            agx3_tex_state_read_pack(w, &ts);
            pack_words_to(out->state, w, AGX3_TEX_STATE_READ_LENGTH / 4);
            out->mem = o.mem;
            out->bytes = o.ext_va ? 0 : o.data + o.tag;
            o.mem = NULL;
            rc = 0;
        }
    }
    free(o.mem);
    free(g);
    return rc;
}

/* INTEGRATION.md 026: a RW texture (UAV) of a compute dispatch.  The storage is the uncompressed one of the hardware-proven compute writes (gpudb fact 1519: texfmt wr_*_u, byte-exact on the
 * M5 for rgba8 r8 rg8 r16f rgba16f r32f rgba32f bgra8 rgb10a2): plain Morton texels at texel_index, no tag plane.  The image state is the PBE WRITE state (texfmt.build_state('write'), P: 44 of 44
 * captured states; Apple's image-state array of g_k_tex holds exactly these 32-byte write states, stride 32, in the texture index space), the texture state of a RW read is the uncompressed
 * read state over the same memory (texfmt rd_rgba8_u, hardware PASS kern 320).  Power-of-two sizes with w >= h (the texel_index rule), one level, no array. */
/* NV12 / N4 (AGX_GG_NPOT_UAV, CAPTRIPG11 g11_cs_wr_np2_u + CAPTRIPG10 g10_cs_wr_np2): an uncompressed R8 / R32 image of any size is stored as 16 KiB tiles (R8 128x128, R32 64x64), tiles row-major with
 * ceil(w / tw) tiles per row, Morton inside the tile (x in the even bits), whole tiles allocated (zero padding).  Verified texel for texel on 7 images (R32 640x720 / 100x60 / 641x723, R8 640x720 /
 * 641x723 / 640x100 / 100x640, 0 mismatches).  A dimension at or below one tile rounds the tile counts to powers of two (R8 640x100 and 100x640: 8 tiles = 0x20000); both above: exact counts (30 and 36 tiles).
 * R8 and R32 only: the 2 / 8 / 16 byte tile shapes are not captured. */
static int npot_fmt(uint32_t bpp) { return bpp == 1 || bpp == 4; }

static uint32_t clog2u(uint32_t v) { uint32_t b = 0; while ((1u << b) < v) b++; return b; }

static void npot_geom(uint32_t w, uint32_t h, uint32_t bpp, uint32_t *bits, uint32_t *tpr, uint32_t *bytes)
{
    const uint32_t tb = bpp == 1 ? 7u : 6u, m = w < h ? w : h, cl = clog2u(m);
    const uint32_t b = cl < tb ? cl : tb;
    uint32_t tx = (w + (1u << b) - 1) >> b, ty = (h + (1u << b) - 1) >> b;

    if (b == tb && (w <= (1u << tb) || h <= (1u << tb))) {   /* one dimension at most one tile: the tile counts are rounded up to powers of two (captured: 5 -> 8) */
        tx = 1u << clog2u(tx);
        ty = 1u << clog2u(ty);
    }
    *bits = b;
    *tpr = tx;
    *bytes = (tx * ty << (2 * b)) * bpp;
}

static uint32_t npot_index(uint32_t x, uint32_t y, uint32_t bits, uint32_t tpr)
{
    uint32_t m = 0;

    for (uint32_t b = 0; b < bits; b++)
        m |= (x >> b & 1u) << (2 * b) | (y >> b & 1u) << (2 * b + 1);
    return ((y >> bits) * tpr + (x >> bits)) << (2 * bits) | m;
}

static int img_npot(const agx_scene_texture *t, const agx_gen1_texfmt *f)
{
    const uint32_t w = t->width, h = t->height;

    return npot_fmt(f->bpp) && ((w & (w - 1)) || (h & (h - 1)) || h > w || t->dxgi_format == 62u || t->dxgi_format == 42u);
}

static int img_format_ok(uint32_t dxgi)
{
    static const uint32_t ok[] = { AGX_DXGI_R8G8B8A8_UNORM, AGX_DXGI_B8G8R8A8_UNORM, AGX_DXGI_R8_UNORM, AGX_DXGI_R8G8_UNORM, AGX_DXGI_R10G10B10A2_UNORM, AGX_DXGI_R16G16B16A16_FLOAT,
                                   AGX_DXGI_R32G32B32A32_FLOAT, AGX_DXGI_R16_FLOAT, AGX_DXGI_R32_FLOAT, AGX_DXGI_R8G8B8A8_SNORM };

    for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++)
        if (ok[i] == dxgi)
            return 1;
    return (dxgi == 62u /* R8_UINT */ || dxgi == 42u /* R32_UINT */);
}

static int img_check(const agx_scene_texture *t, const agx_gen1_texfmt **fmt, char *why, size_t whycap)
{
    const agx_gen1_texfmt *f = agx_gen1_tex_format(t->dxgi_format);
    const uint32_t w = t->width, h = t->height;

    if (!f || !img_format_ok(t->dxgi_format) || (t->view_format && t->view_format != t->dxgi_format)) {
        if (why && whycap)
            snprintf(why, whycap, "RW texture of DXGI format %u (view %u): the compute image write is proven for rgba8 bgra8 r8 rg8 rgb10a2 rgba16f rgba32f r16f r32f in the resource's own format", t->dxgi_format, t->view_format);
        return -1;
    }
    if (img_npot(t, f)) {
        if (!w || !h || w > 4096u || h > 4096u) {
            if (why && whycap)
                snprintf(why, whycap, "RW texture %ux%u: size out of range", w, h);
            return -1;
        }
        if (t->mip_levels > 1 || t->layers > 1 || t->layout != AGX_LAYOUT_LINEAR || !t->gpu_va || t->pitch_bytes < w * f->bpp) {
            if (why && whycap)
                snprintf(why, whycap, "RW texture %ux%u, %u levels, %u slices, layout %u: built for one level of a 2-D texture from its linear allocation", w, h, t->mip_levels, t->layers, t->layout);
            return -1;
        }
        *fmt = f;
        return 0;
    }
    if (!w || !h || (w & (w - 1)) || (h & (h - 1)) || h > w || w > AGX_GEN1_MAX_TEX || t->mip_levels > 1 || t->layers > 1 || t->layout != AGX_LAYOUT_LINEAR || !t->gpu_va ||
        t->pitch_bytes < w * f->bpp) {
        if (why && whycap)
            snprintf(why, whycap, "RW texture %ux%u, %u levels, %u slices, layout %u: built for one level of a 2-D texture with power-of-two sizes, w >= h, from its linear allocation", w, h, t->mip_levels, t->layers, t->layout);
        return -1;
    }
    *fmt = f;
    return 0;
}

int agx_gen1_img_build(const agx_scene_texture *t, void *rd_user, int (*rd)(void *u, uint64_t va, size_t len, void *out), uint64_t va, agx_gen1_img_image *out, char *why, size_t whycap)
{
    const agx_gen1_texfmt *f = NULL;
    struct agx3_tex_state_read ts;
    struct agx3_tex_state_write ws;
    uint32_t w[8], bpp, rowb, nbits = 0, ntpr = 0, npot;
    uint8_t *row;

    memset(out, 0, sizeof *out);
    if (img_check(t, &f, why, whycap))
        return -1;
    bpp = f->bpp;
    rowb = t->width * bpp;
    out->bytes = t->width * t->height * bpp;
    npot = img_npot(t, f);
    if (npot)
        npot_geom(t->width, t->height, bpp, &nbits, &ntpr, &out->bytes);
    out->mem = (uint8_t *)calloc(1, out->bytes);
    row = (uint8_t *)malloc(rowb);
    if (!out->mem || !row) {
        free(row);
        free(out->mem);
        out->mem = NULL;
        if (why && whycap)
            snprintf(why, whycap, "out of memory");
        return -1;
    }
    for (uint32_t y = 0; y < t->height; y++) {          /* the current contents (an upload, an earlier dispatch): a store may leave texels unwritten */
        if (!rd || rd(rd_user, t->gpu_va + (uint64_t)y * t->pitch_bytes, rowb, row) != 0) {
            free(row);
            free(out->mem);
            out->mem = NULL;
            if (why && whycap)
                snprintf(why, whycap, "row %u of the RW texture at 0x%llx is not readable (not inside a registered allocation?)", y, (unsigned long long)t->gpu_va);
            return -1;
        }
        for (uint32_t x = 0; x < t->width; x++)
            memcpy(out->mem + (size_t)(npot ? npot_index(x, y, nbits, ntpr) : texel_index(x, y, t->width, t->height)) * bpp, row + (size_t)x * bpp, bpp);
    }
    free(row);
    memset(&ts, 0, sizeof ts);
    ts.type = AGX3_TEX_TYPE_TEX2_D;
    ts.format_hi = f->hi; ts.format_lo = f->lo;
    ts.swz_r = (enum agx3_swizzle3)f->swz[0]; ts.swz_g = (enum agx3_swizzle3)f->swz[1]; ts.swz_b = (enum agx3_swizzle3)f->swz[2]; ts.swz_a = (enum agx3_swizzle3)f->swz[3];
    ts.width_m1 = t->width - 1;
    ts.height_m1 = t->height - 1;
    ts.base = va;                                        /* uncompressed: no compressed bits, no tag plane */
    agx3_tex_state_read_pack(w, &ts);
    pack_words_to(out->rstate, w, AGX3_TEX_STATE_READ_LENGTH / 4);
    memset(&ws, 0, sizeof ws);
    ws.type = AGX3_TEX_TYPE_TEX2_D;
    ws.format_hi = f->hi; ws.format_lo = f->lo;
    /* the 2-bit write swizzle: the read swizzle's component where it names one, 0 where it is a constant (texfmt FMT: r8 0x968 -> 0x00, rg8 0x948 -> 0x04, bgra8 0x60a -> 0xc6) */
    ws.swz_r = (enum agx3_swizzle2)(f->swz[0] < 4 ? f->swz[0] : 0); ws.swz_g = (enum agx3_swizzle2)(f->swz[1] < 4 ? f->swz[1] : 0);
    ws.swz_b = (enum agx3_swizzle2)(f->swz[2] < 4 ? f->swz[2] : 0); ws.swz_a = (enum agx3_swizzle2)(f->swz[3] < 4 ? f->swz[3] : 0);
    ws.width_m1 = t->width - 1;
    ws.height_m1 = t->height - 1;
    ws.base = va;
    agx3_tex_state_write_pack(w, &ws);
    pack_words_to(out->wstate, w, AGX3_TEX_STATE_WRITE_LENGTH / 4);
    return 0;
}

int agx_gen1_img_writeback(const agx_scene_texture *t, const uint8_t *mem, uint32_t bytes, void *wr_user, int (*wr)(void *u, uint64_t va, size_t len, const void *in), char *why, size_t whycap)
{
    const agx_gen1_texfmt *f = NULL;
    uint32_t bpp, rowb, nbits = 0, ntpr = 0, nbytes, npot;
    uint8_t *row;

    if (img_check(t, &f, why, whycap))
        return -1;
    bpp = f->bpp;
    rowb = t->width * bpp;
    npot = img_npot(t, f);
    nbytes = t->width * t->height * bpp;
    if (npot)
        npot_geom(t->width, t->height, bpp, &nbits, &ntpr, &nbytes);
    if (!mem || bytes < nbytes || !wr) {
        if (why && whycap)
            snprintf(why, whycap, "no GPU image or no writer for the write-back");
        return -1;
    }
    row = (uint8_t *)malloc(rowb);
    if (!row) {
        if (why && whycap)
            snprintf(why, whycap, "out of memory");
        return -1;
    }
    for (uint32_t y = 0; y < t->height; y++) {
        for (uint32_t x = 0; x < t->width; x++)
            memcpy(row + (size_t)x * bpp, mem + (size_t)(npot ? npot_index(x, y, nbits, ntpr) : texel_index(x, y, t->width, t->height)) * bpp, bpp);
        if (wr(wr_user, t->gpu_va + (uint64_t)y * t->pitch_bytes, rowb, row) != 0) {
            free(row);
            if (why && whycap)
                snprintf(why, whycap, "row %u of the RW texture at 0x%llx is not writable (not inside a registered allocation?)", y, (unsigned long long)t->gpu_va);
            return -1;
        }
    }
    free(row);
    return 0;
}

int agx_gen1_write(void *u, uint64_t va, size_t len, const void *in)
{
    agx_gen1 *g = (agx_gen1 *)u;

    for (uint32_t i = 0; g && i < g->nbuf; i++)
        if (va >= g->buf[i].gpu_va && va - g->buf[i].gpu_va <= g->buf[i].size && len <= g->buf[i].size - (va - g->buf[i].gpu_va)) {
            agx_kmt_alloc tmp = g->buf[i];
            void *cpu = NULL;

            if (agx_kmt_lock(g->kmt, &tmp, &cpu) != AGX_KMT_OK || !cpu)
                return -1;
            memcpy((uint8_t *)cpu + (va - g->buf[i].gpu_va), in, len);
            return agx_kmt_unlock(g->kmt, &tmp) == AGX_KMT_OK ? 0 : -1;
        }
    return -1;
}

int agx_gen1_sampler_state(const agx_scene_sampler *s, uint64_t *word, char *why, size_t whycap)
{
    g1 *g = (g1 *)calloc(1, sizeof *g);
    int rc = -1;

    if (!g)
        return -1;
    g->why = why; g->whycap = whycap;
    rc = smp_word_gg(g, s, word);
    free(g);
    return rc;
}

int agx_gen1_read(void *u, uint64_t va, size_t len, void *out);
static int g1_read(void *u, uint64_t va, size_t len, void *out) { return agx_gen1_read(u, va, len, out); }

/* GENGAP item 3: the VA of a zero buffer of at least `need` bytes (one per generator = per device, CPU-visible, zero-filled once, never written again); 0 = none (the cap, or no memory).
 * A need above the current one allocates a bigger buffer (64 KB steps, at least AGX_GEN1_ZERO_MIN); the old ones are kept until agx_gen1_destroy */
static uint64_t zero_buffer(agx_gen1 *g, uint64_t need)
{
    agx_kmt_alloc a;
    void *cpu = NULL;
    uint64_t size;

    if (g->nzero && g->zero[g->nzero - 1].size >= need)
        return g->zero[g->nzero - 1].gpu_va;
    if (need > AGX_GEN1_ZERO_MAX || g->nzero == AGX_GEN1_ZERO_KEEP)
        return 0;
    size = need < AGX_GEN1_ZERO_MIN ? AGX_GEN1_ZERO_MIN : (need + 0xffffu) & ~(uint64_t)0xffffu;
    if (agx_kmt_alloc_buffer(g->kmt, size, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &a) != AGX_KMT_OK)
        return 0;
    if (agx_kmt_lock(g->kmt, &a, &cpu) != AGX_KMT_OK || !cpu) {
        (void)agx_kmt_free(g->kmt, &a);
        return 0;
    }
    memset(cpu, 0, (size_t)size);
    (void)agx_kmt_unlock(g->kmt, &a);
    g->zero[g->nzero++] = a;
    return a.gpu_va;
}

/* GENGAP item 3: the vertices a per-vertex fetch of draw d can name: first + count, or for an indexed draw base_vertex + the largest index of its range + 1 (the indices read through the generator's reader) */
static int vertex_bound(agx_gen1 *g, const agx_scene_draw *d, uint64_t *n)
{
    const uint32_t isz = d->ib.format == AGX_INDEX_U16 ? 2u : 4u;
    uint8_t *ix;
    uint64_t mx = 0;
    uint32_t i;

    if (!d->indexed) {
        *n = (uint64_t)d->first + d->count;
        return 0;
    }
    if (!d->count) {
        *n = 0;
        return 0;
    }
    ix = (uint8_t *)malloc((size_t)d->count * isz);
    if (!ix || agx_gen1_read(g, d->ib.gpu_va + (uint64_t)d->first * isz, (size_t)d->count * isz, ix) != 0) {
        free(ix);
        return -1;
    }
    for (i = 0; i < d->count; i++) {
        const uint32_t v = isz == 2 ? (uint32_t)ix[2 * i] | (uint32_t)ix[2 * i + 1] << 8 : (uint32_t)ix[4 * i] | (uint32_t)ix[4 * i + 1] << 8 | (uint32_t)ix[4 * i + 2] << 16 | (uint32_t)ix[4 * i + 3] << 24;

        if (v > mx)
            mx = v;
    }
    free(ix);
    *n = (int64_t)mx + d->base_vertex + 1 > 0 ? (uint64_t)((int64_t)mx + d->base_vertex + 1) : 1u;
    return 0;
}

/* GENGAP item 3 (AGX_GG_GENGAP): a vertex slot the pipeline reads with no buffer bound reads zeros (D3D11), here from the zero buffer: the slot pointer of a table-mode pipeline (vtab) and slot 1 of a
 * vs_stride1 program (U6/8) get its VA, the slot its compiled stride; the buffer covers (vertices or instances + 1) x stride bytes.  The fetch's stride is baked into the program, so a zero-stride form
 * would need a program variant: not used.  0, or -1 with the draw and the reason (no index data readable, over the cap) */
int agx_gen1_zero_unbound(agx_gen1 *g, agx_scene *sc, char *why, size_t wl, uint32_t *bad)
{
    uint32_t i, q;

    for (i = 0; i < sc->ndraws; i++) {
        agx_scene_draw *d = &sc->draws[i];
        const agx_scene_pipeline *p;
        uint64_t nv = 0, need, va;
        int have_nv = 0;

        if (d->pipeline == 0xffffffffu)
            continue;
        p = &sc->pipes[d->pipeline];
        for (q = 0; q < (p->vt.n ? p->vt.n : 1u); q++) {
            uint32_t slot, stride, inst;

            if (p->vt.n) {
                if (d->vtab[q])
                    continue;
                slot = p->vt.slot[q];
                stride = p->vt.stride[q];
                inst = p->vt.step[q] != 0;
            } else {
                if (!p->vs_stride1 || ((d->vb_mask & 2u) && d->vb[1].gpu_va))
                    continue;
                slot = 1;
                stride = p->vs_stride1;
                inst = p->vs_inst1 != 0;
            }
            if (!inst && !have_nv) {
                if (vertex_bound(g, d, &nv) != 0) {
                    *bad = i;
                    snprintf(why, wl, "draw %u: vertex buffer slot %u is not bound and the index data that bounds the zero buffer is not readable", i, slot);
                    return -1;
                }
                have_nv = 1;
            }
            need = ((inst ? (uint64_t)d->first_instance + d->instance_count : nv) + 1u) * (stride ? stride : 16u);
            va = zero_buffer(g, need);
            if (!va) {
                *bad = i;
                snprintf(why, wl, "draw %u: vertex buffer slot %u is not bound and a zero buffer of %llu bytes is over the cap of 0x%x (or out of memory)", i, slot, (unsigned long long)need, AGX_GEN1_ZERO_MAX);
                return -1;
            }
            if (slot < AGX_SCENE_MAX_VB) {
                d->vb[slot].gpu_va = va;
                d->vb[slot].size_bytes = (uint32_t)need;
                d->vb[slot].stride_bytes = stride;
                d->vb_mask |= 1u << slot;
            }
            if (p->vt.n) {
                d->vtab[q] = va;
            } else {   /* the scene's rule (agxumd_scene.c): U6/8 = slot 1's VA, + first instance x stride for a per-instance slot (inside the buffer) */
                const uint64_t v1 = va + (inst ? (uint64_t)d->first_instance * stride : 0u);

                d->vs_uni[6] = (uint32_t)v1;
                d->vs_uni[7] = (uint32_t)(v1 >> 32);
            }
            g1_log(g, "gen1: GENGAP: draw %u reads vertex buffer slot %u with nothing bound: the zero buffer at 0x%llx (%llu bytes needed)", i, slot, (unsigned long long)va, (unsigned long long)need);
        }
    }
    return 0;
}

int agx_gen1_read(void *u, uint64_t va, size_t len, void *out)
{
    agx_gen1 *g = (agx_gen1 *)u;

    for (uint32_t i = 0; i < g->nbuf; i++)
        if (va >= g->buf[i].gpu_va && va - g->buf[i].gpu_va <= g->buf[i].size && len <= g->buf[i].size - (va - g->buf[i].gpu_va)) {
            agx_kmt_alloc tmp = g->buf[i];
            void *cpu = NULL;

            if (agx_kmt_lock(g->kmt, &tmp, &cpu) != AGX_KMT_OK || !cpu)
                return -1;
            memcpy(out, (const uint8_t *)cpu + (va - g->buf[i].gpu_va), len);
            return agx_kmt_unlock(g->kmt, &tmp) == AGX_KMT_OK ? 0 : -1;
        }
    return -1;
}

static void g1_rollback(agx_gen1 *g)
{
    g1_free_segs(g, &g->last, g->shmask);
    memset(&g->last, 0, sizeof g->last);
    g->shmask = 0;
    g->placed = 0;
    g1_shared_idle(g);
}

/* CHAINBLOB: the shared pools, VA0 (the VA-0 table) and USC_HEAP (the code: the pipeline records name it by 2^40-relative fields, so it stays at 2^40 in every set).  Each is one allocation that belongs to every
 * placed set at once: it stays live from the first pass placed until no set is placed any more (g1_shared_idle parks it with its CPU view and its content tag).  A pass's bytes are compared with what is there;
 * only a difference is written, and only after every submission that may read the pool is complete (the shared_rewrite hook: it waits, or refuses when a pass of the unsubmitted blob reads it).  A pool that was
 * not live when the pass came (nothing placed, so nothing reads it) is written without a wait.
 * g1_shared_dirty: would this pass rewrite the pool a placed set may still read?  1 yes, 0 no.
 * g1_shared_place: 0 = same bytes (nothing written), 1 = written, -1 = a kmt failure, -2 = refused by the hook (AGX_GEN_E_BREAK) */
static int g1_shared_dirty(agx_gen1 *g, uint32_t which, const agx_g1_pool *pl)
{
    struct g1_shared *sh = &g->sh0[which];
    const uint32_t nd = pl->data ? (uint32_t)(pl->mapped < pl->size ? pl->mapped : pl->size) : 0;
    void *cv = NULL;
    const uint8_t *cpu;

    if (!sh->live)
        return 0;
    if (sh->va != pl->va || sh->mapped != pl->mapped)
        return 1;
    if (agx_kmt_lock_held(g->kmt, &sh->a, &cv) != AGX_KMT_OK || !cv)
        return 1;
    cpu = (const uint8_t *)cv;
    if (nd && memcmp(cpu, pl->data, nd) != 0)
        return 1;
    for (uint32_t k = nd; k < sh->nd; k++)
        if (cpu[k])
            return 1;
    return 0;
}

static int g1_shared_place(agx_gen1 *g, uint32_t which, uint32_t role, const agx_g1_pool *pl, agx_gen_seg *gs)
{
    struct g1_shared *sh = &g->sh0[which];
    const uint32_t nd = pl->data ? (uint32_t)(pl->mapped < pl->size ? pl->mapped : pl->size) : 0;
    const uint32_t tag = 1u + role;
    void *cv = NULL;
    uint8_t *cpu;
    int known = 0;

    if (sh->live && (sh->va != pl->va || sh->mapped != pl->mapped)) {   /* another size: the pass of an earlier blob may still read the old pool */
        if (g->sh.shared_rewrite && g->sh.shared_rewrite(g->sh.user) != 0)
            return -2;
        g->sst.shared_waits++;
        g1_log(g, "CBFAULT: shared %s pool freed for another size: va 0x%llx +0x%llx -> 0x%llx +0x%llx", which ? "USC" : "VA0", (unsigned long long)sh->va, (unsigned long long)sh->mapped, (unsigned long long)pl->va, (unsigned long long)pl->mapped);
        /* CBFAULT (HW, dwm, 2026-12-02): a pass whose code pool outgrew its base size sits at another VA, yet the GPU still reads 2^40 + 0x480 / 0x500 / 0x800 (fixed-program fields of the pipeline records
         * that name the donor's code VA): the old path leaves the earlier pass's pool PARKED (still mapped) at 2^40 and the read lands on it.  A real free here unmapped it: Page Invalid, dwm's context killed.  Park it. */
        (void)agx_kmt_free_keep(g->kmt, &sh->a);
        sh->live = 0;
    }
    if (!sh->live) {
        memset(&sh->a, 0, sizeof sh->a);
        if (agx_kmt_alloc_buffer_at(g->kmt, pl->va, pl->mapped, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &sh->a) != AGX_KMT_OK)
            return -1;
        sh->va = pl->va;
        sh->mapped = pl->mapped;
        sh->live = 1;
        known = sh->a.held && sh->a.cpu && sh->a.code_role == tag && sh->a.code_nd <= pl->mapped;   /* a parked pool that kept its view and what this role wrote */
        sh->nd = known ? sh->a.code_nd : (uint32_t)pl->mapped;                                         /* unknown contents: the first write covers the whole mapping */
    } else {
        known = 1;
    }
    if (agx_kmt_lock_held(g->kmt, &sh->a, &cv) != AGX_KMT_OK || !cv)
        return -1;
    cpu = (uint8_t *)cv;
    if (known) {
        int same = (!nd || memcmp(cpu, pl->data, nd) == 0);

        for (uint32_t k = nd; same && k < sh->nd; k++)
            same = cpu[k] == 0;
        if (same) {
            g->sst.shared_same++;
            gs->alloc = sh->a;
            return 0;
        }
        if (g->sh.shared_rewrite && g->sh.shared_rewrite(g->sh.user) != 0)
            return -2;
        g->sst.shared_waits++;
    }
    {
        const uint32_t clr = sh->nd > nd ? sh->nd : nd;

        if (nd)
            memcpy(cpu, pl->data, nd);
        if (clr > nd)
            memset(cpu + nd, 0, clr - nd);
        agx_kmt_note_written(g->kmt, sh->a.gpu_va, clr);
        sh->nd = nd;
        sh->a.code_role = tag;
        sh->a.code_nd = nd;
        g->sst.shared_written++;
    }
    gs->alloc = sh->a;
    return 1;
}

/* CHAINBLOB: no set is placed any more: nothing reads the shared pools, they are parked (another device of the process may take their VAs, or the next pass takes them back with their content) */
static void g1_shared_idle(agx_gen1 *g)
{
    if (g->placed)
        return;
    for (uint32_t s = 0; s < AGX_GEN1_NSETS; s++)
        if (s != g->cur_set && g->hold[s].placed)
            return;
    for (uint32_t i = 0; i < 2; i++)
        if (g->sh0[i].live) {
            (void)agx_kmt_free_keep(g->kmt, &g->sh0[i].a);
            g->sh0[i].live = 0;
        }
}

/* PERF.md section 7 (PoolMap bit 1): the pools the GPU only reads (the pipeline heap, the scissor and depth-bias arrays; mostly zeros): what the CPU left there is what the next pass finds. Scratch, context-switch and draw-record pools are not in the list (the GPU or the firmware may write them). */
static int pool_gpu_ro(uint32_t role)
{
    return role == R_SCISSOR || role == R_DBIAS || role == R_PIPE;
}

int agx_gen1_pass(void *user, const agx_ir_pass *p, agx_pass_gpu *out)
{
    agx_gen1 *g = (agx_gen1 *)user;
    agx_scene *sc;
    agx_g1_image *img;
    const agx_scene_pipeline *pipe;
    const agx_progpack *pp = NULL; (void)pp;
    char why[400];
    int rc = AGX_GEN_OK;
    uint64_t lt0 = 0, lt1 = 0;
    agx_target_desc noatt_td;

    if (!g || !p || !out)
        return AGX_GEN_E_ARG;
    g->reason[0] = 0;
    g->fail_draw = -1;
    g->fail_kind = AGX_G1F_PASS;
    agx_dump_note_reset();
    if (g->sets_on)       /* CHAINBLOB: this pass takes the set agx_gen1_use_set named (the placed / last bookkeeping of that set is swapped in) */
        g1_enter_set(g, g->want_set);
    if (g->placed && !g->pre_place && !g->sets_on)   /* PERF.md section 13: with a pre-place hook the previous pass may still be on the GPU while this one is built; the hook releases it before the placement */
        return g1_refuse(g, AGX_GEN_E_BUSY, "a pass is still placed: generator v1 hands out one pass per placed memory (AGX UNRESOLVED(pass-memory-lifetime)); call agx_gen1_release() first");
    if (!p->cl || !g->lookup)
        return g1_refuse(g, AGX_GEN_E_ARG, "the IR pass carries no command list / pipeline lookup (agx_cl_get_pass of the front)");
    if (g->arena_on && !g->arena)
        g->arena = agx_g1_arena_create();
    if (g->arena_on && g->arena) {   /* PERF.md section 8 GenArena: the scene (~1 KiB a draw, 10 MiB for AGX_SCENE_MAX_DRAWS) and the image buffers are kept between passes */
        if (!g->scene)
            g->scene = (agx_scene *)malloc(sizeof *g->scene);
        sc = g->scene;
    } else {
        sc = (agx_scene *)malloc(sizeof *sc);
    }
    img = (agx_g1_image *)calloc(1, sizeof *img);
    if (!sc || !img) {
        if (sc != g->scene)
            free(sc);
        free(img);
        return g1_refuse(g, AGX_GEN_E_NOMEM, "out of memory");
    }
    if (g->arena_on)
        img->arena = g->arena;
    lt0 = AGX_LAT3_ON() ? agx_query_now_ticks() : 0;   /* PERF.md section 7: LAT3 gen split */
    if (agx_scene_build(p->cl, p->pass_index, g->lookup, g->lookup_user, sc, why, sizeof why) != 0) {
        rc = g1_refuse(g, AGX_GEN_E_UNSUPPORTED, why);
        if (sc->fail_kind != AGX_G1F_PASS) {         /* GG3L */
            g->fail_kind = (int)sc->fail_kind;
            g->fail_draw = (int)sc->fail_draw;
        }
        goto done;
    }
    if (lt0) {
        lt1 = agx_query_now_ticks();
        g_agx_lat3.gen_scene += lt1 - lt0;
        g_agx_lat3.passes++;
    }
    if (g->draw_first || g->draw_count) {   /* INTEGRATION.md 028: bisect a wrong picture on hardware: generate only draws [first, first + count) (each draw carries its whole state, so the window is a valid pass) */
        const uint32_t n = sc->ndraws, a = g->draw_first < n ? g->draw_first : n, b = g->draw_count && g->draw_count < n - a ? a + g->draw_count : n;

        if (a != 0)
            memmove(sc->draws, sc->draws + a, (size_t)(b - a) * sizeof sc->draws[0]);
        sc->ndraws = b - a;
        g1_log(g, "gen1: AGXUMD_DRAW_FIRST %u / AGXUMD_DRAW_COUNT %u: draws [%u, %u) of the %u of this pass are generated", g->draw_first, g->draw_count, a, b, n);
    }
    if (sc->ndraws == 0 || sc->draws[0].pipeline == 0xffffffffu) {
        rc = g1_refuse(g, AGX_GEN_E_PSO, "no draw with a pipeline in the pass");
        goto done;
    }
    uint32_t bad = 0;

    if (agx_gen1_zero_unbound(g, sc, why, sizeof why, &bad) != 0) {
        rc = g1_refuse(g, AGX_GEN_E_UNSUPPORTED, why);
        g->fail_kind = AGX_G1F_DRAW;              /* GG3L: the draw, not the list */
        g->fail_draw = (int)bad;
        goto done;
    }
    memset(&noatt_td, 0, sizeof noatt_td);
    if (sc->num_rt == 0 && !sc->depth.present) {
        /* CAPIMPL4 P2 (g4_psuav_noatt C): the record of a pass without attachments needs a target descriptor (agx_submit_abi.c check_render: a format, pitch * height <= size, a page-aligned VA
         * the KMD finds staged; the KMD compares width / height with the user block's size words). Apple's pass has none; ours names the generator's zero buffer as an R8 linear plane of the
         * pass extent (draw 0's viewport, the size words gen1 writes). Nothing writes it: colour mask 0, no colour store, no ZLS (+0x3c8 0) */
        uint32_t w = 0, h = 0;
        uint64_t zva;

        if (noatt_extent(sc, &w, &h) != 0) {
            rc = g1_refuse(g, AGX_GEN_E_UNSUPPORTED, "a pass with no attachments takes its extent from draw 0's viewport: none set, or outside the target size limits");
            goto done;
        }
        zva = zero_buffer(g, (uint64_t)w * h);
        if (!zva) {
            snprintf(why, sizeof why, "a pass with no attachments of %ux%u: no zero buffer of %llu bytes for its target descriptor (at most %u)", w, h, (unsigned long long)w * h, (unsigned)AGX_GEN1_ZERO_MAX);
            rc = g1_refuse(g, AGX_GEN_E_UNSUPPORTED, why);
            goto done;
        }
        noatt_td.va = zva;
        noatt_td.size_bytes = g->zero[g->nzero - 1].size;
        noatt_td.width = w;
        noatt_td.height = h;
        noatt_td.pitch_bytes = w;
        noatt_td.format = AGX_FMT_R8_UNORM;
        noatt_td.samples = 1;
        noatt_td.layers = 1;
        noatt_td.layout = AGX_LAYOUT_LINEAR;
    }
    pipe = &sc->pipes[sc->draws[0].pipeline];
    {   /* the pack of every pipeline a draw uses: pack 0 = draw 0's pair, the others in order of first use (one launch group per change of pair).
         * D.24: the pass's class is the pass's own (any draw with a texture, the depth target, any indexed draw, the colour load), not draw 0's; when no pack of that class serves every pair, the
         * class without the indexed bit is tried (the index list, the index data and their placement are the generator's own, the indexed and the plain templates differ only by the inline
         * size the build shifts by) and, for a textured Load pass, the textured Load class (9) the front derives from the Load template.  A pass that builds today keeps its class. */
        const agx_progpack *packs[AGX_GEN1_MAX_PIPE_PACKS];
        uint8_t pipe_pack[AGX_SCENE_MAX_PIPES];
        uint64_t pvs[AGX_GEN1_MAX_PIPE_PACKS], pps_[AGX_GEN1_MAX_PIPE_PACKS];
        uint32_t np = 0, d, e, any_tex = 0, any_idx = 0, set_tex = 0;
        int cands[16], ncand = 0, ci, want, miss_pipe = -1, only_sets, miss_draw = -1;

        for (d = 0; d < sc->ndraws; d++) {
            any_tex |= sc->draws[d].has_texture != 0;
            set_tex |= ps_set_tmask(sc, sc->draws[d].ps_set) != 0;   /* D.25: t registers of a set without t0 (t1 + t3: no draws[].texture) */
            any_idx |= sc->draws[d].indexed != 0;
        }
        /* every pass that built before 103 has pass class == draw 0's class (a texture or an index buffer on a later draw only was refused by plan / the key check) */
        const int noatt = sc->num_rt == 0 && !sc->depth.present;   /* CAPIMPL3 P2: no colour, no depth: class 16 | 4096 (the g4_psuav_noatt template) */
        const int nocol = (sc->num_rt == 0 && sc->depth.present) || noatt;   /* GG2SPEC A.2 item 3: the class bit 16 = no colour target */

        only_sets = !nocol && !any_tex && set_tex;
        want = noatt ? 16 | 4096 | (any_idx ? 4 : 0) : nocol ? 18 | (any_idx ? 4 : 0) : (int)(any_tex | set_tex) | (sc->depth.present ? 2 : 0) | (any_idx ? 4 : 0) | (sc->rt[0].load_action != AGX_SCENE_CLEAR && !mixed_load_mask(sc) ? 8 : 0);
        if (!nocol && sc->rt[0].ms.samples > 1 && agx_msaa_count_ok(sc->rt[0].ms.samples))   /* GG3M: the MSAA classes 32 / 64 / 128 = 2 / 4 / 8 samples (the template pack of that sample count: its pass programs differ) */
            want |= 32 << agx_msaa_code(sc->rt[0].ms.samples);
        if (!nocol && sc->rt[0].ms.samples > 1 && sc->rt[0].load_action != AGX_SCENE_CLEAR && sc->rt[0].ms.res_on)   /* G3FB I3: Load / Resolve = class bit 256 */
            want |= 256;
        if (!nocol)
            want |= (int)agx_gen1_view_class(sc);   /* PACKS G3 / R3: Apple's 2-target Load programs, the slice / 3-D plane Load programs */
        if (agx_gen1_x3st_scene(sc))   /* MSAA6 B1 (MSSTORE2): Apple's x3_sar_st unit; the plain 4x class (the donor's programs) is the fallback when no such pack is registered */
            cands[ncand++] = want | 16384;
        cands[ncand++] = want;
        if (want & (1024 | 2048))
            cands[ncand++] = want & ~(1024 | 2048);   /* no slice / 3-D pack registered: the plain Load class builds the Tex2D-slice form of G4B */
        if (want & 4)
            cands[ncand++] = want & ~4;
        if ((want & 2) && (want & (32 | 64 | 128)) && !(want & 8))
            cands[ncand++] = want & ~2;   /* G4A G4 (g4_ms4_d32 C): MSAA + depth Clear runs the colour-only MSAA template's programs; the plan refuses every other depth form of an MSAA pass */
        if ((agx_gg_bits() & AGX_GG_TXDEPTHCLS) && (want & 2) && (want & 1) && !(want & (8 | 32 | 64 | 128))) {   /* DEPTH TXDEPTHCLS (UMD log of vkd3d stencil / directxtk-tk: "no program pack ... class tried 3 / 7, registered class mask 0xf17"): a textured pass with a depth Clear has no class 3 / 7 pack; a depth class carries nothing of its own beyond the plain pack (GENGAP.md), so it builds from the textured class 1 / 5 */
            cands[ncand++] = want & ~2;
            if (want & 4)
                cands[ncand++] = want & ~6;
        }
        /* OITCHAIN part B (OITB, hardware oitb1: 18432 draws of sdk_oit11 dropped, "class tried 3"): a pixel-UAV program (RW textures) that samples nothing ignores a texture the app left bound (the one SRV the draw state carries): the class
         * without the texture bit serves the pass when the packs found there are pixel-UAV packs (the check below); the build counts the texture only for a program that samples (agx_g1_build_multi) */
        const int oit_notex = (agx_gg_bits() & (AGX_GG_OITCHAIN | AGX_GG_VKD3DPSNOTEX)) && !nocol && (want & 1) && !(want & (8 | 32 | 64 | 128 | 256)) && any_tex;
        const int vk_front = (agx_gg_bits() & AGX_GG_VKD3DPSNOTEX) && oit_notex;
        int oit_c0 = ncand;
        if (vk_front) {
            /* VKD3DPSNOTEX (VKD3DB.md; vkd3d rasteriser-ordered-views: "the program pack's key does not match the scene's class (depth 0, texture 0 ...)" with the pass built from the TEXTURED pack the program is also registered
             * under): the class without the texture bit is tried FIRST; a pipeline whose program is not a pixel-UAV program finds no pack there (the check below) and the textured class follows as before */
            const int k = (want & 4) ? 2 : 1, nc0 = ncand;
            int m;

            for (m = nc0 - 1; m >= 0; m--)
                cands[m + k] = cands[m];
            cands[0] = want & ~1;
            if (k == 2)
                cands[1] = want & ~5;
            ncand += k;
            oit_c0 = 0;
        } else if (oit_notex) {
            cands[ncand++] = want & ~1;
            if (want & 4)
                cands[ncand++] = want & ~5;
        }
        if (only_sets) {              /* D.25: bound registers only (no draw's texture): the class without the texture bit, as before, when no textured pack serves every pair */
            cands[ncand++] = want & ~1;
            if (want & 4)
                cands[ncand++] = want & ~5;
        }
        memset(pipe_pack, 0, sizeof pipe_pack);
        AGX_LOCK(&g->packlock);
        for (ci = 0; ci < ncand; ci++) {
            rc = AGX_GEN_OK;
            np = 0;
            miss_pipe = -1;
            memset(pipe_pack, 0, sizeof pipe_pack);
            for (d = 0; d < sc->ndraws && rc == AGX_GEN_OK; d++) {
                const agx_scene_pipeline *pi;
                const agx_progpack *found = NULL;

                if (sc->draws[d].pipeline == 0xffffffffu)
                    continue;
                pi = &sc->pipes[sc->draws[d].pipeline];
                for (e = 0; e < np; e++)
                    if (pvs[e] == pi->vs_key && pps_[e] == pi->ps_key)
                        break;
                if (e == np) {
                    struct pack_entry *pe = pack_find_locked(g, pi->vs_key, pi->ps_key, cands[ci]);

                    if (!pe && agx_gen1_hud_depth_off(pi, cands[ci]))   /* CSM11 HUDDEPTH: a depth-off pipeline of a pass with a depth target is served by the pack of the class without the depth bit (cascadedshadowmaps11 HUD: registered for mask 0x313 only) */
                        pe = pack_find_locked(g, pi->vs_key, pi->ps_key, cands[ci] & ~2);
                    if (pe && oit_notex && ci >= oit_c0 && ci < oit_c0 + (want & 4 ? 2 : 1) && !pe->pp.fs_ps_img)
                        pe = NULL;       /* the untextured class serves a bound-but-unused texture only for a program of RW textures that does not sample */
                    if (pe) {
                        pe->last_use = ++g->use_tick;
                        found = &pe->pp;
                    }
                    if (!found || np == AGX_GEN1_MAX_PIPE_PACKS) {
                        rc = AGX_GEN_E_PSO;
                        miss_pipe = found ? -2 : (int)sc->draws[d].pipeline;
                        miss_draw = (int)d;
                        break;
                    }
                    packs[np] = found;
                    pvs[np] = pi->vs_key;
                    pps_[np] = pi->ps_key;
                    np++;
                }
                pipe_pack[sc->draws[d].pipeline] = (uint8_t)e;
            }
            if (rc == AGX_GEN_OK && np > 0 && only_sets && (cands[ci] & 1)) {
                /* D.25: the texture bit came from bound registers alone: the textured class serves the pass only when a pipeline of the general path reads them (else the class without it) */
                for (e = 0; e < np && !packs[e]->fs_gentex && !packs[e]->fs_tex_reg1; e++)
                    ;
                if (e == np)
                    continue;
            }
            if (rc == AGX_GEN_OK && np > 0)
                break;
        }
        AGX_UNLOCK(&g->packlock);        /* an entry is never replaced while a pipeline that uses it exists: the front registers a compiled pack once per key */
        if (rc != AGX_GEN_OK || np == 0) {
            char t[600];

            if (miss_pipe >= 0) {
                const agx_scene_pipeline *pi = &sc->pipes[miss_pipe];

                snprintf(t, sizeof t, "no program pack of the pass's class for pipeline %d (vs 0x%016llx ps 0x%016llx): class tried %d%s%s, the pair is registered for the class mask 0x%x (bit c = class c; "
                         "class bits 1 texture, 2 depth, 4 indexed, 8 load); %u pipelines, %u draws in the pass (AGX UNRESOLVED(pack-lookup))", miss_pipe, (unsigned long long)pi->vs_key, (unsigned long long)pi->ps_key,
                         cands[0], ncand > 1 ? " and the same without the indexed bit" : "", "", (unsigned)agx_gen1_pack_classes(g, pi->vs_key, pi->ps_key), sc->npipes, sc->ndraws);
            } else {
                snprintf(t, sizeof t, "more than %u shader pairs in the pass (%u pipelines, %u draws)", AGX_GEN1_MAX_PIPE_PACKS, sc->npipes, sc->ndraws);
            }
            if (miss_pipe >= 0 && (agx_gg_bits() & AGX_GG_HUDDEPTH)) {   /* CSM11: the miss pipeline's depth state, to read why the HUDDEPTH fallback did not serve it */
                const agx_pso_state *ds = &sc->pipes[miss_pipe].state;
                size_t tl = strlen(t);

                snprintf(t + tl, sizeof t - tl, " [HD h%u e%u w%u s%u]", ds->have_depth, ds->depth_enable, ds->depth_write, ds->stencil_enable);
            }
            rc = g1_refuse(g, AGX_GEN_E_PSO, t);
            if (miss_draw >= 0) {                /* GG3L: a pipeline with no pack of the class: its first draw; the pack-count limit: the draw that would be the 129th pair */
                g->fail_kind = miss_pipe >= 0 ? AGX_G1F_DRAW : AGX_G1F_SPLIT;
                g->fail_draw = miss_draw;
            }
            goto done;
        }
        (void)packs[0];
        agx_gen1_config cfg = g->cfg;
        int r;

        cfg.set = g->sets_on ? g->cur_set : 0u;   /* CHAINBLOB */
        cfg.set_load = (uint32_t)g->set_load;     /* DWMCHAIN */
        r = agx_g1_build_multi(packs, np, np > 1 ? pipe_pack : NULL, sc, &cfg, g, g1_read, img, why, sizeof why);
        if (r != 0 && cfg.set != 0 && img->set_refused) {   /* the layout does not fit the set: nothing is placed, the front runs the pass alone in set 0 */
            rc = g1_refuse(g, AGX_GEN_E_NOSET, why);
            g->sst.nosets++;
            switch (img->set_why) {   /* DWMCHAIN: what dwm's refusals are made of */
            case AGX_G1_NOSET_LOAD: g->sst.nosets_load++; break;
            case AGX_G1_NOSET_REGION: g->sst.nosets_region++; break;
            case AGX_G1_NOSET_HIBASE: g->sst.nosets_hibase++; break;
            case AGX_G1_NOSET_USC: g->sst.nosets_usc++; break;
            default: g->sst.nosets_range++; break;
            }
            goto done;
        }

        if (r == 0 && g->va_rotate) { /* TLB.md (a): the same pass again with the pools behind the targets in this layout's slot */
            uint64_t start = 0, span = 0;
            const uint64_t sig = rot_sig(img, &start, &span);

            if (sig != 0 && span <= AGX_GEN1_ROT_STRIDE && start <= AGX_GEN1_ROT_BASE) {
                cfg.high_base = rot_base(g, sig);
                agx_g1_image_free(img);
                r = agx_g1_build_multi(packs, np, np > 1 ? pipe_pack : NULL, sc, &cfg, g, g1_read, img, why, sizeof why);
                g1_log(g, "gen1: CODEVA_ROTATE: the pools behind the targets (0x%llx +0x%llx in the proven layout) placed at 0x%llx (slot %u of %u, layouts seen %u)", (unsigned long long)start,
                        (unsigned long long)span, (unsigned long long)cfg.high_base, (unsigned)((cfg.high_base - AGX_GEN1_ROT_BASE) / AGX_GEN1_ROT_STRIDE), AGX_GEN1_ROT_SLOTS, (unsigned)g->rot_n);
            } else {
                g1_log(g, "gen1: CODEVA_ROTATE: not rotated (pools at 0x%llx, span 0x%llx: past the rotation region or wider than a slot)", (unsigned long long)start, (unsigned long long)span);
            }
        }

        if (r == 0 && (agx_gg_bits() & AGX_GG_MS4SPARE) && spare_on_resource(g->kmt, img)) {   /* MSLOOP4B: rebuild with the spare 1x allocation at a free range below the swapchain window */
            const uint64_t sva0 = img->pool[R_RT0].va;
            const uint64_t span = img->pool[R_RT0].mapped ? img->pool[R_RT0].mapped : img->pool[R_RT0].size;
            const uint64_t sb = spare_free_base(g->kmt, span);

            if (sb) {
                cfg.spare_va = sb;
                agx_g1_image_free(img);
                r = agx_g1_build_multi(packs, np, np > 1 ? pipe_pack : NULL, sc, &cfg, g, g1_read, img, why, sizeof why);
                g1_log(g, "gen1: MS4SPARE: the spare 1x allocation at 0x%llx +0x%llx of the layout lies on a live resource: placed at 0x%llx%s", (unsigned long long)sva0, (unsigned long long)span,
                       (unsigned long long)sb, r != 0 ? " (rebuild failed)" : "");
            }
        }

        if (r == 0) { /* POOLFIX.md: no UMD-internal pool may be mapped over a live application allocation (VidMm would remap the resource's pages to the pool without an error) */
            int hit = pool_on_resource(g->kmt, img);

            if (hit >= 0 && cfg.set != 0) {   /* CHAINBLOB: a pool of the set lies on a live resource: the pass cannot take the set (POOLFIX moves the pools of set 0 only) */
                snprintf(why, sizeof why, "CHAINBLOB: pool %s of set %u at 0x%llx +0x%x lies on a live resource: set 0", role_name[hit], (unsigned)cfg.set, (unsigned long long)img->pool[hit].va,
                         (unsigned)(img->pool[hit].mapped ? img->pool[hit].mapped : img->pool[hit].size));
                rc = g1_refuse(g, AGX_GEN_E_NOSET, why);
                g->sst.nosets++;
                g->sst.nosets_live++;
                goto done;
            }
            if (hit >= 0) {
                uint64_t start = 0, end = 0, base = 0;
                const int hit0 = hit;
                const uint64_t hva = img->pool[hit].va;
                const uint32_t hsz = img->pool[hit].mapped ? img->pool[hit].mapped : img->pool[hit].size;

                if (behind_range(img, &start, &end) && hva >= start) {
                    uint64_t span = end - start;

                    /* PERFPIPE 3 (POOLFIT): the base is searched from the top of the window down for `span` bytes, so it moved with the span of the pass (0x10008d20000 / 0x10008d10000 / 0x10008cf0000 in the
                     * dwm log: the pools of one pass overlapped the parked ones of the last, each placement freed them first and allocated, mapped and made them resident again, 3.8 pools a pass).  The
                     * span is searched in 4 MiB steps: every pass of a layout gets the same base and the keep cache hits */
                    if ((agx_gg_bits() & AGX_GG_POOLFIT) && (poolfit_parts() & 4))   /* the knob tells the parts of the bit apart (agxumd_kmt_win.c pf_part) */
                        span = (span + 0x3fffffull) & ~(uint64_t)0x3fffffull;
                    base = pool_free_base(g->kmt, (start + AGX_VIDMM_PAGE - 1) & ~(uint64_t)(AGX_VIDMM_PAGE - 1), span);
                }
                if (base) {
                    cfg.high_base = base;
                    agx_g1_image_free(img);
                    r = agx_g1_build_multi(packs, np, np > 1 ? pipe_pack : NULL, sc, &cfg, g, g1_read, img, why, sizeof why);
                    hit = r == 0 ? pool_on_resource(g->kmt, img) : -1;
                    g1_log(g, "gen1: POOLFIX: pool %s at 0x%llx +0x%x of the layout lies on a live resource (target 0x%llx): the pools behind the targets (0x%llx +0x%llx) placed at 0x%llx%s",
                           role_name[hit0], (unsigned long long)hva, (unsigned)hsz, (unsigned long long)sc->rt[0].gpu_va, (unsigned long long)start,
                           (unsigned long long)(end - start), (unsigned long long)base, r != 0 ? " (rebuild failed)" : hit >= 0 ? " (a pool still lies on a resource)" : "");
                }
                if (r == 0 && hit >= 0) {
                    snprintf(why, sizeof why, "the layout puts pool %s at 0x%llx +0x%x on a live application allocation and no free range for the pools behind the targets was found (POOLFIX.md): "
                             "VidMm would remap the resource's pages to the pool", role_name[hit], (unsigned long long)img->pool[hit].va,
                             (unsigned)(img->pool[hit].mapped ? img->pool[hit].mapped : img->pool[hit].size));
                    r = -1;
                }
            }
        }

        if (r != 0) {
            rc = g1_refuse(g, AGX_GEN_E_UNSUPPORTED, why);
            if (img->fail_kind != AGX_G1F_PASS) {        /* GG3L */
                g->fail_kind = (int)img->fail_kind;
                g->fail_draw = (int)img->fail_draw;
            }
            goto done;
        }
        if (sc->num_rt >= 1 && sc->rt[0].rtv.on && sc->rt[0].rtv.layered_n > 1u) {
            uint32_t pi, q, hwos = 0, plainos = 0;

            for (pi = 0; pi < AGX_G1_NROLE; pi++)       /* PppOs second words: 0x00190000 / 0x00180000 (unk_19 = 3) or 0x00010000 */
                for (q = 0; img->pool[pi].data && q + 4 <= img->pool[pi].size; q += 4) {
                    const uint32_t x = (uint32_t)img->pool[pi].data[q] | (uint32_t)img->pool[pi].data[q + 1] << 8 | (uint32_t)img->pool[pi].data[q + 2] << 16 | (uint32_t)img->pool[pi].data[q + 3] << 24;

                    hwos += x == 0x00190000u || x == 0x00180000u;
                    plainos += x == 0x00010000u;
                }
            g1_log(g, "gen1: LAYERED4: layered pass of %u slices: user +0x898 = %u, %u draws, load action %u, PppOs-like words with unk_19 3: %u, plain: %u", sc->rt[0].rtv.layered_n,
                   (unsigned)(img->user[0x898] | img->user[0x899] << 8), (unsigned)sc->ndraws, (unsigned)sc->rt[0].load_action, (unsigned)hwos, (unsigned)plainos);
        }
        if (agx_gen1_clearhist_bits())      /* PERF.md 11.7: which pass-program form this pass took (the gate run counts them) */
            g1_log(g, "gen1: ClearHist pass form %u (%s), target format %u", img->pass_form,
                   img->pass_form == 2 ? "history, own background colour pack" : img->pass_form ? "history" : "generic first-use", sc->rt[0].dxgi_format);
        g1_log(g, "gen1: D24BIAS probe: depth present %u format %u draws %u", sc->depth.present, sc->depth.dxgi_format, sc->ndraws);
        if (sc->depth.present && sc->ndraws) {
            float zbl = 0.0f;
            const int hz = d24_zbias(sc, &sc->draws[0], &zbl);

            g1_log(g, "gen1: D24BIAS: depth format %u, draw 0 bias %d slope %g raster %u: %s, window-depth offset %g", sc->depth.dxgi_format, sc->draws[0].pipeline != 0xffffffffu ? sc->pipes[sc->draws[0].pipeline].state.depth_bias : 0,
                   sc->draws[0].pipeline != 0xffffffffu ? (double)sc->pipes[sc->draws[0].pipeline].state.slope_scaled_depth_bias : 0.0, sc->draws[0].pipeline != 0xffffffffu ? sc->pipes[sc->draws[0].pipeline].state.have_raster : 0u, hz ? "moved to the viewport" : "kept in the entry", (double)zbl);
        }
        if (img->d0c8)
            g1_log(g, "gen1: D0C8: D0 +0xc8 / +0xcc / +0xd0 written (the +0x8 / +0xc / +0x10 words)");
        if (img->tile_tpr_x)
            g1_log(g, "gen1: TileTpr: tile-program specTPR X raised to %u (the pass's pixel programs)", img->tile_tpr_x);
    }
    if (lt1) {
        const uint64_t t = agx_query_now_ticks();

        g_agx_lat3.gen_image += t - lt1;
        lt1 = t;
    }
    /* ---- place the pools through the kmt ---- */
    if (g->sets_on) {     /* CHAINBLOB: the submission that last used this set is complete and the set is released; the other sets' passes may still run */
        if (g->sh.pre_place_set)
            g->sh.pre_place_set(g->sh.user, (int)g->cur_set);
        if (g->placed) {
            rc = g1_refuse(g, AGX_GEN_E_BUSY, "CHAINBLOB: the pool set is still placed after the pre-place hook (its previous submission did not complete)");
            goto done;
        }
    } else if (g->pre_place) {   /* PERF.md section 13 (Busy bit 1): the scene and the image were built while the previous pass ran; it must be complete and released before its pools are reused */
        g->pre_place(g->pre_place_user);
        if (g->placed) {
            rc = g1_refuse(g, AGX_GEN_E_BUSY, "a pass is still placed after the pre-place hook (the previous submission did not complete)");
            goto done;
        }
    }
    if (g->sets_on && g->sh.shared_rewrite) {     /* CHAINBLOB: a shared pool this pass would rewrite while a pass of the unsubmitted blob reads it: close the blob before anything of this pass is placed */
        static const uint8_t sroles[2] = { R_VA0, R_USC };

        for (uint32_t i = 0; i < 2; i++)
            if (img->pool[sroles[i]].present && g1_shared_dirty(g, i, &img->pool[sroles[i]]) && g->sh.shared_rewrite(g->sh.user) != 0) {
                g->sst.breaks++;
                rc = g1_refuse(g, AGX_GEN_E_BREAK, i ? "CHAINBLOB: the code pool (USC) of this pass differs from the one the blob's earlier passes read" : "CHAINBLOB: the VA0 table of this pass differs from the one the blob's earlier passes read");
                goto done;
            }
    }
    memset(&g->last, 0, sizeof g->last);
    g->shmask = 0;
    g->last.vs_key = pipe->vs_key;
    g->last.ps_key = pipe->ps_key;
    {
        const uint8_t *const order = role_order;       /* the container's segment order (py layout.roles); CAPTURE-G-GEN 10: colour targets 1..7 behind target 0 */
        const int code_same_sw = g->code_same;
        uint32_t k;
        int code_same = 1, code_pools = 0;

        for (k = 0; k < sizeof role_order; k++) {
            agx_g1_pool *pl = &img->pool[order[k]];
            agx_gen_seg *gs;
            void *cpu = NULL;
            int had, arc;

            if (!pl->present)
                continue;
            agx_dump_note("POOL role=%u va=0x%llx mapped=0x%llx size=0x%llx kind=%u written=%d lo=0x%x hi=0x%x", (unsigned)order[k], (unsigned long long)pl->va, (unsigned long long)pl->mapped, (unsigned long long)pl->size,
                          (unsigned)pl->kind, (int)pl->written, (unsigned)pl->lo, (unsigned)pl->hi);
            gs = &g->last.seg[g->last.nseg++];
            gs->va = pl->va;
            gs->size = pl->mapped;
            gs->kind = pl->kind;
            if (pl->kind == AGX_RPL_SEG_RT)
                continue;                                /* the application's memory */
            if (g->sets_on && (order[k] == R_VA0 || order[k] == R_USC)) {       /* CHAINBLOB: the shared pools, owned by the generator */
                const int sr = g1_shared_place(g, order[k] == R_USC, order[k], pl, gs);

                if (sr == -2) {                          /* a pass of the unsubmitted blob reads the table this pass would rewrite: close the blob before this pass (nothing else of it is placed yet) */
                    gs->alloc.handle = 0;
                    g1_rollback(g);
                    g->sst.breaks++;
                    rc = g1_refuse(g, AGX_GEN_E_BREAK, "CHAINBLOB: the VA0 table / code pool of this pass differs from the one the blob's earlier passes read");
                    goto done;
                }
                if (sr < 0) {
                    gs->alloc.handle = 0;
                    g1_kmt_fail_log(g, (unsigned)order[k], pl->va, pl->mapped, "alloc", AGX_KMT_E_NOSYS);
                    goto kmt_fail;
                }
                g->shmask |= 1u << (g->last.nseg - 1);
                if (order[k] == R_USC) {                 /* the program pool: CodeSame holds when nothing was written */
                    code_pools++;
                    if (sr != 0)
                        code_same = 0;
                }
                continue;
            }
            const uint64_t pa0 = lt1 ? agx_query_now_ticks() : 0;   /* PERF8 LAT3 */
            arc = agx_kmt_alloc_buffer_at(g->kmt, pl->va, pl->mapped, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &gs->alloc);
            if (pa0)
                g_agx_lat3.pl_alloc += agx_query_now_ticks() - pa0;
            if (arc != AGX_KMT_OK) {
                gs->alloc.handle = 0;
                g1_kmt_fail_log(g, (unsigned)order[k], pl->va, pl->mapped, "alloc", arc);
                goto kmt_fail;
            }
            const uint64_t pc0 = lt1 ? agx_query_now_ticks() : 0;   /* PERF8 LAT3: lock + copy */
            had = gs->alloc.held && gs->alloc.cpu;   /* PERF.md section 7: a parked pool that kept its CPU view (PoolMap) */
            {   /* PERF.md section 7 (switch AGXUMD_POOLMAP / HKLM\\SOFTWARE\\AgxUmd\\PoolMap, default 0): bit 0 = the pool's CPU view is kept across passes (parked with the allocation, agx_kmt_lock_held):
                 * one Lock2 when the allocation is first made, no Lock2 / Unlock2 pair per pool per frame; the bytes written are the same. */
                const uint64_t q0 = lt1 ? agx_query_now_ticks() : 0;
                int lrc;

                if (g_pool_map < 0)
                    g_pool_map = agx_kmt_knob("AGXUMD_POOLMAP", "PoolMap", AGXUMD_DEF_POOLMAP);
                lrc = (g_pool_map & 1) ? agx_kmt_lock_held(g->kmt, &gs->alloc, &cpu) : agx_kmt_lock(g->kmt, &gs->alloc, &cpu);
                if (lt1) {
                    g_agx_lat3.lock_ticks += agx_query_now_ticks() - q0;
                    if (!had)
                        g_agx_lat3.locks++;
                }
                if (lrc != AGX_KMT_OK || !cpu) {
                    g1_kmt_fail_log(g, (unsigned)order[k], pl->va, pl->mapped, "lock", lrc);
                    goto kmt_fail;
                }
            }
            {   /* a reused (parked) allocation is not zero. INTEGRATION.md 029 (PERF.md item 5, switch AGXUMD_POOLREUSE / PoolReuse bit 0, default on): the data is copied first and only the bytes behind
                 * it are zeroed (the same bytes as the memset of the whole mapping before the copy); bit 0 off = the old order */
                static int reuse = -1;
                const uint32_t nd_all = pl->data ? (pl->mapped < pl->size ? pl->mapped : pl->size) : 0;
                /* PERF.md section 7, PoolMap bit 1 (with bit 0): pl->data is calloc'ed and put() writes only [lo, hi), so the copy stops at hi and the rest is the zeroing below (the same bytes, no
                 * read of the zero pages). A pool the GPU only reads (pool_gpu_ro) that this role wrote last time, through the kept view, still holds zeros behind what that write left: only
                 * [0, max(now, then)) is written and named CPU-written, not the whole mapping (PIPE is mapped whole, 448 KiB) */
                const int live = (g_pool_map & 3) == 3;
                const uint32_t nd = live ? (pl->written ? (pl->hi < nd_all ? pl->hi : nd_all) : 0) : nd_all;
                const uint32_t me = 1u + order[k];
                const int ro = live && pool_gpu_ro(order[k]);
                uint64_t wlen = pl->mapped;

                const int code = order[k] == R_USC || order[k] == R_ESLV || order[k] == R_ESLF;   /* the program pools: the GPU only reads them */

                if (reuse < 0)
                    reuse = agx_kmt_knob("AGXUMD_POOLREUSE", "PoolReuse", 1);
                if (code)
                    code_pools++;
                if (code_same_sw && code && live && had && gs->alloc.code_role == me && gs->alloc.code_nd == nd && (!nd || memcmp(cpu, pl->data, nd) == 0)) {
                    /* PERF.md section 8 (CodeSame): the kept view already holds these bytes and zeros behind them (the last write of this role left [0, nd) and zeroed the rest): nothing is
                     * written, nothing is CPU-written for the clean */
                    goto pool_done;
                }
                if (code)
                    code_same = 0;
                if (ro && had && gs->alloc.wr_role == me && gs->alloc.wr_bytes <= pl->mapped) {
                    const uint64_t prev = gs->alloc.wr_bytes;

                    if (nd)
                        memcpy(cpu, pl->data, nd);
                    if (prev > nd)
                        memset((uint8_t *)cpu + nd, 0, (size_t)(prev - nd));
                    wlen = nd > prev ? nd : prev;
                } else if (reuse & 1) {
                    if (nd)
                        memcpy(cpu, pl->data, nd);
                    memset((uint8_t *)cpu + nd, 0, pl->mapped - nd);
                } else {
                    memset(cpu, 0, pl->mapped);
                    if (nd)
                        memcpy(cpu, pl->data, nd);
                }
                if (gs->alloc.held) {
                    gs->alloc.wr_role = ro ? me : 0;            /* any other role (the GPU may write a scratch pool) leaves the contents unknown */
                    gs->alloc.wr_bytes = ro ? nd : pl->mapped;
                    gs->alloc.code_role = code && live && wlen == pl->mapped ? me : 0;   /* PERF.md section 8: [0, nd) data, the rest of the mapping zero */
                    gs->alloc.code_nd = nd;
                    agx_kmt_note_written(g->kmt, gs->alloc.gpu_va, wlen);
                }
                if (lt1)
                    g_agx_lat3.pool_bytes += wlen;
            }
pool_done:
            if (pc0)
                g_agx_lat3.pl_copy += agx_query_now_ticks() - pc0;
            if (!gs->alloc.held) {
                const uint64_t q0 = lt1 ? agx_query_now_ticks() : 0;

                const int urc = agx_kmt_unlock(g->kmt, &gs->alloc);

                if (urc != AGX_KMT_OK) {
                    g1_kmt_fail_log(g, (unsigned)order[k], pl->va, pl->mapped, "unlock", urc);
                    goto kmt_fail;
                }
                if (lt1)
                    g_agx_lat3.lock_ticks += agx_query_now_ticks() - q0;
            }
        }
        g->last.code_same = code_same_sw && code_same && code_pools > 0;
    }
    if (lt1)
        g_agx_lat3.gen_place += agx_query_now_ticks() - lt1;
    g->placed = 1;
    if (g->sets_on)
        g->sst.set_passes[g->cur_set]++;
    memset(out, 0, sizeof *out);
    out->vdm_stream.va = img->pool[R_STREAM].va + 0;
    {
        uint64_t sva;

        memcpy(&sva, img->user, 8);                      /* user word +0 = stream_va */
        out->vdm_stream.va = sva;
        out->vdm_stream.size = (uint32_t)(img->pool[R_STREAM].va + img->pool[R_STREAM].mapped - sva);
    }
    out->state.va = img->pool[R_STATE].va;
    out->state.size = img->pool[R_STATE].mapped;
    out->shaders.va = img->pool[R_USC].va;
    out->shaders.size = img->pool[R_USC].mapped;
    out->bg_program_off = 0;
    out->eot_program_off = 0;
    out->utile_w = 0x20;
    out->utile_h = 0x20;
    memcpy(out->user, img->user, sizeof img->user);
    out->noatt = noatt_td;
    rc = AGX_GEN_OK;
    goto done;
kmt_fail:
    g1_rollback(g);
    rc = g1_refuse(g, AGX_GEN_E_KMT, "an allocation at a layout VA, a lock or an unlock failed; the pass memory was released");
done:
    agx_g1_image_free(img);
    free(img);
    if (sc != g->scene)
        free(sc);
    return rc;
}

/* UAV2 (PSUAVTILE by use): the read and write state words of a GPU-tiled, uncompressed one-level 2-D texture at base_va, as the pixel RW-texture D5 block builds them (g4_psuav_tex / g9_psimg_texarr), for a compute
 * dispatch that reads and writes the allocation in place instead of through the linear shadow.  0, or -1 (no format / layout) */
int agx_gen1_tiled2d_states(uint32_t dxgi, uint32_t w, uint32_t h, uint64_t base_va, uint8_t rd[32], uint8_t wr[32])
{
    const agx_fmt *f = agx_fmt_get(dxgi);
    agx_layout_in li;
    agx_layout L2;
    agx_texview v;

    memset(&li, 0, sizeof li);
    li.dim = AGX_D11_DIM_TEX2D; li.w = w; li.h = h; li.depth = 1; li.mips = 1; li.samples = 1; li.fmt = f; li.tiling = AGX_TILING_GPU;
    memset(&v, 0, sizeof v);
    v.fmt = f; v.dim = AGX_D11_DIM_TEX2D; v.samples = 1; v.res_w = w; v.res_h = h; v.levels = 1; v.layers = 1; v.srgb = -1;
    memset(rd, 0, 32);
    memset(wr, 0, 32);
    if (!f || agx_layout_make(&li, &L2) != 0 || agx_texdesc_read(&L2, base_va, 0, &v, rd) != 0 || agx_texdesc_write_tag(&L2, base_va, 0, &v, 0, 0, wr) != 0)
        return -1;
    return 0;
}

/* G7IMPLB2: offsets of the D5 RW-texture block of n textures in the window form `form` (agxumd_gen1.h) */
typedef struct psf_lay { uint32_t rd, wr, sm, tab, end, ntab; } psf_lay;
static psf_lay psf_layout(uint32_t n, uint32_t form)
{
    psf_lay L;

    memset(&L, 0, sizeof L);
    L.ntab = 4u - AGX3_PSF_DROPS(form);
    if (form & AGX3_PSF_ATOMIC) {
        L.sm = AGX_GEN1_PSUAV_TEX_D5 + 0x20u;
        L.tab = L.sm + 0x60u;
        L.end = L.tab + 0x200u + 0x20u * (n + 1u) + 0x20u;
        return L;
    }
    L.rd = (form & AGX3_PSF_WONLY) ? 0u : AGX_GEN1_PSUAV_TEX_D5 + 0x20u;
    L.wr = (form & AGX3_PSF_WONLY) ? AGX_GEN1_PSUAV_TEX_D5 + 0x20u : L.rd + 0x20u * n;
    L.sm = L.wr + 0x20u * n;
    L.end = L.sm + 0x60u;
    return L;
}

uint32_t agx_gen1_psimg_end(uint32_t n, uint32_t form)
{
    return psf_layout(n, form).end;
}

uint32_t agx_gen1_psimg_tab(uint64_t tab[4], uint64_t d5_va, uint64_t d1_entry_va, uint32_t n, uint32_t form)
{
    const psf_lay L = psf_layout(n, form);
    uint32_t i = 0;

    if (!(form & AGX3_PSF_EARLY))
        tab[i++] = d1_entry_va;
    if (form & AGX3_PSF_ATOMIC)
        tab[i++] = d5_va + L.tab;
    else {
        if (!(form & AGX3_PSF_WONLY))
            tab[i++] = d5_va + L.rd;
        tab[i++] = d5_va + L.wr;
    }
    tab[i++] = d5_va + L.sm;
    return i;
}

int agx_gen1_psuav_tex_d5(uint8_t *d5, uint32_t d5_len, uint64_t d5_va, uint64_t d1_entry_va, const agx_gen1_psuav_tex *t, uint32_t n, char *why, size_t wl)
{
    return agx_gen1_psuav_tex_d5_f(d5, d5_len, d5_va, d1_entry_va, t, n, 0, why, wl);
}

/* CAPIMPL4 P3 / G7IMPLB2: the D5 block of the pixel RW textures (agxumd_gen1.h; g4_psuav_tex, g7_psuav_* C) */
int agx_gen1_psuav_tex_d5_f(uint8_t *d5, uint32_t d5_len, uint64_t d5_va, uint64_t d1_entry_va, const agx_gen1_psuav_tex *t, uint32_t n, uint32_t form, char *why, size_t wl)
{
    static const uint64_t smp[3] = { 0x0000075b60000000ull, 0x0000071b680f0000ull, 0x00000700080f0000ull };
    const psf_lay L = psf_layout(n, form);
    const int atom = (form & AGX3_PSF_ATOMIC) != 0;
    uint64_t tab[4] = { 0, 0, 0, 0 };
    uint32_t k, nt;

    if (!d5 || !t || n == 0 || n > AGX_GEN1_PSUAV_TEX_MAX || L.end > d5_len) {
        if (why && wl)
            snprintf(why, wl, "pixel RW textures: %u textures (1..%u) need D5 +0x%x..+0x%x, the pool has 0x%x bytes", n, AGX_GEN1_PSUAV_TEX_MAX, AGX_GEN1_PSUAV_TEX_D5, L.end, d5_len);
        return -1;
    }
    nt = agx_gen1_psimg_tab(tab, d5_va, d1_entry_va, n, form);
    memcpy(d5 + AGX_GEN1_PSUAV_TEX_D5, tab, 8u * nt);
    for (k = 0; k < n; k++) {
        const agx_fmt *f = agx_fmt_get(t[k].dxgi);
        agx_layout_in li;
        agx_layout L2;
        agx_texview v;
        const uint32_t rdo = atom ? L.tab + 0x20u * (k + 1u) : L.rd + 0x20u * k, wro = atom ? L.tab + 0x200u + 0x20u * (k + 1u) : L.wr + 0x20u * k;
        const uint64_t tag = atom ? 0 : t[k].tag_va;      /* ATOMIC: uncompressed (w1 b29 / w3 b31 / tag word clear; g7_psuav_cmpx) */

        memset(&li, 0, sizeof li);
        li.dim = AGX_D11_DIM_TEX2D; li.w = t[k].width; li.h = t[k].height; li.depth = 1; li.mips = 1; li.samples = 1; li.fmt = f; li.tiling = AGX_TILING_GPU;
        memset(&v, 0, sizeof v);
        v.fmt = f; v.dim = AGX_D11_DIM_TEX2D; v.samples = 1; v.res_w = t[k].width; v.res_h = t[k].height; v.levels = 1; v.layers = 1; v.srgb = -1;
        if (!f || agx_layout_make(&li, &L2) != 0 || ((!(form & AGX3_PSF_WONLY) || atom) && agx_texdesc_read(&L2, t[k].base_va, tag, &v, d5 + rdo) != 0) ||
            agx_texdesc_write_tag(&L2, t[k].base_va, tag, &v, 0, 0, d5 + wro) != 0) {
            if (why && wl)
                snprintf(why, wl, "pixel RW texture %u (DXGI %u, %ux%u at 0x%llx): no texture state", k, t[k].dxgi, t[k].width, t[k].height, (unsigned long long)t[k].base_va);
            return -1;
        }
    }
    for (k = 0; k < 3; k++) {
        memset(d5 + L.sm + 0x20u * k, 0, 0x20);
        memcpy(d5 + L.sm + 0x20u * k, &smp[k], 8);
    }
    return 0;
}

/* G7IMPLB2 T1: layout of the typed-buffer block of n buffers: table at +0xb80, states at +0xba0, two samplers, the length table (qword 0 + n counts) */
uint32_t agx_gen1_psbuf_end(uint32_t n)
{
    return AGX_GEN1_PSUAV_TEX_D5 + 0x20u + 0x20u * n + 0x40u + 0x20u * (1u + (8u * (n + 1u) + 0x1fu) / 0x20u);
}

int agx_gen1_psbuf_d5(uint8_t *d5, uint32_t d5_len, uint64_t d5_va, const agx_gen1_psbuf *b, uint32_t n, char *why, size_t wl)
{
    static const uint64_t smp[2] = { 0x0000075b60000000ull, 0x0000071b680f0000ull };
    const uint32_t st = AGX_GEN1_PSUAV_TEX_D5 + 0x20u, sm = st + 0x20u * n, len = sm + 0x40u, end = agx_gen1_psbuf_end(n);
    const uint64_t tab[3] = { d5_va + st, d5_va + len, d5_va + sm };
    uint32_t k;

    if (!d5 || !b || n == 0 || n > AGX_GEN1_PSBUF_MAX || end > d5_len) {
        if (why && wl)
            snprintf(why, wl, "pixel typed buffers: %u buffers (1..%u) need D5 +0x%x..+0x%x, the pool has 0x%x bytes", n, AGX_GEN1_PSBUF_MAX, AGX_GEN1_PSUAV_TEX_D5, end, d5_len);
        return -1;
    }
    memcpy(d5 + AGX_GEN1_PSUAV_TEX_D5, tab, sizeof tab);
    for (k = 0; k < n; k++) {
        const uint64_t cnt = b[k].texels;

        if (agx_texdesc_buffer_read(b[k].dxgi, b[k].base_va, b[k].texels, d5 + st + 0x20u * k) != 0) {
            if (why && wl)
                snprintf(why, wl, "pixel typed buffer %u (DXGI %u, %u texels at 0x%llx): no buffer state", k, b[k].dxgi, b[k].texels, (unsigned long long)b[k].base_va);
            return -1;
        }
        memcpy(d5 + len + 8u * (k + 1u), &cnt, 8);      /* entry 0 stays 0 (U) */
    }
    for (k = 0; k < 2; k++) {
        memset(d5 + sm + 0x20u * k, 0, 0x20);
        memcpy(d5 + sm + 0x20u * k, &smp[k], 8);
    }
    return 0;
}
