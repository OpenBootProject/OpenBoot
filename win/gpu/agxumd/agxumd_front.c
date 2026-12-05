// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_front.c - see agxumd_front.h.  Portable C. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_skip.h"
#include "agxumd_front.h"
#include "agxumd_fmt.h"
#include "agxumd_dirty.h"
#include "agxumd_lat3.h"
#include "agxumd_ledger.h"
#include "agx_render_replay.h"     /* AGX_RPL_SEG_RT (INTEGRATION.md 029) */
#include "agxumd_d3d11.h"
#include "agxumd_nullpass.h"
#include "agxumd_gg.h"
#include "agxumd_msaa.h"
#include "agxumd_m2.h"

/* P9HANG.md: the shader dump's file open (fopen_s under MSVC: /W4 /WX takes C4996 for fopen) */
static FILE *dump_open(const char *path, const char *mode)
{
#ifdef _MSC_VER
    FILE *df = NULL;

    return fopen_s(&df, path, mode) == 0 ? df : NULL;
#else
    return fopen(path, mode);
#endif
}
#include "agxumd_copyblit.h"
#include "agxumd_videoblit.h"
#include "agxumd_dxbc.h"

#include "agxumd_pipe.h"
#include "agx_fbc.h"
#include "agxumd_fmt_hw.h"
#include "agxumd_layout.h"   /* agx_fill_pattern */
#include "agxumd_rtc_lock.h"

typedef struct pipe_ent {
    agx_scene_pipeline p;
    char v0[256];                      /* "" = generator v0 can draw with it, else why not */
    uint64_t implicit_key;             /* the shader key whose implicit vertex buffer the pipeline draws with (0 = none): the vertex shader's own for the alias, the template's for a compiled one */
    /* compiled pipelines keep their shaders: D3D12 puts the vertex stride in the vertex-buffer view, the compiled fetch bakes it, so a draw with another stride gets a variant compiled for it
     * (stride_variant); base_id = the application's pipeline of a variant (0 for the application's own) */
    agx_front_shader vs_sh, ps_sh;
    int keep_sh;
    uint32_t base_id;
    uint32_t bl_ntex, bl_nsmp;         /* BINDLIM: the pixel program's dense arrays: element k = register bl_tex_reg[k] / bl_smp_reg[k] (0 = not compacted: element = register) */
    uint8_t bl_tex_reg[AGX_CL_MAX_TEX], bl_smp_reg[16];
    uint32_t vt_ntex, vt_nsmp, vt_on;  /* CAPIMPL2: the vertex program samples (vt_on): element k of its arrays = register vt_tex_reg[k] / vt_smp_reg[k] */
    uint8_t vt_tex_reg[AGX_CL_MAX_TEX], vt_smp_reg[16];
    uint32_t typed_fmt[24];            /* PSTBUF: the typed buffer formats of the pixel UAV views the pipeline was made for (the stride variants re-make it with them) */
    uint32_t ps_bsz_n, ps_bsz_cell; uint8_t ps_bsz_key[4];   /* PSBUFSZ: the size table in pixel CBV cell b<ps_bsz_cell - 1> (0 = none): entry e = size of key ps_bsz_key[e] (t<n> = n, u<n> = 16 + n) (agx3c binding classes 12 / 13) */
    uint32_t ps_ro_n; uint8_t ps_ro_u[8], ps_ro_t[8];   /* PSIMGRO: read-only RW textures u<ps_ro_u[k]> compiled as the ordinary pixel texture t<ps_ro_t[k]> (agx3c binding class 11) */
    uint32_t ps_img_n, ps_img_form; uint8_t ps_img_reg[8];   /* CAPIMPL5: the pixel program's RW textures u<ps_img_reg[k]> = state element k (agx3c binding class 4) */
    uint32_t ps_uav_n, ps_uav_flags;   /* PSUAV: the pixel program's UAV buffers u<ps_uav_reg[k]> at pixel buffer slot ps_uav_slot[k] (agx3c binding class 1), flags = agx3c_result.ps_uav */
    uint8_t ps_uav_reg[8], ps_uav_slot[8];
    int ps_samples;                    /* 146: the pixel program samples a texture (1 also when unknown: a pack of the pair without a compile); a D3D11 draw of a pipeline without it records no pixel SRVs */
    int derived;                       /* D.17: generator v1 holds packs registered for this pipeline's compiled keys (p.vs_key, p.ps_key): dropped with the last pipeline of those keys */
} pipe_ent;

#define FRONT_MAX_MEM 1024u        /* D3D11On12 / DWM keep one allocation per surface and per helper buffer open */
#define FRONT_MAX_IMPLICIT 4u
typedef struct implicit_vb { uint64_t vs_key; agx_kmt_alloc a; uint32_t bytes, stride; int used; } implicit_vb;

struct agx_front {
    uint32_t *nocomp_ids;                /* TYPELESS2: resource ids of the plain render-target allocations (agx_front_nocomp_set) */
    uint32_t nocomp_n, nocomp_cap;
    uint32_t bl_ntex, bl_nsmp;           /* BINDLIM: the dense map of the last rtc_pair (copied into its pipe_ent) */
    uint32_t vt_ntex, vt_nsmp, vt_on;    /* CAPIMPL2: the vertex map of the last rtc_pair */
    uint8_t vt_tex_reg[AGX_CL_MAX_TEX], vt_smp_reg[16];
    uint32_t ps_uav_n, ps_uav_flags;     /* PSUAV: the UAV map of the last rtc_pair (copied into its pipe_ent) */
    uint32_t ps_bsz_n, ps_bsz_cell; uint8_t ps_bsz_key[4];   /* PSBUFSZ */
    uint32_t ps_ro_n; uint8_t ps_ro_u[8], ps_ro_t[8];   /* PSIMGRO */
    uint32_t ps_img_n, ps_img_form; uint8_t ps_img_reg[8];   /* CAPIMPL5: its RW textures */
    uint8_t ps_uav_reg[8], ps_uav_slot[8];
    uint8_t bl_tex_reg[AGX_CL_MAX_TEX], bl_smp_reg[16];
    uint32_t skipped_depth_only;         /* GG1: depth-only clear passes dropped so far */
    uint32_t xfmt_logged[8];             /* GG1B: (src << 16 | dst) of the cross-format byte copies already logged */
    uint32_t xfmt_n;
    uint32_t ld_draws, ld_splits, ld_passes;   /* GG3L: draws dropped / passes split / passes dropped by AGX_GG_LISTDRAW so far (printed after each ExecuteCommandLists that changed them) */
    uint32_t ld_printed[4];
    uint32_t ld_refused;                       /* QALABELS: command lists refused by the generator (counted always, printed in the LISTDRAW counter line) */
    uint32_t ld_seen[16];                /* GG3L: hashes of the refusal reasons already logged in full (once per device and reason) */
    uint32_t ld_nseen;
    uint32_t ld_keep_pass;                     /* BBDSV DROPKEEP: pass index + 1 that was kept as a clear-only pass after its draws were dropped (0 = none; reset per list / pass) */
    uint32_t skip_logged;                /* GG1: bit per once-per-device skip line (1 = depth-only clear pass dropped) */
    int executing;                       /* LINES.md: inside agx_front_execute (list errors there carry AGX_FRONT_ERR_EXEC) */
    uint32_t exec_refusals;              /* LINES.md: lists failed inside ExecuteCommandLists */
    char drop_why[64];                   /* LEDGER1.md: the form that made agx_front_execute drop its last dropped list (the first reason set wins; "" = none named) */
    agx_kmt_alloc mem[FRONT_MAX_MEM];    /* handle 0 = free */
    implicit_vb implicit[FRONT_MAX_IMPLICIT];
    uint32_t readbacks_done;
    uint32_t uploads_done;
    uint32_t copies_done, queries_done;
    uint32_t cpu_ops_done, indirect_done;   /* INTEGRATION.md 102 */
    uint32_t video_blits;           /* VIDEO.md step 2: ProcessFrames done on the CPU */
    pipe_ent **pipes;                  /* each entry is its own allocation: a pointer handed out stays valid while others are created */
    uint32_t npipes, pipecap;
    uint32_t next_variant;             /* ids of the stride variants (stride_variant), from 0xf0000000 */
    agx_kmt *kmt;
    agx_front_log_fn log;
    void *log_user;
    uint8_t *tpl, *shc;
    uint8_t *packs[AGX_GEN1_MAX_PACKS];   /* the copies of the pack images the generator v1 points into */
    size_t packlen[AGX_GEN1_MAX_PACKS];
    agx_lock lock;                     /* the pipeline registry and the registration of compiled packs: CreatePipelineState may come from several threads */
    agx_rtc *rtc;                      /* runtime compile (mode != OFF) */
    agx_cfront *cf;                    /* compute pipelines and dispatches (COMPUTE.md) */
    int rtc_mode;
    int rtc_tpl;                       /* index in packs[] of the template pack of the plain triangle class, -1 none */
    int rtc_tpl_tex;                   /* the same for the textured class (generator v2), -1 none */
    int rtc_tpl_idx;                   /* the same for the indexed class, -1 none */
    int rtc_tpl_ms[3];                 /* GG3SPEC M.2: the template packs of the MSAA classes (2x / 4x / 8x), -1 none */
    int rtc_tpl_zonly;                 /* GG2SPEC A: the same for the zonly class (no colour target, no pixel shader), -1 none */
    int rtc_tpl_vl[4];                 /* PACKS G3 / R3: the capture-derived Load templates (2-target + depth Load, array slice, 3-D plane), CAPIMPL3 P2: [3] no attachment (g4_psuav_noatt); -1 none */
    int rtc_tpl_x3;                    /* MSAA6 B1: the x3st template (class 19), -1 none */
    int rtc_tpl_msl[2];                /* G3FB I3: the 4x MSAA Load templates (Load / Store, Load / Resolve), -1 none */
    int rtc_tpl_load;                  /* the same for the plain class with a loaded colour target (agx-load), -1 none */
    int rtc_tpl_depth;                 /* the same for the plain class with a depth32_float target (agx-depth), -1 none */
    uint64_t rtc_tpl_vs;               /* its vertex shader key */
    agx_shader_cache cache;
    agx_gen *gen;
    agx_gen1 *gen1;
    int pending_gen1;                  /* the placed pass memory belongs to generator v1 (else v0) */
    uint64_t pending_fence;            /* fence of the submission whose pass memory is placed */
    uint32_t untouched_id[8], untouched_n;   /* MSAAFIX6: resources whose untouched readback was logged */
    int pending;
    struct { uint32_t num_rt, rtv[AGX_SCENE_MAX_RT], dsv, id, samples; } nullp[8];     /* the internal pipelines of clear-only passes (null_pso), by target formats */
    uint32_t nnullp;
    struct { uint32_t fmt, id; } blitp[24];                                  /* DWMCOPY.md: the internal copy pipelines (blit_pso), by destination format */
    uint32_t nblitp;
    uint32_t blit_copies;                                                     /* copies recorded as a render pass (blit_copy) */
    int batch_mode;                    /* PERF.md section 6: ComputeBatch, read at the first compute list (0 off, 1 full barrier, 2 single-launch barrier) */
    int batch_read;
    int async_mode, async_read;        /* PERF.md section 6: AsyncSubmit (0 off), read at the first ExecuteCommandLists */
    /* CHAINBLOB (UMD bit CHAINBLOB, RE-ANSWER-PERFPIPE stage 2): rotating pool sets of generator v1 and multi-pass blobs of consecutive light passes */
    int cb_async_chain;                /* the submission left in flight (async_pending) is a chained blob: its pool sets are disjoint from everything else the generator places, so the next blob may be built while it runs */
    uint32_t cb_maxlen;                /* passes per blob (UMD knob ChainLen, 2..8, default 8): a blob longer than the KMD instance's chain slots runs serially in the KMD (an instance gets 2..8 slots: its window decides) */
    int cb_on, cb_chainok;             /* the generator runs with the pool sets / the blobs carry AGX_SUBMIT_FLAGS_CHAINOK (UMD knob ChainOk, default 1) */
    uint8_t cb_state[AGX_GEN1_NSETS];  /* per set: 0 free, 1 placed and not submitted yet, 2 submitted (cb_fence) */
    uint64_t cb_fence[AGX_GEN1_NSETS];
    uint32_t cb_building;              /* passes placed in the blob that is being built (nothing of it is submitted) */
    uint32_t cb_grp;                   /* the set group of the next blob: 0 = sets 1..8, 1 = sets 9..16 (a blob is built while the one before it runs) */
    int cb_load;   /* DWMCHAIN: UMD knob ChainLoad (default 0): a Load / region-regime pass may take a pool set */
    uint32_t cb_blobs, cb_passes, cb_single, cb_stop_vao, cb_stop_nosets, cb_stop_rt, cb_fail, cb_lists;   /* statistics (log) */
    uint32_t cb_len_hist[AGX_SUBMIT_MAX_PASSES + 1u];
    int async_pending;                 /* a render submission is in flight (agx_kmt_submit_nowait): waited before the next list touches memory */
    uint64_t async_fence;
    uint32_t async_n, async_waits;     /* submissions left in flight / waits for them (log and tests) */
    /* PERF.md section 7 (compute cache scope, switch AGXUMD_COMPUTESCOPE / HKLM\\SOFTWARE\\AgxUmd\\ComputeScope, default 0; needs the 040 KMD) */
    int cscope_mode, cscope_read;
    agx_va_range cs_pend[AGX_SUBMIT_MAX_RANGES];   /* UAV allocations GPU-written by jobs whose invalidate was skipped (NO_CPU_READ): the next invalidate must cover them */
    uint32_t cs_pend_n;
    int cs_pend_all;                   /* a skipped invalidate whose writes are not known: the next invalidate is the full one */
    uint64_t tk_va[AGX_DIRTY_MAX], tk_sz[AGX_DIRTY_MAX];   /* the dirty take of the submission being built (re-added when it never reaches the kernel) */
    int tk_n;
    int tk_table;                      /* the submission being built carries a table */
    agx_va_range tk_inval[AGX_SUBMIT_MAX_RANGES];
    int rscope_read, rscope_on, rdefer_on, rdefer_swap; /* NP-S1: rdefer_swap (RenderDefer bit 1, default off) also defers swapchain-window / own-VA targets; */ /* RenderScope (INTEGRATION.md 029) and RenderDefer (PERF.md section 8), read at the first render submission of the front */
    uint32_t defer_jobs, code_same_jobs;   /* PERF.md section 8: render jobs sent with AGX_SUBMIT_FLAGS_INVAL_DEFER / AGX_SUBMIT_FLAGS_CODE_SAME */
    int busy_read, busy_bits;              /* PERF.md section 13: UMD switch Busy (AGXUMD_BUSY / HKLM\SOFTWARE\AgxUmd\Busy, default 0), read at the first ExecuteCommandLists */
    uint32_t pp_lists, pp_ovl, pp_blk_cpu, pp_blk_img;   /* PERFPIPE 1a: multi-pass lists, pass boundaries left in flight, boundaries blocked by CPU work between the passes / by a RW texture, dispatch or occlusion slot in the pass */
    uint32_t deep_jobs;                    /* PERF.md section 13 (Busy bit 1): render lists built while the previous submission was still on the GPU */
    uint32_t tk_ni;
    uint32_t cscope_tables, cscope_full;   /* compute submissions with a table / without one while the switch is on (log and tests) */
};

static implicit_vb *implicit_for_key(const agx_front *f, uint64_t key);
static agx_kmt_alloc *mem_find(agx_front *f, uint64_t va, uint64_t len);

static int skip_undrawable(agx_flist *l);
static void bind_implicit_vb(agx_flist *l);
static void stride_variant(agx_flist *l);
static void flog(const agx_front *f, const char *fmt, ...)
{
    char buf[400];
    va_list ap;

    if (!f || !f->log)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    f->log(f->log_user, buf);
}

/* LEDGER1.md: names the form a dropped list failed on, for the skip ledger (flush.list_refused_front:<slug>); the deepest site speaks first, a later call keeps it */
static void drop_why(agx_front *f, const char *fmt, ...)
{
    va_list ap;

    if (!f || f->drop_why[0])
        return;
    va_start(ap, fmt);
    vsnprintf(f->drop_why, sizeof f->drop_why, fmt, ap);
    va_end(ap);
}

/* the compute side's reason text as a short form name (the slug keeps 28 characters) */
static void drop_why_cs(agx_front *f, const char *cwhy)
{
    const char *p, *q;
    char *e;

    if ((p = strstr(cwhy, "DXGI format ")) != NULL && (q = strstr(p, "(view ")) != NULL)   /* "DXGI format %u (view %u)" (gen1 RW texture refusal); strtoul: MSVC flags sscanf (C4996) */
        drop_why(f, "cs rwtex fmt%lu view%lu", strtoul(p + 12, &e, 10), strtoul(q + 6, &e, 10));
    else if ((p = strstr(cwhy, "mapped at its VA (")) != NULL)
        drop_why(f, "cs ring va taken %ld", strtol(p + 18, &e, 10));
    else
        drop_why(f, "cs %s", cwhy);
}

/* ------------------------------------------------------------------------------------------------ */
/* the front                                                                                          */
/* ------------------------------------------------------------------------------------------------ */

static const agx_scene_pipeline *front_lookup(void *user, uint32_t id) { return agx_front_pso_find((const agx_front *)user, id); }

static void pipe_free(pipe_ent *e)
{
    if (!e)
        return;
    if (e->keep_sh) {
        agx_front_shader_free(&e->vs_sh);
        agx_front_shader_free(&e->ps_sh);
    }
    free(e);
}

static int shader_copy(const agx_front_shader *s, agx_front_shader *o)
{
    *o = *s;
    o->code = (uint8_t *)malloc(s->size ? s->size : 1);
    if (!o->code)
        return -1;
    memcpy(o->code, s->code, s->size);
    return 0;
}

/* keeps the shaders of a compiled pipeline for the stride-variant re-compile; ps NULL = the zonly class (no pixel shader): an empty ps entry (ZFIX: the copy of *NULL crashed with AGX_GG_ZONLY) */
static int keep_shaders(const agx_front_shader *vs, const agx_front_shader *ps, agx_front_shader *vo, agx_front_shader *po)
{
    if (shader_copy(vs, vo) != 0)
        return 0;
    if (!ps) {
        memset(po, 0, sizeof *po);
        return 1;
    }
    if (shader_copy(ps, po) != 0) {
        free(vo->code);
        return 0;
    }
    return 1;
}

int agx_front_test_keep_shaders(const agx_front_shader *vs, const agx_front_shader *ps, agx_front_shader *vo, agx_front_shader *po)
{
    return keep_shaders(vs, ps, vo, po);
}

static void front_pre_place(void *user);

agx_front *agx_front_create(agx_kmt *kmt, const agx_front_config *cfg)
{
    agx_front *f = (agx_front *)calloc(1, sizeof *f);
    int err = 0;

    if (!f)
        return NULL;
    f->kmt = kmt;
    f->next_variant = 0xf0000000u;
    AGX_LOCK_INIT(&f->lock);
    f->rtc_tpl = -1;
    f->rtc_tpl_tex = -1;
    f->rtc_tpl_depth = -1;
    f->rtc_tpl_idx = -1;
    f->rtc_tpl_load = -1;
    f->rtc_tpl_msl[0] = f->rtc_tpl_msl[1] = -1;
    f->rtc_tpl_x3 = -1;
    f->rtc_tpl_vl[0] = f->rtc_tpl_vl[1] = f->rtc_tpl_vl[2] = f->rtc_tpl_vl[3] = -1;
    f->rtc_tpl_zonly = -1;
    f->rtc_tpl_ms[0] = f->rtc_tpl_ms[1] = f->rtc_tpl_ms[2] = -1;
    if (cfg) {
        f->log = cfg->log;
        f->log_user = cfg->log_user;
        if (cfg->rtc_mode != AGX_RTC_MODE_OFF) {
            f->rtc = agx_rtc_create(cfg->log, cfg->log_user);
            if (!f->rtc) {
                free(f);
                return NULL;
            }
            f->rtc_mode = cfg->rtc_mode;
            if (cfg->shader_override_dir && cfg->shader_override_dir[0])
                agx_rtc_set_override_dir(f->rtc, cfg->shader_override_dir);
            if ((agx_gg_bits() & AGX_GG_SHADERCACHE) && cfg->shader_cache_dir && cfg->shader_cache_dir[0])
                (void)agx_rtc_set_disk_cache(f->rtc, cfg->shader_cache_dir, cfg->shader_cache_fallback, cfg->shader_cache_cap, NULL);
            flog(f, "front: runtime compile %s (compiler %s)", cfg->rtc_mode == AGX_RTC_MODE_ONLY ? "only" : "with pack fallback", agx_rtc_available() ? "linked" : "NOT linked: every request is refused");
        }
    }
    f->cf = agx_cfront_create(kmt, f->rtc, f->log, f->log_user);   /* a front without the generator template still compiles and runs compute */
    if (!f->cf)
        flog(f, "front: no memory for the compute side: compute pipelines are refused");
    if (cfg && cfg->packs && cfg->npacks) {
        uint32_t i;

        f->gen1 = agx_gen1_create(kmt, NULL, &err);
        if (f->gen1)   /* P9HANG round 19: another device of the process whose pool request meets this device's placed pass memory has it settled and released (agx_kmt_set_release_hook) */
            agx_kmt_set_release_hook(kmt, front_pre_place, f);
        if (!f->gen1) {
            flog(f, "front: generator v1 not created (error %d)", err);
        } else {
            agx_gen1_set_pso_lookup(f->gen1, front_lookup, f);
            agx_gen1_set_log(f->gen1, f->log, f->log_user);
            if (agx_kmt_knob("AGXUMD_CODEVA_ROTATE", "CodeVaRotate", 0))
                flog(f, "front: AGXUMD_CODEVA_ROTATE on: the pools behind the render targets take a rotation slot per layout (TLB.md discriminator a)");
            if (f->cf) {
                agx_cfront_set_reader(f->cf, agx_gen1_read, f->gen1);   /* compute SRV textures read the same registered allocations */
                agx_cfront_set_writer(f->cf, agx_gen1_write, f->gen1);  /* compute RW textures are written back into them (INTEGRATION.md 026) */
            }
            for (i = 0; i < cfg->npacks; i++) {
                if (i >= AGX_GEN1_MAX_PACKS) {
                    flog(f, "front: more than %u program packs: pack %u ignored", AGX_GEN1_MAX_PACKS, i);
                    continue;
                }
                if (!cfg->packs[i].data || !cfg->packs[i].len)
                    continue;
                f->packs[i] = (uint8_t *)malloc(cfg->packs[i].len);
                if (!f->packs[i]) {
                    flog(f, "front: out of memory for program pack %u", i);
                    continue;
                }
                memcpy(f->packs[i], cfg->packs[i].data, cfg->packs[i].len);
                f->packlen[i] = cfg->packs[i].len;
                if (f->rtc && f->rtc_tpl < 0 && cfg->packs[i].vs_key == cfg->rtc_tpl_vs && cfg->packs[i].ps_key == cfg->rtc_tpl_ps)
                {
                    f->rtc_tpl = (int)i;
                    f->rtc_tpl_vs = cfg->packs[i].vs_key;
                }
                if (f->rtc && f->rtc_tpl_tex < 0 && cfg->rtc_tpl_tex_vs && cfg->packs[i].vs_key == cfg->rtc_tpl_tex_vs && cfg->packs[i].ps_key == cfg->rtc_tpl_tex_ps)
                    f->rtc_tpl_tex = (int)i;
                if (f->rtc && f->rtc_tpl_idx < 0 && cfg->rtc_tpl_idx_vs && cfg->packs[i].vs_key == cfg->rtc_tpl_idx_vs && cfg->packs[i].ps_key == cfg->rtc_tpl_idx_ps)
                    f->rtc_tpl_idx = (int)i;
                if (f->rtc && f->rtc_tpl_depth < 0 && cfg->rtc_tpl_depth_vs && cfg->packs[i].vs_key == cfg->rtc_tpl_depth_vs && cfg->packs[i].ps_key == cfg->rtc_tpl_depth_ps)
                    f->rtc_tpl_depth = (int)i;
                if (f->rtc && f->rtc_tpl_zonly < 0 && cfg->rtc_tpl_zonly_vs && cfg->packs[i].vs_key == cfg->rtc_tpl_zonly_vs && cfg->packs[i].ps_key == cfg->rtc_tpl_zonly_ps)
                    f->rtc_tpl_zonly = (int)i;
                for (unsigned mi = 0; mi < 3; mi++)
                    if (f->rtc && f->rtc_tpl_ms[mi] < 0 && cfg->rtc_tpl_ms_vs[mi] && cfg->packs[i].vs_key == cfg->rtc_tpl_ms_vs[mi] && cfg->packs[i].ps_key == cfg->rtc_tpl_ms_ps[mi])
                        f->rtc_tpl_ms[mi] = (int)i;
                for (unsigned vi = 0; vi < 4; vi++)
                    if (f->rtc && f->rtc_tpl_vl[vi] < 0 && cfg->rtc_tpl_vl_vs[vi] && cfg->packs[i].vs_key == cfg->rtc_tpl_vl_vs[vi] && cfg->packs[i].ps_key == cfg->rtc_tpl_vl_ps[vi])
                        f->rtc_tpl_vl[vi] = (int)i;
                for (unsigned li = 0; li < 2; li++)
                    if (f->rtc && f->rtc_tpl_msl[li] < 0 && cfg->rtc_tpl_msl_vs[li] && cfg->packs[i].vs_key == cfg->rtc_tpl_msl_vs[li] && cfg->packs[i].ps_key == cfg->rtc_tpl_msl_ps[li])
                        f->rtc_tpl_msl[li] = (int)i;
                if (f->rtc && f->rtc_tpl_x3 < 0 && cfg->rtc_tpl_x3_vs && cfg->packs[i].vs_key == cfg->rtc_tpl_x3_vs && cfg->packs[i].ps_key == cfg->rtc_tpl_x3_ps)
                    f->rtc_tpl_x3 = (int)i;
                if (f->rtc && f->rtc_tpl_load < 0 && cfg->rtc_tpl_load_vs && cfg->packs[i].vs_key == cfg->rtc_tpl_load_vs && cfg->packs[i].ps_key == cfg->rtc_tpl_load_ps)
                    f->rtc_tpl_load = (int)i;
                if (agx_gen1_add_pack(f->gen1, cfg->packs[i].vs_key, cfg->packs[i].ps_key, f->packs[i], cfg->packs[i].len) != AGX_GEN_OK)
                    flog(f, "front: program pack %u (vs 0x%016llx ps 0x%016llx) refused: %s", i, (unsigned long long)cfg->packs[i].vs_key, (unsigned long long)cfg->packs[i].ps_key,
                         agx_gen1_reason(f->gen1));
                else
                    flog(f, "front: program pack %u registered for vs 0x%016llx ps 0x%016llx", i, (unsigned long long)cfg->packs[i].vs_key, (unsigned long long)cfg->packs[i].ps_key);
            }
        }
    }
    if (!cfg || !cfg->tpl || !cfg->tpl_len || !cfg->shc || !cfg->shc_len) {
        if (f->gen1)
            return f;                      /* generator v1 alone: no v0 template / cache, no complaint */
        flog(f, "front: no template and/or shader cache loaded (AGX UNRESOLVED(blob-source)): no shader can be created, nothing will be submitted");
        return f;
    }
    f->tpl = (uint8_t *)malloc(cfg->tpl_len);
    f->shc = (uint8_t *)malloc(cfg->shc_len);
    if (!f->tpl || !f->shc) {
        agx_front_destroy(f);
        return NULL;
    }
    memcpy(f->tpl, cfg->tpl, cfg->tpl_len);
    memcpy(f->shc, cfg->shc, cfg->shc_len);
    if (agx_shc_open(&f->cache, f->shc, cfg->shc_len) != 0) {
        flog(f, "front: the shader cache file is not a valid AGXSHC01 file (%zu bytes): generator absent", cfg->shc_len);
        return f;
    }
    f->gen = agx_gen_create(kmt, f->tpl, cfg->tpl_len, &f->cache, &err);
    if (!f->gen)
        flog(f, "front: the template is not the one the generator knows (error %d, %zu bytes): generator absent", err, cfg->tpl_len);
    else
        flog(f, "front: generator ready, %u shader cache entries", f->cache.count);
    return f;
}

void agx_front_async_counts(const agx_front *f, uint32_t *left, uint32_t *waits)
{
    if (left)
        *left = f ? f->async_n : 0;
    if (waits)
        *waits = f ? f->async_waits : 0;
}

static void cb_log(agx_front *f);

void agx_front_destroy(agx_front *f)
{
    if (!f)
        return;
    if (f->cb_blobs)                     /* CHAINBLOB: the totals of this device */
        cb_log(f);
    agx_kmt_set_release_hook(f->kmt, NULL, NULL);
    if (f->async_pending)                /* PERF.md section 6: the GPU may still read the pass memory freed below */
        (void)agx_kmt_wait_fence(f->kmt, f->async_fence);
    agx_cfront_destroy(f->cf);
    agx_gen_destroy(f->gen);
    agx_gen1_destroy(f->gen1);
    agx_rtc_destroy(f->rtc);               /* after generator v1: its packs point at the compiled records */
    for (uint32_t i = 0; i < FRONT_MAX_IMPLICIT; i++)
        if (f->implicit[i].used)
            (void)agx_kmt_free(f->kmt, &f->implicit[i].a);
    for (uint32_t i = 0; i < AGX_GEN1_MAX_PACKS; i++)
        free(f->packs[i]);
    for (uint32_t i = 0; i < f->npipes; i++)
        pipe_free(f->pipes[i]);
    free(f->pipes);
    AGX_LOCK_FREE(&f->lock);
    free(f->tpl);
    free(f->nocomp_ids);
    free(f->shc);
    free(f);
}

int agx_front_has_generator(const agx_front *f) { return f && f->gen; }
int agx_front_has_gen1(const agx_front *f) { return f && f->gen1; }
agx_gen1 *agx_front_gen1(agx_front *f) { return f ? f->gen1 : NULL; }
agx_rtc *agx_front_rtc(agx_front *f) { return f ? f->rtc : NULL; }
agx_gen *agx_front_gen(agx_front *f) { return f ? f->gen : NULL; }

/* ------------------------------------------------------------------------------------------------ */
/* shaders                                                                                            */
/* ------------------------------------------------------------------------------------------------ */

int agx_front_shader_create(agx_front *f, agx_shader_stage stage, const void *bytes, size_t len, agx_front_shader *out)
{
    return agx_front_shader_create_sig(f, stage, bytes, len, NULL, out);
}

/* The compile-bearing entries (DXBC -> DXIL conversion, the key derivation and the compile of a pipeline) run on the big-stack worker (agx_bigstack_run, INTEGRATION.md 152): their frames are far
 * larger than the stack the calling application thread is guaranteed to have (run 151: dwm, 0xc00000fd in __chkstk).  The caller waits; no front lock is held across the call. */
static void bigstack_note(const agx_front *f, const char *what)
{
    uint32_t jobs, fb;
    size_t peak;
    static size_t logged;
    static int first = 1;

    agx_bigstack_stats(&jobs, &fb, &peak);
    /* the first job always logs (154b: three runs without a line could not tell "worker not used" from "stack under 64 KiB"), then every 64 KiB of growth */
    if (first || peak > logged + (64u << 10) || fb) {
        first = 0;
        logged = peak;
        flog(f, "bigstack: after %s: %u jobs on the 16 MiB worker, %u inline fallbacks, deepest stack %zu KiB", what, jobs, fb, peak >> 10);
    }
}

typedef struct shader_job { agx_front *f; agx_shader_stage stage; const void *bytes; size_t len; const agx_dxbc_sigs *sigs; agx_front_shader *out; int rc; } shader_job;
static int shader_create_sig_impl(agx_front *f, agx_shader_stage stage, const void *bytes, size_t len, const agx_dxbc_sigs *sigs, agx_front_shader *out);
static void shader_job_fn(void *p)
{
    shader_job *j = (shader_job *)p;

    j->rc = shader_create_sig_impl(j->f, j->stage, j->bytes, j->len, j->sigs, j->out);
}

int agx_front_shader_create_sig(agx_front *f, agx_shader_stage stage, const void *bytes, size_t len, const agx_dxbc_sigs *sigs, agx_front_shader *out)
{
    shader_job j;

    if (!f || !bytes || !out)
        return AGX_FRONT_E_ARG;
    j.f = f; j.stage = stage; j.bytes = bytes; j.len = len; j.sigs = sigs; j.out = out; j.rc = AGX_FRONT_E_ARG;
    (void)agx_bigstack_run(shader_job_fn, &j);
    bigstack_note(f, "CreateShader");
    return j.rc;
}

/* GG5SPEC C0: DXBC -> DXIL by dxilconv for the vertex / pixel path (sigs = the stage's signatures) and, under AGX_GG_CS, the compute path (empty signatures).
 * 0 = done (converted or kept), else an AGX_FRONT_E_* with *out already freed */
static int convert_dxbc(agx_front *f, const char *sname, agx_front_shader *out, const agx_dxbc_sigs *sigs)
{
    int r;

    if (out->info.kind == AGX_SHADER_DXBC_TOKENS || out->info.kind == AGX_SHADER_DXBC_CONTAINER_DXBC) {
        /* SM4/SM5 (D3D11On12, DWM, SM5.1 apps): DXBC -> DXIL by dxilconv.dll, the rest of the chain takes DXIL */
        void *dx = NULL;
        size_t dxn = 0;
        char why[300];
        const char *orig = agx_shader_kind_str(out->info.kind);

        void *wrapped = NULL;
        size_t wrn = 0;

        /* PSINARR (LINKAGE2): a pixel input array (dcl_indexrange on the inputs) goes through the container form of dxilconv (ONE multi-row element per range), not ConvertInDriver (one row-less element per register) */
        if (out->info.kind == AGX_SHADER_DXBC_TOKENS && sigs && !strcmp(sname, "pixel") && (agx_gg_bits() & AGX_GG_PSINARR) && agx_dxbc_wrap_ps_arrays(out->code, out->size, sigs, &wrapped, &wrn) == 1) {
            flog(f, "CreateShader: pixel shader: PSINARR input array(s) converted as a container (%zu bytes)", wrn);
            r = agx_dxbc_convert(wrapped, wrn, NULL, &dx, &dxn, why, sizeof why);
            agx_dxbc_free(wrapped);
            if (r == 0) {       /* the bare program (the DXIL part), as ConvertInDriver's result is: the rest of the chain keys on that form (agxumd_rtc.c io_by_semantic) */
                size_t po = 0, pl = 0;

                if (agx_dxbc_dxil_part(dx, dxn, &po, &pl)) {
                    memmove(dx, (uint8_t *)dx + po, pl);
                    dxn = pl;
                } else {
                    flog(f, "CreateShader: pixel shader: PSINARR container result has no DXIL part, using the in-driver conversion");
                    agx_dxbc_free(dx); dx = NULL; dxn = 0;
                    r = agx_dxbc_convert(out->code, out->size, sigs, &dx, &dxn, why, sizeof why);
                }
            }
        } else
            r = agx_dxbc_convert(out->code, out->size, out->info.kind == AGX_SHADER_DXBC_TOKENS ? sigs : NULL, &dx, &dxn, why, sizeof why);
        if (r == AGX_DXBC_E_UNAVAILABLE || r == AGX_DXBC_E_ARG)
            flog(f, "CreateShader: %s shader (%s) kept as DXBC, not converted: %s", sname, orig, why);   /* the later stages refuse it with their own reason */
        else if (r != 0) {
            flog(f, "CreateShader: %s shader (%s): DXBC to DXIL conversion failed: %s", sname, orig, why);
            agx_front_shader_free(out);
            return r == AGX_DXBC_E_NOMEM ? AGX_FRONT_E_NOMEM : AGX_FRONT_E_BYTES;
        }
        else {
        free(out->code);
        out->code = (uint8_t *)dx;
        out->size = dxn;
        out->converted = 1;
        if (sigs)
            for (uint32_t k = 0; k < sigs->nout && sigs->out; k++)
            {
                if (sigs->out[k].reg < 16)
                    out->out_mask[sigs->out[k].reg] |= sigs->out[k].mask;
                if (sigs->out[k].system_value == 2u || sigs->out[k].system_value == 3u) {   /* GEOMISC: D3D10_SB_NAME_CLIP_DISTANCE / CULL_DISTANCE */
                    uint32_t m = sigs->out[k].mask, n = (m & 1u) + (m >> 1 & 1u) + (m >> 2 & 1u) + (m >> 3 & 1u);

                    if (sigs->out[k].system_value == 2u)
                        out->nclip = (uint8_t)(out->nclip + n);
                    else
                        out->ncull = (uint8_t)(out->ncull + n);
                }
            }
        if (agx_shader_classify(out->code, out->size, &out->info) != 0) {
            flog(f, "CreateShader: dxilconv returned bytes that do not classify");
            agx_front_shader_free(out);
            return AGX_FRONT_E_BYTES;
        }
        flog(f, "%s shader: %s converted by dxilconv to %s, %zu bytes", sname, orig, agx_shader_kind_str(out->info.kind), out->size);
        }
    }
    return 0;
}

static int shader_create_sig_impl(agx_front *f, agx_shader_stage stage, const void *bytes, size_t len, const agx_dxbc_sigs *sigs, agx_front_shader *out)
{
    const char *sname = stage == AGX_STAGE_VERTEX ? "vertex" : "pixel";
    const uint8_t *rec;
    uint32_t rl;
    size_t size = len, need = 0, avail = 4;
    int r;

    if (!f || !bytes || !out)
        return AGX_FRONT_E_ARG;
    memset(out, 0, sizeof *out);
    if (len == 0) {
        /* the runtime gives no length: read as much as the object itself says it has, never more */
        size = 0;
        while ((r = agx_shader_declared_size(bytes, avail, &size, &need)) == 0 && need > avail && need <= 64)
            avail = need;
        if (r != 1 || size < 8 || size > (64u << 20)) {
            const uint8_t *b = (const uint8_t *)bytes;

            char hex[2 * 32 + 1];
            size_t k, n = avail < 32 ? avail : 32;

            flog(f, "CreateShader: bytes are not a recognisable DXBC/DXIL object (declared_size rc=%d size=%zu)", r, size);

            for (k = 0; k < n; k++)
                (void)snprintf(hex + 2 * k, 3, "%02x", b[k]);
            hex[2 * n] = 0;
            flog(f, "CreateShader: %s stage, first %zu readable bytes %s", sname, n, hex);
            return AGX_FRONT_E_BYTES;
        }
    }
    out->code = (uint8_t *)malloc(size);
    if (!out->code)
        return AGX_FRONT_E_NOMEM;
    memcpy(out->code, bytes, size);
    out->size = size;
    out->stage = stage;
    if (agx_shader_classify(out->code, out->size, &out->info) != 0) {
        flog(f, "CreateShader: malformed container");
        agx_front_shader_free(out);
        return AGX_FRONT_E_BYTES;
    }
    out->key = agx_shader_key(out->code, out->size);    /* the hash is of the bytes the runtime handed over, also when they are converted below */
    if ((r = convert_dxbc(f, sname, out, sigs)) != 0)
        return r;
    /* Q8 of the design note: which form does the runtime hand a graphics driver? */
    flog(f, "%s shader: %s, %zu bytes, hash 0x%016llx", sname, agx_shader_kind_str(out->info.kind), out->size, (unsigned long long)out->key);
    {   /* P9HANG.md: AGXUMD_SHADERDUMP=<dir> writes the bytes the compiler gets (after a dxilconv conversion) once per hash as <dir>/<hash>.<vs|ps>.dxil, so a hang's
         * pipeline (the DWMH hashes are derived keys; the "vertex / pixel shader" lines name these hashes) can be compiled and replayed off the machine */
        const char *dir = getenv("AGXUMD_SHADERDUMP");
        char path[600];
        FILE *df;

        if (dir && dir[0] && snprintf(path, sizeof path, "%s/%016llx.%s.dxil", dir, (unsigned long long)out->key, stage == AGX_STAGE_VERTEX ? "vs" : "ps") < (int)sizeof path) {
            if ((df = dump_open(path, "rb")) != NULL)
                fclose(df);
            else if ((df = dump_open(path, "wb")) != NULL) {
                size_t wn = fwrite(out->code, 1, out->size, df);

                fclose(df);
                flog(f, "%s shader 0x%016llx dumped to %s (%zu bytes)", sname, (unsigned long long)out->key, path, wn);
            }
        }
    }
    if ((f->gen1 || f->rtc) && (!f->gen || agx_shc_find(&f->cache, out->key, stage == AGX_STAGE_VERTEX ? AGX_SHC_STAGE_VERTEX : AGX_SHC_STAGE_FRAGMENT, &rec, &rl) != 0))
        return AGX_FRONT_OK;               /* generator v1 / runtime compile: the key is only looked up with its pair at the draw, the compile happens with the pipeline (the hash above feeds the pack manifest) */
    if (!f->gen || agx_shc_find(&f->cache, out->key, stage == AGX_STAGE_VERTEX ? AGX_SHC_STAGE_VERTEX : AGX_SHC_STAGE_FRAGMENT, &rec, &rl) != 0) {
        flog(f, "%s shader hash 0x%016llx (%zu bytes, FNV-1a 64) is not in the shader cache%s: feed it to tests/agxumd_host/tools/agxumd_shcache.py",
             sname, (unsigned long long)out->key, out->size, f->gen ? "" : " (no generator loaded)");
        agx_front_shader_free(out);
        return AGX_FRONT_E_SHADER_UNKNOWN;
    }
    return AGX_FRONT_OK;
}

void agx_front_shader_free(agx_front_shader *s)
{
    if (!s)
        return;
    free(s->code);
    memset(s, 0, sizeof *s);
}

/* ------------------------------------------------------------------------------------------------ */
/* pipeline state                                                                                     */
/* ------------------------------------------------------------------------------------------------ */

/* the vertex of the template: position float4 at 0, colour float4 at 16 (what the VS reads), optionally uv float2 at 32; per vertex, slot 0 */
static int layout_ok(const agx_front_pso_desc *d, const char **why)
{
    int have_pos = 0, have_col = 0, have_uv = 0;

    if (!d->have_layout || !d->elem || d->nelem < 2 || d->nelem > 3) {
        *why = "the template reads exactly the vertex of the bridge triangle: position float4 at 0, colour float4 at 16 (uv float2 at 32 optional), slot 0, per vertex";
        return 0;
    }
    for (uint32_t i = 0; i < d->nelem; i++) {
        const agx_front_elem *e = &d->elem[i];

        if (e->slot != 0 || e->per_instance) {
            *why = "vertex element not in slot 0 / per instance";
            return 0;
        }
        if (e->offset == 0 && e->format == AGX_DXGI_R32G32B32A32_FLOAT && !have_pos)
            have_pos = 1;
        else if (e->offset == 16 && e->format == AGX_DXGI_R32G32B32A32_FLOAT && !have_col)
            have_col = 1;
        else if (e->offset == 32 && e->format == AGX_DXGI_R32G32_FLOAT && !have_uv)
            have_uv = 1;
        else {
            *why = "vertex element other than position float4 @0, colour float4 @16, uv float2 @32";
            return 0;
        }
    }
    if (!have_pos || !have_col) {
        *why = "vertex layout lacks position float4 @0 or colour float4 @16";
        return 0;
    }
    return 1;
}

/* D3D12 defaults of the public documentation, for a pipeline created without the state objects */
void agx_front_default_state(agx_pso_state *st)
{
    uint32_t i;

    memset(st, 0, sizeof *st);
    st->depth_enable = 1;                       /* D3D12_DEPTH_STENCIL_DESC default: depth on, write all, less */
    st->depth_write = 1;
    st->depth_func = 2;                         /* D3D12DDI_COMPARISON_FUNC_LESS */
    st->stencil_read_mask = st->stencil_write_mask = 0xff;
    st->stencil_front.func = st->stencil_back.func = 8;        /* D3D12DDI_COMPARISON_FUNC_ALWAYS */
    st->stencil_front.fail_op = st->stencil_front.depth_fail_op = st->stencil_front.pass_op = 1;   /* D3D12DDI_STENCIL_OP_KEEP */
    st->stencil_back.fail_op = st->stencil_back.depth_fail_op = st->stencil_back.pass_op = 1;
    for (i = 0; i < AGX_SCENE_MAX_RT; i++) {
        st->blend[i].src = st->blend[i].src_alpha = 2;   /* ONE */
        st->blend[i].dst = st->blend[i].dst_alpha = 1;   /* ZERO */
        st->blend[i].op = st->blend[i].op_alpha = 1;     /* ADD */
        st->blend[i].write_mask = 0xf;
    }
    st->fill_mode = 3;                          /* solid */
    st->cull_mode = 3;                          /* back */
    st->depth_clip_enable = 1;
}

/* why generator v0 cannot draw with this pipeline ("" when it can); the first reason found */
static void v0_reason(const agx_front *f, const agx_scene_pipeline *p, const agx_front_pso_desc *d, char *out, size_t cap)
{
    const char *why = "";
    const agx_pso_state *st = &p->state;

    out[0] = 0;
    if (!f->gen)
        snprintf(out, cap, "no generator (template / shader cache not loaded)");
    else if (p->num_rt != 1 || p->rtv_format[0] != AGX_DXGI_R8G8B8A8_UNORM)
        snprintf(out, cap, "the template renders one R8G8B8A8_UNORM target (num_rt %u, format %u)", p->num_rt, p->rtv_format[0]);
    else if (!d->topology_is_triangle)
        snprintf(out, cap, "the template draws triangles only");
    else if (!layout_ok(d, &why))
        snprintf(out, cap, "%s", why);
    else if (st->have_depth && (st->depth_enable || st->stencil_enable))
        snprintf(out, cap, "depth / stencil test enabled in the pipeline (AGX UNRESOLVED(depth))");
    else if (st->have_blend && (st->alpha_to_coverage || st->blend[0].enable || st->blend[0].logic_enable || st->blend[0].write_mask != 0xf))
        snprintf(out, cap, "blending / logic op / colour write mask / alpha to coverage in the pipeline (AGX UNRESOLVED(blend))");
    else if (st->have_raster && (st->fill_mode != 3 || st->depth_bias != 0 || st->slope_scaled_depth_bias != 0.0f))
        snprintf(out, cap, "rasterizer state: fill %u depth bias %d slope %g (AGX UNRESOLVED(template-raster))", st->fill_mode, st->depth_bias,
                 (double)st->slope_scaled_depth_bias);
}

static implicit_vb *implicit_for_key(const agx_front *f, uint64_t key)
{
    for (uint32_t i = 0; i < FRONT_MAX_IMPLICIT; i++)
        if (f->implicit[i].used && f->implicit[i].vs_key == key)
            return (implicit_vb *)&f->implicit[i];
    return NULL;
}

static pipe_ent *pipe_find(const agx_front *f, uint32_t id)
{
    pipe_ent *r = NULL;
    agx_lock *lk = (agx_lock *)&f->lock;

    AGX_LOCK(lk);
    for (uint32_t i = 0; i < f->npipes; i++)
        if (f->pipes[i]->p.pso_id == id)
            r = f->pipes[i];
    AGX_UNLOCK(lk);
    return r;
}

const agx_scene_pipeline *agx_front_pso_find(const agx_front *f, uint32_t id)
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    return e ? &e->p : NULL;
}

void agx_front_pso_force_ps_samples(agx_front *f, uint32_t id, int samples)
{
    pipe_ent *e = f && id ? pipe_find(f, id) : NULL;

    if (e)
        e->ps_samples = samples;
    for (uint32_t i = 0; f && !id && i < f->npipes; i++)       /* id 0: every pipeline */
        f->pipes[i]->ps_samples = samples;
}

int agx_front_pso_ps_texmap(const agx_front *f, uint32_t id, uint8_t tex_reg[AGX_CL_MAX_TEX], uint32_t *ntex, uint8_t smp_reg[16], uint32_t *nsmp)
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    if (!e || (!e->bl_ntex && !e->bl_nsmp))
        return 0;
    memcpy(tex_reg, e->bl_tex_reg, AGX_CL_MAX_TEX);
    memcpy(smp_reg, e->bl_smp_reg, sizeof e->bl_smp_reg);
    *ntex = e->bl_ntex;
    *nsmp = e->bl_nsmp;
    return 1;
}

int agx_front_pso_vs_texmap(const agx_front *f, uint32_t id, uint8_t tex_reg[AGX_CL_MAX_TEX], uint32_t *ntex, uint8_t smp_reg[16], uint32_t *nsmp)
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    if (!e || !e->vt_on)
        return 0;
    memcpy(tex_reg, e->vt_tex_reg, AGX_CL_MAX_TEX);
    memcpy(smp_reg, e->vt_smp_reg, sizeof e->vt_smp_reg);
    *ntex = e->vt_ntex;
    *nsmp = e->vt_nsmp;
    return 1;
}

int agx_front_pso_ps_uavs(const agx_front *f, uint32_t id, uint8_t reg[8], uint8_t slot[8], uint32_t *flags)
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    if (!e || !e->ps_uav_n)
        return 0;
    memcpy(reg, e->ps_uav_reg, 8);
    memcpy(slot, e->ps_uav_slot, 8);
    *flags = e->ps_uav_flags;
    return (int)e->ps_uav_n;
}

/* G7IMPLB2: the AGX3_PSF_* window form of the pipeline's RW textures (0 = the CAPIMPL5 form; also without the bit) */
uint32_t agx_front_pso_ps_imgf(const agx_front *f, uint32_t id)
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    return e ? e->ps_img_form : 0u;
}

int agx_front_pso_ps_imgs(const agx_front *f, uint32_t id, uint8_t reg[8])
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    if (!e || !e->ps_img_n)
        return 0;
    memcpy(reg, e->ps_img_reg, 8);
    return (int)e->ps_img_n;
}

int agx_front_pso_ps_roimgs(const agx_front *f, uint32_t id, uint8_t ureg[8], uint8_t treg[8])
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    if (!e || !e->ps_ro_n)
        return 0;
    memcpy(ureg, e->ps_ro_u, 8);
    memcpy(treg, e->ps_ro_t, 8);
    return (int)e->ps_ro_n;
}

int agx_front_pso_ps_bufsz(const agx_front *f, uint32_t id, uint32_t *cell, uint8_t key[4])
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    if (!e || !e->ps_bsz_cell)
        return 0;
    *cell = e->ps_bsz_cell - 1u;
    memcpy(key, e->ps_bsz_key, 4);
    return (int)e->ps_bsz_n;
}

int agx_front_pso_ps_samples(const agx_front *f, uint32_t id)
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    return e ? e->ps_samples : 1;
}

const char *agx_front_pso_v0_reason(const agx_front *f, uint32_t id)
{
    const pipe_ent *e = f ? pipe_find(f, id) : NULL;

    return e ? e->v0 : NULL;
}

/* f->lock held: drop generator v1's packs of the compiled keys (vk, pk) when no pipeline left uses them */
static void drop_orphan_packs_locked(agx_front *f, uint64_t vk, uint64_t pk)
{
    uint32_t k;

    if (!f->gen1)
        return;
    for (k = 0; k < f->npipes; k++)
        if (f->pipes[k]->derived && f->pipes[k]->p.vs_key == vk && f->pipes[k]->p.ps_key == pk)
            return;
    (void)agx_gen1_drop_packs(f->gen1, vk, pk);
}

void agx_front_pso_destroy(agx_front *f, uint32_t id)
{
    uint32_t i;

    if (!f)
        return;
    AGX_LOCK(&f->lock);
    for (i = 0; i < f->npipes;)          /* the pipeline and the stride variants made of it */
        if (f->pipes[i]->p.pso_id == id || f->pipes[i]->base_id == id) {
            pipe_ent *gone = f->pipes[i];

            f->pipes[i] = f->pipes[--f->npipes];
            if (gone->derived)               /* D.17 (098: "too many program packs registered"): the packs of a pair go with the last pipeline that uses them */
                drop_orphan_packs_locked(f, gone->p.vs_key, gone->p.ps_key);
            pipe_free(gone);
        } else
            i++;
    AGX_UNLOCK(&f->lock);
}

/* Runtime compile of the pair for this pipeline: the compile keys come from the pipeline and the signatures of the containers, the records are cached per (bytes, key), and the pack of the plain
 * triangle class is registered with generator v1 under variant keys with the compiled records in place of its own.  0 with the variant keys, or -1 with the reason logged. */
/* The four captured vertex bases export fixed sets in a fixed order; a pixel program that reads exactly the set a base exports (the template coordinate = slots 1, 2, a colour vec4 = 4 consecutive slots of one
 * location) can use the base byte for byte, anything else is linked through the general vertex mode (VARYINGS.md): the vertex outputs are the pixel program's interpolation slots, in slot order. */
static int base_matches_ps(uint32_t vs_base, const agx_rtc_prog *pp)
{
    uint32_t k, first = pp->has_tex ? 3u : 1u, n = pp->nvarying;

    if (vs_base == 1)                                   /* AGX3C_VSB_NONE */
        return n == 0 && !pp->has_tex;
    if (vs_base == 2)                                   /* AGX3C_VSB_UV */
        return n == 0 && pp->has_tex;
    if ((vs_base != 0 && vs_base != 3) || n != 4 || (vs_base == 3) != (pp->has_tex != 0))
        return 0;
    for (k = 0; k < 4; k++)
        if (pp->varying[k].mode != 0 || pp->varying[k].slot != first + k || pp->varying[k].component != k || pp->varying[k].location != pp->varying[0].location)
            return 0;
    return 1;
}

/* CAPIMPL3 P2 (AGX_GG_PSUAV): a pipeline with a pixel program that has side effects and writes no colour, no render target and no depth: the no-attachment template's class (17) */
static int noatt_pso(const agx_front_pso_desc *d, const agx_rtc_prog *pp)
{
    return d->num_rt == 0 && d->dsv_format == 0 && pp && (pp->ps_uav & 1u) && pp->nouts == 0;
}

/* BLENDHANG (BLENDHANG.md): with BLENDSRGB the first sRGB-target blend programs that read the tile ran inside a pass WITH a depth target (DirectXTK ShaderTest, one pass of 26 draws, depth
 * class): the GPU hung 3 of 3 (tk_shadertest_ctest, package 210).  Every blend pass proven on hardware has no depth target.  The depth classes of an sRGB-RTV pipeline whose program reads the tile
 * (blend_tile: only the BLENDSRGB compile can make one) are not derived: the draws of such a pass are dropped like a draw with a missing pack (the package 209 behaviour), the other classes
 * stay.  Bit clear: an sRGB blend never reads the tile (the compiler refuses it), nothing changes.  AGXUMD_BLENDSRGB_DEPTH=1 derives the classes anyway (dev-lane bisect). Depth classes: 2 depth,
 * 12 / 13 depth + Load, 14 two-target depth Load, 18 textured depth. */
#ifdef _MSC_VER
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char *name, char *buf, unsigned long size);      /* as at copylog_getenv: /W4 /WX takes C4996 for getenv */
static const char *blendhang_getenv(const char *n) { static char v[16]; return GetEnvironmentVariableA(n, v, sizeof v) > 0 ? v : NULL; }
#else
#define blendhang_getenv getenv
#endif
int agx_front_blendhang_refuses_class(const agx_front_pso_desc *d, int cls)
{
    const uint32_t fmt = d->rtv_formats[0] ? d->rtv_formats[0] : d->rtv_format;
    const char *e;

    if (cls != 2 && cls != 12 && cls != 13 && cls != 14 && cls != 18)
        return 0;
    if (fmt != AGX_DXGI_R8G8B8A8_UNORM_SRGB && fmt != AGX_DXGI_B8G8R8A8_UNORM_SRGB)
        return 0;
    e = blendhang_getenv("AGXUMD_BLENDSRGB_DEPTH");
    return !(e && e[0] == '1');
}

/* GEOMISC (CLIPCULLU): the vertex shader's SV_ClipDistance / SV_CullDistance components become two extra varyings (location 20 clip, 22 cull); the same counts go into the vertex and the pixel key
 * (the pixel program discards on them, the vertex program exports them in the pixel stage's slot order).  Always 0 (so the key is unchanged) without the bit. */
static int clip_key(const agx_front_shader *vs, agx_rtc_key *k)
{
    if (vs && (vs->nclip || vs->ncull) && vs->nclip + vs->ncull <= 8u) {
        k->nclip = vs->nclip; k->ncull = vs->ncull; k->clip_loc = 20; k->cull_loc = 22;
        if (vs->ncull && (agx_gg_bits() & AGX_GG_CULLRD))
            k->cullval_loc = 25;      /* CULLRD: 1 + 24, the raw cull values (clip-cull-distance-1) */
    }
    if (vs && (vs->ptvs_layer & 0xffu) && k->stage == AGX_RTC_PS)
        k->layer_loc = vs->ptvs_layer & 0xffu;            /* LAYERED4 GSLAYERPS: cell c is exported as location c - 1, so 1 + location = c */
    if (vs && (vs->ptvs_layer >> 8 & 0xffu) && k->stage == AGX_RTC_PS)
        k->primid_loc = vs->ptvs_layer >> 8 & 0xffu;          /* GSPOINT GSPRIMID: cell c is exported as location c - 1, so 1 + location = c */
    if (vs && vs->vpidx)      /* GEO4 */
        k->vpidx = 1;
    return 0;
}

static int rtc_pair(agx_front *f, const agx_front_pso_desc *d, const agx_front_shader *vs, const agx_front_shader *ps, uint64_t *vkey, uint64_t *pkey, int *vs_fetch, uint32_t *vs_stride, uint32_t *vs_srv, int *ps_samples,
                    uint32_t *vs_stride1, uint32_t *vs_inst1, agx_scene_vtab *vt)
{
    agx_rtc_key kv, kp;
    agx_rtc_pso rp;
    const agx_rtc_prog *pv = NULL, *pp = NULL;
    char why[300];
    uint32_t i;
    static agx_rtc_prog zero_prog;      /* all zero: the "pixel program" of a pipeline with no pixel shader */
    const int zo = ps == NULL;           /* GG2SPEC A.2 item 2: no pixel shader (a depth-only pipeline): no pixel key, no pixel compile, the vertex program takes the general mode with no pixel varyings */
    const int pts = d->topology_type == 1u && !vs->ptvs_nout;      /* GSPOINT POINTS: a point-list pipeline: the vertex program exports a point size (general mode) */

    if (d->dsv_format != 0 && !agx_gen1_zs_class(d->dsv_format)) {      /* agx-depth: the depth format is no compile key, but a pass with another depth target cannot be built */
        const char *dwhy = "";

        (void)agx_front_depth_layout(64, 64, d->dsv_format, 1, 1, NULL, NULL, &dwhy);
        agx_skip_note(AGX_SK_PSO_REFUSED);
        flog(f, "CreatePipelineState: depth-stencil format %u is refused: %s", (unsigned)d->dsv_format, dwhy && dwhy[0] ? dwhy : "only D32_FLOAT is a depth format of the generator");
        return -1;
    }
    if (!zo && d->num_rt == 0 && d->dsv_format != 0 && (agx_gg_bits() & AGX_GG_ZONLY_PS)) {
        /* GG2SPEC A.0 item 3: a depth-only draw whose pixel shader has discard / writes SV_Depth.  The compiler stores 1..8 colour targets for a pixel shader ("pixel shader with 0 render targets") and there is no template of the
         * fragment record + fragment ESL block on the zonly pack (no capture: GG2SPEC 1.3, probe P-A3); until both exist the pipeline is refused here, with its own reason, only when the support bit is set */
        flog(f, "CreatePipelineState: ZONLY_PS: a depth-only pipeline with a pixel shader needs the compiler's no-colour mode and a fragment record on the zonly template (GG2SPEC A.0 item 3, probe P-A3): refused");
        return -1;
    }
    memset(&rp, 0, sizeof rp);
    rp.num_rt = d->num_rt;
    memcpy(rp.typed_fmt, d->typed_fmt, sizeof rp.typed_fmt);      /* PSTBUF */
    rp.dsv_format = d->dsv_format;          /* CAPTURE-G-COMPILER 19: an SV_Depth output is kept only with a depth target and the depth test on (D3D's default state has it on) */
    rp.depth_enable = (d->state && d->state->have_depth) ? d->state->depth_enable : 1;
    for (i = 0; i < 8 && i < AGX_SCENE_MAX_RT; i++)
        rp.rtv_format[i] = (i == 0 && d->rtv_formats[0] == 0) ? d->rtv_format : d->rtv_formats[i];
    if (d->state && d->state->have_blend) {      /* BLEND.md: the pipeline's blend state is part of the compile key (a blending pipeline is a different pixel program) */
        const agx_pso_state *st = d->state;

        rp.blend_enable = st->blend[0].enable;
        rp.logic_enable = st->blend[0].logic_enable;
        rp.alpha_to_coverage = st->alpha_to_coverage;
        rp.blend_op = st->blend[0].op;
        rp.blend_op_alpha = st->blend[0].op_alpha;
        rp.blend_src = st->blend[0].src;
        rp.blend_dst = st->blend[0].dst;
        rp.blend_src_alpha = st->blend[0].src_alpha;
        rp.blend_dst_alpha = st->blend[0].dst_alpha;
        rp.write_mask = st->blend[0].write_mask;
        if (d->num_rt >= 1 && d->rtv_formats[0] != 0 && st->blend[0].write_mask == 0 && !st->blend[0].enable && !st->blend[0].logic_enable) {
            /* MASK0BLEND: D3D write mask 0 (write nothing) is 'not given = all channels' in the key; the no-op blend ADD src ZERO dst ONE (D3D12 numbers 1 / 2) leaves the target bytes as they are */
            rp.blend_enable = 1; rp.blend_op = rp.blend_op_alpha = 1; rp.blend_src = rp.blend_src_alpha = 1; rp.blend_dst = rp.blend_dst_alpha = 2;
        }
        for (i = 1; i < d->num_rt && i < AGX_SCENE_MAX_RT; i++) {
            const agx_scene_blend_rt *bi = st->independent_blend ? &st->blend[i] : &st->blend[0];     /* D3D11: without IndependentBlendEnable the state of target 0 is every target's */

            /* GG3B (MRT + MRTBLEND): per-target blend and write mask (the compiler's mixed epilogue); logic operations stay refused through target 0's flag */
            rp.blend_t[i].enable = bi->enable;
            rp.blend_t[i].op = bi->op;
            rp.blend_t[i].op_alpha = bi->op_alpha;
            rp.blend_t[i].src = bi->src;
            rp.blend_t[i].dst = bi->dst;
            rp.blend_t[i].src_alpha = bi->src_alpha;
            rp.blend_t[i].dst_alpha = bi->dst_alpha;
            rp.blend_t[i].write_mask = bi->write_mask;
            if (bi->write_mask == 0 && !bi->enable && !bi->logic_enable && d->rtv_formats[i] != 0) {      /* MASK0BLEND: see target 0 */
                rp.blend_t[i].enable = 1; rp.blend_t[i].op = rp.blend_t[i].op_alpha = 1; rp.blend_t[i].src = rp.blend_t[i].src_alpha = 1; rp.blend_t[i].dst = rp.blend_t[i].dst_alpha = 2;
            }
            if (bi->logic_enable)
                rp.logic_enable = 1;

        }
    }
    {                                           /* MSAAFIX3 (retired, PKG206): alpha to coverage / sample mask need the sample count and the mask */
        rp.sample_count = d->sample_count;
        rp.sample_mask = d->sample_mask;
    }
    (void)agx_rtc_pso_noalpha_blend(&rp);       /* GG1: destination alpha of a format with no alpha channel is 1 */
    agx_rtc_vs_elem lay[AGX_SCENE_MAX_ELEMS];
    uint32_t nlay = 0;
    int used_general = 0;
    int multi = 0;

    if (d->have_layout && d->elem)
        for (i = 0; i < d->nelem && i < AGX_SCENE_MAX_ELEMS; i++) {     /* every element: the key checks that each input has one (D.17) */
            lay[nlay].input_register = d->elem[i].input_register;
            lay[nlay++].offset = d->elem[i].offset;
        }
    *vs_stride = 0;
    *vs_stride1 = *vs_inst1 = 0;
    memset(vt, 0, sizeof *vt);
    if (zo) {
        memset(&kp, 0, sizeof kp);
        pp = &zero_prog;
    } else if (agx_rtc_ps_key(&rp, &kp, why, sizeof why) != 0 || clip_key(vs, &kp) || agx_rtc_get(f->rtc, ps->code, ps->size, ps->key, &kp, &pp, why, sizeof why) != 0) {
        agx_skip_note_why(AGX_SK_PSO_REFUSED, why);
        flog(f, "CreatePipelineState: runtime compile refused: %s", why);
        return -1;
    }
    /* the base capture when the pixel program reads exactly what it exports (byte-identical to the role-based path), else the general vertex mode */
    /* a stride variant (d->vb_stride, stride_variant) always takes the general vertex mode: the base captures bake 48 */
    for (i = 0; d->have_layout && d->elem && i < d->nelem && i < AGX_SCENE_MAX_ELEMS; i++)
        if (d->elem[i].slot != 0 || d->elem[i].per_instance)
            multi = 1;                           /* P9HANG round 23: the base captures read slot 0 per vertex only */
    if (vs->ptvs_nout) {                     /* GG6G2: the passthrough vertex program of a prerast final draw (its key from the cell count and the pixel program's slots) */
        agx_rtc_ps_slot psl[32];
        uint32_t np = 0, k;

        for (k = 0; k < pp->nvarying && k < 32; k++) {
            psl[np].slot = (uint32_t)pp->varying[k].slot; psl[np].location = (uint32_t)pp->varying[k].location; psl[np++].component = (uint32_t)pp->varying[k].component;
        }
        if (agx_rtc_ptvs_key(vs->ptvs_nout, psl, np, pp->has_tex, pp->tex_loc, &kv, why, sizeof why) != 0) {
            flog(f, "CreatePipelineState: passthrough vertex program refused: %s", why);
            return -1;
        }
        if (vs->ptvs_hw)
            kv.hwlayer = ((vs->ptvs_layer & 0xffu) + 1u) | vs->ptvs_hw << 8;    /* LAYERED4 GSLAYERHW: 1 + the cell, the array size n above it */
        used_general = 1;
        *vs_stride = kv.vs_stride;
    } else if (zo || pts || d->vb_stride || d->vb_tuple || multi || agx_rtc_vs_key_ex(vs->code, vs->size, d->have_layout ? lay : NULL, nlay, vs->converted ? vs->out_mask : NULL, &kv, why, sizeof why) != 0 || !base_matches_ps(kv.vs_base, pp)) {
        agx_rtc_attr_elem ae[AGX_SCENE_MAX_ELEMS];
        agx_rtc_ps_slot psl[32];
        uint32_t ne = 0, np = 0, k;
        char why2[300];

        for (k = 0; d->have_layout && d->elem && k < d->nelem && k < AGX_SCENE_MAX_ELEMS; k++) {
            ae[ne].input_register = d->elem[k].input_register; ae[ne].offset = d->elem[k].offset; ae[ne].dxgi_format = d->elem[k].format; ae[ne].slot = d->elem[k].slot;
            ae[ne].per_instance = d->elem[k].per_instance; ae[ne++].step_rate = d->elem[k].step_rate;
        }
        for (k = 0; k < pp->nvarying && k < 32; k++) {
            psl[np].slot = (uint32_t)pp->varying[k].slot; psl[np].location = (uint32_t)pp->varying[k].location; psl[np++].component = (uint32_t)pp->varying[k].component;
        }
        if (agx_rtc_vs_key_slots(vs->code, vs->size, ae, ne, d->vb_tuple ? d->vb_strides : NULL, psl, np, pp->has_tex, pp->tex_loc, &kv, why2, sizeof why2) != 0) {
            agx_skip_note_why(AGX_SK_PSO_REFUSED, why2);
            flog(f, "CreatePipelineState: runtime compile refused: %s", why2);
            return -1;
        }
        if (d->vb_stride) {
            uint32_t need = 0;

            for (k = 0; k < ne; k++) {
                uint32_t vn, vb;
                uint32_t e = ae[k].offset + (agx_rtc_vfmt(ae[k].dxgi_format, &vn, &vb) >= 0 ? vb : 4u);

                if (ae[k].slot != 0)
                    continue;                    /* the variant is of slot 0's stride */

                if (e > need)
                    need = e;
            }
            if (d->vb_stride < need || d->vb_stride > 0x7ffu) {
                agx_skip_note(AGX_SK_PSO_REFUSED);
                flog(f, "CreatePipelineState: a vertex stride of %u bytes for elements that end at byte %u is refused", d->vb_stride, need);
                return -1;
            }
            kv.vs_stride = d->vb_stride;
        }
        used_general = 1;
        *vs_stride = kv.vs_stride;
    }
    if (kv.ndefaulted)
        flog(f, "CreatePipelineState: %u vertex input%s of shader 0x%016llx %s no input-layout element: %s the D3D defaults (0, 0, 0, 1)", kv.ndefaulted, kv.ndefaulted == 1 ? "" : "s",
             (unsigned long long)vs->key, kv.ndefaulted == 1 ? "has" : "have", kv.ndefaulted == 1 ? "it reads" : "they read");
    clip_key(vs, &kv);
    if (pts && kv.vs_generic)
        kv.vs_points = 1;                  /* GSPOINT POINTS: the point size output of Apple's point primitive (a separate compile of the same shader) */
    if (agx_rtc_get(f->rtc, vs->code, vs->size, vs->key, &kv, &pv, why, sizeof why) != 0) {
        /* D.17: the vertex key next to the reason (098's one "not fetched" refusal could not be told from the log: which mode, how many inputs, which layout) */
        agx_skip_note_why(AGX_SK_PSO_REFUSED, why);
        flog(f, "CreatePipelineState: runtime compile refused: %s (vertex shader 0x%016llx: %s mode, base %u, fetch %u, %u inputs mapped, %u attributes, %u defaulted; input layout of %u elements)", why,
             (unsigned long long)vs->key, kv.vs_generic ? "general" : "base", kv.vs_base, kv.vs_fetch, kv.nvin, kv.nattr, kv.ndefaulted, d->have_layout ? d->nelem : 0);
        return -1;
    }
    for (i = 0; i < pv->nbindings; i++)
        if (pv->binding[i].cls == 2 && (pv->binding[i].reg >= AGX_CBV_NB || pv->binding[i].space != 0)) {
            agx_skip_note(AGX_SK_PSO_REFUSED);
            flog(f, "CreatePipelineState: the vertex shader reads the constant buffer b%u of space %u: the back end serves b0..b2 of space 0 (agx3_binding.h AGX3_VS_CBV_SLOTS; U8 / U9 are the first vertex / base instance), refused", pv->binding[i].reg, pv->binding[i].space);
            return -1;
        }
    if (kv.vs_tbl) {
        uint32_t used = 0, a, s;

        for (a = 0; a < kv.nattr; a++)
            used |= 1u << kv.attr_slot[a];
        for (s = 0; s < 16; s++) {
            vt->req[s] = d->vb_tuple ? d->vb_strides[s] : 0;
            if (used >> s & 1u) {
                vt->slot[vt->n] = s;
                vt->stride[vt->n] = kv.vs_slot_stride[s];
                vt->step[vt->n++] = kv.vs_slot_step[s];
            }
        }
        flog(f, "CreatePipelineState: vertex slot table: %u used slots (U0/8 = the per-draw table)", vt->n);
    }
    if (kv.slot1_mask) {
        /* P9HANG round 23: slot 1's VA travels in the CBV b2 cell (U6/8) of the vertex window: a shader that reads b2 cannot have it */
        for (i = 0; i < pv->nbindings; i++)
            if (pv->binding[i].cls == 2 && pv->binding[i].reg == 2 && pv->binding[i].space == 0) {
                agx_skip_note(AGX_SK_PSO_REFUSED);
                flog(f, "CreatePipelineState: the vertex shader reads b2 and fetches from vertex buffer slot 1 (whose VA takes the b2 cell U6/8): refused");
                return -1;
            }
        *vs_stride1 = kv.vs_stride1;
        *vs_inst1 = kv.vs_inst1;
        flog(f, "CreatePipelineState: vertex buffer slot 1: attribute mask 0x%x, stride %u, per %s (VA in U6/8)", kv.slot1_mask, kv.vs_stride1, kv.vs_inst1 ? "instance" : "vertex");
    }
    for (i = 0; i < pp->nbindings; i++)
        if (pp->binding[i].cls == 2 && (pp->binding[i].reg >= AGX_CBV_NB || pp->binding[i].space != 0)) {
            agx_skip_note(AGX_SK_PSO_REFUSED);
            flog(f, "CreatePipelineState: the pixel shader reads the constant buffer b%u of space %u: the back end serves b0..b1 of space 0 (agx3_binding.h AGX3_PS_CBV_SLOTS: U4/8 and U6/8 of the 8-word window), refused", pp->binding[i].reg, pp->binding[i].space);
            return -1;
        }
    if (used_general)
        flog(f, "CreatePipelineState: general vertex mode: %u attributes, stride %u, %u exported varying components", kv.nattr, kv.vs_stride, kv.nvary);
    *vs_fetch = (int)kv.vs_fetch;
    *ps_samples = pp->has_tex || pp->ps_gentex || pp->tex_reg1 || pp->smp_reg1 || pp->load_sampler;
    f->vt_on = f->vt_ntex = f->vt_nsmp = 0;
    if (pv->vs_tex) {          /* CAPIMPL2 (g4_vtex_* C): the vertex program samples; the draw gathers its arrays by the dense map of BINDLIM */
        for (i = 0; i < pv->nbindings; i++)
            if (pv->binding[i].cls == 0) {
                agx_skip_note(AGX_SK_PSO_REFUSED);
                flog(f, "CreatePipelineState: the vertex shader samples textures and pulls the buffer t%u (no form for both: the pulled buffer is the vertex buffer pair), refused", pv->binding[i].reg);
                return -1;
            }
        if (!pv->bl_ntex || pv->bl_ntex > AGX_CL_LO_TEX || pv->bl_nsmp + 1 > AGX_CL_LO_TEX) {
            agx_skip_note(AGX_SK_PSO_REFUSED);
            flog(f, "CreatePipelineState: the vertex shader samples %u textures with %u samplers: the vertex arrays need BINDLIM's dense map and hold %u textures, %u samplers + the Load sampler (CAPIMPL2), refused",
                 pv->bl_ntex, pv->bl_nsmp, AGX_CL_LO_TEX, AGX_CL_LO_TEX - 1);
            return -1;
        }
        f->vt_on = 1;
        f->vt_ntex = pv->bl_ntex;
        f->vt_nsmp = pv->bl_nsmp;
        memcpy(f->vt_tex_reg, pv->bl_tex_reg, sizeof f->vt_tex_reg);
        memcpy(f->vt_smp_reg, pv->bl_smp_reg, sizeof f->vt_smp_reg);
    }
    f->bl_ntex = f->bl_nsmp = 0;
    if (pp->bl_ntex > agx_cl_tex_limit() || pp->bl_nsmp > agx_cl_tex_limit()) {
        agx_skip_note(AGX_SK_PSO_REFUSED);
        flog(f, "CreatePipelineState: the pixel shader names %u textures and %u samplers: the pixel arrays hold %u of each (BINDLIM), refused", pp->bl_ntex, pp->bl_nsmp, agx_cl_tex_limit());
        return -1;
    }
    f->bl_ntex = pp->bl_ntex;
    f->bl_nsmp = pp->bl_nsmp;
    memcpy(f->bl_tex_reg, pp->bl_tex_reg, sizeof f->bl_tex_reg);
    memcpy(f->bl_smp_reg, pp->bl_smp_reg, sizeof f->bl_smp_reg);
    f->ps_uav_n = f->ps_uav_flags = 0;
    f->ps_img_n = 0;
    f->ps_ro_n = 0;
    f->ps_bsz_n = f->ps_bsz_cell = 0;
    for (i = 0; i < pp->nbindings; i++)
        if (pp->binding[i].cls == 12)      /* PSBUFSZ: the table's cell, then one class 13 per entry */
            f->ps_bsz_cell = pp->binding[i].reg + 1u;
    for (i = 0; i < pp->nbindings && f->ps_bsz_cell && f->ps_bsz_n < 4u; i++)
        if (pp->binding[i].cls == 13 && pp->binding[i].slot == f->ps_bsz_n)
            f->ps_bsz_key[f->ps_bsz_n++] = (uint8_t)(pp->binding[i].reg | (pp->binding[i].space ? 0x80u : 0u));   /* PSBUFSZ2: bit 7 = a raw / structured (bytes) query */
    for (i = 0; i < pp->nbindings && f->ps_ro_n < 8u; i++)
        if (pp->binding[i].cls == 11) {      /* PSIMGRO: u<reg> is the ordinary pixel texture t<slot> */
            f->ps_ro_u[f->ps_ro_n] = (uint8_t)pp->binding[i].reg;
            f->ps_ro_t[f->ps_ro_n++] = (uint8_t)pp->binding[i].slot;
        }
    f->ps_img_form = pp->ps_img_form;     /* G7IMPLB2 */
    for (i = 0; i < pp->nbindings && f->ps_img_n < 8u; i++)
        if (pp->binding[i].cls == 4 && pp->binding[i].slot == f->ps_img_n) {
            f->ps_img_reg[f->ps_img_n++] = (uint8_t)pp->binding[i].reg;
            f->ps_uav_flags = pp->ps_uav;
        }
    for (i = 0; i < pp->nbindings && f->ps_uav_n < 8u; i++)
        if (pp->binding[i].cls == 1 || pp->binding[i].cls == 10) {      /* S5W1: class 10 = a loaded pixel buffer SRV t<reg>, kept as 0x80 | reg */
            f->ps_uav_reg[f->ps_uav_n] = (uint8_t)(pp->binding[i].reg | (pp->binding[i].cls == 10 ? 0x80u : 0u));
            f->ps_uav_slot[f->ps_uav_n++] = (uint8_t)pp->binding[i].slot;
            f->ps_uav_flags = pp->ps_uav;
        }
    for (i = 0; i < pp->nbindings; i++)                 /* any pixel SRV / UAV / sampler binding: not provably texture-free */
        if (pp->binding[i].cls != 2 && pp->binding[i].cls != 12 && pp->binding[i].cls != 13 && !(pp->binding[i].cls == 4 && pp->ps_img))    /* CAPIMPL5: a RW texture is no SRV */
            *ps_samples = 1;
    *vs_srv = 0;
    for (i = 0; i < pv->nbindings; i++)       /* the pulled buffer of the vertex shader (cls 0 = SRV, buffer slot 0 = U0/8) */
        if (pv->binding[i].cls == 0 && pv->binding[i].slot == 0 && pv->binding[i].space == 0)
            *vs_srv = 1 + pv->binding[i].reg;
    for (i = 0; i < pv->nbindings; i++)
        if (pv->binding[i].cls == 0 && pv->binding[i].slot != 0) {
            flog(f, "CreatePipelineState: the vertex shader reads a second storage buffer (t%u): only one buffer (the pulled vertex buffer, pointer U0/8) is served in the vertex stage", pv->binding[i].reg);
            return -1;
        }
    if (*vs_srv && kv.vs_fetch) {
        flog(f, "CreatePipelineState: the vertex shader reads the buffer t%u and also fetches vertex attributes: both are the pointer U0/8 (agx3_binding.h), not served", *vs_srv - 1);
        return -1;
    }
    *vkey = vs->key ^ (agx_shader_key(&kv, agx_rtc_key_hash_len(&kv)) * 0x9e3779b97f4a7c15ull);
    *pkey = zo ? AGX_M2_ZONLY_PS_KEY : ps->key ^ (agx_shader_key(&kp, agx_rtc_key_hash_len(&kp)) * 0x9e3779b97f4a7c15ull);
    if (!f->gen1 || f->rtc_tpl < 0) {
        flog(f, "CreatePipelineState: compiled, but there is no template pack of the plain triangle class: the pipeline cannot draw");
        return 0;
    }
    /* generator v2: the pipeline-side words come from the compiler's properties and the binding contract (agxumd_pipe.h), the pack only stays the template of its scene class */
    {
        static const uint32_t base_nouts[4] = { 8, 4, 6, 10 };      /* agx3c_vs_base COL / NONE / UV / COL_UV: outputs including the 4 position components */
        agx_pipe_in pin;
        agx_pipe_out pout;
        int k, cls, ok = 0, tex_tried = 0, tex_ok = 0;
        uint32_t ms_w6 = 0;

        memset(&pin, 0, sizeof pin);
        pin.vs_record_size = (uint32_t)pv->record_size;
        pin.vs_nouts = kv.vs_generic ? 4u + kv.nvary + (kv.hwlayer ? 1u : 0u) + (kv.vs_points ? 1u : 0u) : kv.vs_base < 4 ? base_nouts[kv.vs_base] : 0;
        pin.vs_hwlayer = kv.hwlayer ? 1u : 0u;
        pin.vs_psize = kv.vs_points ? 1u : 0u;      /* GSPOINT POINTS */
        if (vs->ptvs_nout && kv.vpidx && kv.vs_generic) {      /* GEO4 VPARRAY: the passthrough vertex program's last output is the hardware viewport select; the pixel program's flat varying at location 30 is the raw index */
            pin.vs_nouts += 1u;
            pin.vs_vpslot = 1;
            for (k = 0; k < (int)pp->nvarying && k < 32; k++)
                if (pp->varying[k].location == 30)
                    pin.fs_vpread = 1;
        }
        if (kv.vs_generic && pin.vs_nouts > 7u && pin.vs_nouts <= 36u)
            pin.vs_sizes_x = (pin.vs_nouts + 1u) >> 1;      /* LINKAGE2 VSEXP: U0..U<nouts - 1> are staged; the sizes word says how many (interface-packing: U16 and above were dropped) */
        pin.vs_uni_words = (pv->nbuf > 1 || !kv.vs_fetch || kv.slot1_mask) ? AGX_PIPE_UNI_WORDS_MAX : AGX_PIPE_UNI_WORDS_MIN;
        if ((pv->nbuf > 5) || f->vt_on)
            pin.vs_uni_words = AGX_PIPE_UNI_WORDS_XL;      /* CAPIMPL2: a vertex program that samples takes the D0-table form (U0..U31 from D0 + 0xa0) */
        if (f->vt_on) {
            pin.vs_tex = 1;
            pin.vs_ntex = f->vt_ntex;
            pin.vs_nsmp = f->vt_nsmp;
        }      /* BINDLIM: a vertex CBV b3.. (slot n + 2, U10/8..) needs the 32-word window */    /* a CBV or SV_VertexID reads U2.. / U8; slot 1's VA is U6/8 (round 28) */
        pin.fs_record_size = (uint32_t)pp->record_size;
        pin.fs_uni_words = pp->nbuf > 2 || pp->ps_zero_word || pp->ps_depth_out || pp->ustage_end > 4 ? AGX_PIPE_FS_UNI_WORDS : 0;     /* CAPTURE-G-COMPILER 19: the depth frame stages U0 / U1 as the discard frame stages U0; SampleGrad stages U0..U7 */     /* a pixel CBV b<n> is buffer slot 2 + n (agx3_binding.h AGX3_PS_CBV_FIRST_SLOT); a discard program keeps the 8-word block it ran with on the M5 (018..024), without U8 since 026 */
        if (pp->nbuf > 4) {      /* BINDLIM: a pixel CBV b2.. (slot 2 + n, U8/8..) needs the 32-word window (Apple's dwm9lit form); PSUAV: a UAV in cell b2.. (without BINDLIM only a UAV gets there) */
            pin.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
            pin.fs_xl = 1;
        }
        if (pp->ps_img) {      /* CAPIMPL5: RW textures: U4..U7 = the write-state / sampler pairs, CBVs from U8/8: the 32-word window (agx3_binding.h AGX3_PS_IMG_*) */
            pin.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
            pin.fs_xl = 1;
            pin.fs_ps_img = pp->ps_img;
            pin.fs_ps_imgf = pp->ps_img_form;
        }
        pin.fs_zero_word = pp->ps_zero_word;
        {   /* P9HANG.md round 12: an empty preamble (`0e 00` at record +0x40) cuts the op610 copy from the pixel ESL end: for an override .pre always, for our own programs only with AGXUMD_FSEND=1
             * (332 gate pipelines of ours have an empty preamble and the op610 end: unchanged by default) */
            const char *fe = getenv("AGXUMD_FSEND");

            pin.fs_pre_empty = pp->record && pp->record_size >= 0x42 && pp->record[0x40] == 0x0e && pp->record[0x41] == 0 && (pp->ovr_pre || (fe && *fe == '1'));
        }
        if (pp->ovr_uni_n) {     /* P9HANG.md round 4: the shader override words for U4.. (Apple's preloaded constants): the window block carries them in its ETAB table */
            if (pp->nbuf > 2 || pp->blend_const)
                flog(f, "CreatePipelineState: the override uniform words of the pixel program are ignored: the program reads a constant buffer or the blend constant (both are U3 / U4..)");
            else {
                pin.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
                pin.fs_uni_ovr_n = pp->ovr_uni_n < AGX_PIPE_FS_OVR_UNI_MAX ? pp->ovr_uni_n : AGX_PIPE_FS_OVR_UNI_MAX;
                memcpy(pin.fs_uni_ovr, pp->ovr_uni, 4u * pin.fs_uni_ovr_n);
                flog(f, "CreatePipelineState: pixel window U0..U%u with %u override uniform words at U4.. (P9HANG.md round 4)", pin.fs_uni_ovr_n > 8 ? 31u : pin.fs_uni_ovr_n > 4 ? 11u : 7u, pin.fs_uni_ovr_n);
            }
        }
        {   /* P9HANG.md round 2: the staging size of the pixel program in its sizes word (byte 1 = ustage_end >> 3); AGXUMD_FS_STAGESZ=0 keeps the template's byte (the agx-int-133 words);
             * round 3: AGXUMD_FS_STAGESZ=1..8 raises byte 1 to at least that value (the staging-allocation bisection: the old k8 code with a larger staging size) */
            const char *e = getenv("AGXUMD_FS_STAGESZ");
            pin.fs_ustage_end = e && e[0] == '0' ? 0u : (uint32_t)pp->ustage_end;
            if (e && e[0] >= '1' && e[0] <= '8' && !e[1] && pin.fs_ustage_end < 8u * (uint32_t)(e[0] - '0'))
                pin.fs_ustage_end = 8u * (uint32_t)(e[0] - '0');
        }
        pin.fs_depth_out = pp->ps_depth_out;
        pin.fs_ms_loop = pp->ms_loop;      /* MSLOOP4 (the compiler sets it only behind the bit) */
        pin.fs_rt0_unwritten = (agx_gg_bits() & AGX_GG_MSWM0) && pp->ps_tmask && !(pp->ps_tmask & 1u) && d->num_rt >= 2 && d->rtv_formats[0] != 0;   /* MSAADEC203 */
        pin.fs_rt_cmask = ((agx_gg_bits() & AGX_GG_MRT4U) && pp->ps_tmask && (pp->ps_tmask & 1u) && d->num_rt >= 2 && d->rtv_formats[0] != 0) ? agx_gen1_mrt_cmask(d->num_rt, d->rtv_formats, pp->ps_tmask) : 0;   /* MRT4U */
        pin.fs_psuav = pp->ps_uav;
        pin.fs_nouts = pp->nouts;
        pin.fs_blend_tile = pp->blend_tile;
        if (pp->blend_tile && d->sample_count == 4 && (agx_gg_bits() & AGX_GG_MSAA) && (agx_gg_bits() & AGX_GG_MSBLW6))
            ms_w6 = 1;      /* MSBLW6: g8_ms4_blend / g8_ms4_blend3 (MSAA-DECODE.md 2.2); applied per class below: only the colour class of the 4x pipeline, not its Load / Store / Resolve helpers */
        pin.fs_write_mask = kp.write_mask;
        pin.fs_blend_const = pp->blend_const;
        pin.fs_bcwin = (agx_gg_bits() & AGX_GG_MSBCWIN) && (d->sample_count > 1 || d->num_rt <= 1) ? 1u : 0u;   /* MSBCWIN (MSAABC): msblend bc at 4x and its 1x reference; a 1x MRT pipeline keeps the r_bl_const block (test_independent_blend) */
        if (pp->blend_const && (pp->nbuf > 2 || pp->const_words)) {     /* round 28: a CBV pointer / the constant data and the blend constant are both U4..U7 */
            agx_skip_note(AGX_SK_PSO_REFUSED);
            flog(f, "CreatePipelineState: the pixel program reads a constant buffer and the blend constant (both are the pixel window U4..U7): refused");
            return -1;
        }
        pin.fs_gentex = pp->ps_gentex;
        pin.fs_has_tex = pp->has_tex;
        pin.fs_load_sampler = pp->load_sampler;
        pin.fs_tex_reg1 = pp->tex_reg1;
        pin.fs_smp_reg1 = pp->smp_reg1;
        for (k = 0; k < (int)pp->nbindings; k++)
            if (pp->binding[k].cls == 5 && pp->binding[k].reg < 64)
                pin.fs_smp_used |= 1ull << pp->binding[k].reg;
        if (!pin.fs_smp_used && pp->load_sampler > 0 && pp->load_sampler < 32)      /* no sampler binding reported: the Load sampler element is the count of samplers the program uses (agx3_binding.h), the registers behind it are null samplers */
            pin.fs_smp_used = (1u << pp->load_sampler) - 1u;
        if ((pp->bl_ntex || pp->bl_nsmp)) {
            /* BINDLIM: the arrays are in element order (the draw gathers register bl_tex_reg[k] into element k): the samplers used are elements 0..n-1, the template's register is its element */
            uint32_t q;

            pin.fs_smp_used = pp->bl_nsmp ? (1u << pp->bl_nsmp) - 1u : pin.fs_smp_used;
            for (q = 0; q < pp->bl_ntex && pp->tex_reg1; q++)
                if (pp->bl_tex_reg[q] == pp->tex_reg1 - 1u)
                    pin.fs_tex_reg1 = q + 1u;
            for (q = 0; q < pp->bl_nsmp && pp->smp_reg1; q++)
                if (pp->bl_smp_reg[q] == pp->smp_reg1 - 1u)
                    pin.fs_smp_reg1 = q + 1u;
        }
        for (k = 0; k < (int)pp->nbindings; k++)      /* section 16: the pixel constant-data buffer (binding class 6, its pixel CBV slot in reg) */
            if (pp->binding[k].cls == 6 && pp->const_words) {
                pin.fs_const_slot = pp->binding[k].reg;
                pin.fs_const_words = pp->const_words;
                memcpy(pin.fs_const_data, pp->const_data, sizeof pin.fs_const_data);
            }
        pin.fs_blend_key = kp.blend_enable || kp.write_mask;
        for (k = 1; k < 8; k++)          /* GG3B: a blended / masked target > 0 is the pipeline's own program too */
            if (kp.blend_t[k].enable || kp.blend_t[k].write_mask)
                pin.fs_blend_key = 1;
        pin.fs_nvarying = pp->nvarying < AGX_PIPE_MAX_VARYING ? pp->nvarying : AGX_PIPE_MAX_VARYING;
        /* pool-request inputs (agxumd_props.h): frame words from the compiler; the call-stack bytes of the textured class (descriptor-table sampling) are 8, of the plain class 0; the vertex program
         * always carries its 8-byte level; the interpolated input registers = varying components + 1 */
        pin.props_valid = 1;
        pin.vs_frame_words = pv->frame_words;
        pin.fs_frame_words = pp->frame_words;
        pin.vs_stack_bytes = 8;
        /* fs_info0 counts EVERY interpolated component the program reads: the compiler's list does not carry the template's coordinate varying below its first slot (slots 1 .. first-1, the textured class: 2),
         * so those are added (ub_v2_3 diagnosis: 4 listed + 2 + 1 = 7 for the textured pair, was 5) */
        {
            uint32_t lead = (pin.fs_nvarying && pp->varying[0].slot > 1) ? (uint32_t)pp->varying[0].slot - 1 : 0;

            if (!pin.fs_nvarying && pp->has_tex && !pp->ps_gentex)
                lead = 2;                    /* the coordinate varying alone (INTEGRATION.md 021) */
            pin.fs_info0 = (pin.fs_nvarying || lead) ? pin.fs_nvarying + lead + 1 : 0;
        }
        for (k = 0; k < (int)pin.fs_nvarying; k++) {
            pin.fs_varying[k].slot = pp->varying[k].slot;
            pin.fs_varying[k].location = pp->varying[k].location;
            pin.fs_varying[k].component = pp->varying[k].component;
            pin.fs_varying[k].mode = pp->varying[k].mode;
            pin.fs_varying[k].cf = pp->varying[k].cf;
        }
        AGX_LOCK(&f->lock);              /* one registration per key: an entry is never replaced under a running build */
        const int msc = !zo && d->sample_count > 1 && agx_msaa_count_ok(d->sample_count) && (agx_gg_bits() & AGX_GG_MSAA) ? (int)agx_msaa_code(d->sample_count) : -1;   /* GG3M: an MSAA pipeline has the one class of its sample count */

        int clist[14], ncl = 0, ci;

        if (msc >= 0) {                  /* G3FB I3: a 4x pipeline also gets the two Load templates' classes (10 = Load / Store, 11 = Load / Resolve) */
            clist[ncl++] = 7 + msc;
            if (msc == 1) {
                clist[ncl++] = 10;
                clist[ncl++] = 11;
                if (d->num_rt == 3 && f->rtc_tpl_x3 >= 0 && (agx_gg_bits() & AGX_GG_MSSTORE2))   /* MSAA6 B1: the three-target pipeline also gets the x3st template's class */
                    clist[ncl++] = 19;
            }
        } else if (noatt_pso(d, pp)) {   /* CAPIMPL3 P2: a pixel program with side effects, no render target and no depth: the no-attachment template's class only (g4_psuav_noatt) */
            clist[ncl++] = 17;
        } else {
            for (cls = zo ? 6 : 0; cls < (zo ? 7 : 6); cls++)
                clist[ncl++] = cls;
            if (!zo && d->num_rt == 2 && d->dsv_format)   /* PACKS G3: a 2-target pipeline with a depth target also gets the 2-target Load template's class */
                clist[ncl++] = 14;
            if (!zo && d->num_rt == 1) {   /* PACKS R3: a one-target pipeline also gets the array-slice and 3-D plane Load templates' classes */
                clist[ncl++] = 15;
                clist[ncl++] = 16;
            }
            if (!zo) {   /* GENGAP item 1: the Load template also as the depth + Load classes: 12 = class value 10, 13 = the textured one (11) */
                clist[ncl++] = 12;
                clist[ncl++] = 13;
            }
            if (!zo && (agx_gg_bits() & AGX_GG_TEXDEPTH3))   /* BBDSV TEXDEPTH3: the textured template also as the textured + depth Clear class (value 3): 18 */
                clist[ncl++] = 18;
        }
        for (ci = 0; ci < ncl; ci++) {
            cls = clist[ci];
            pin.fs_speclm = cls == 19 ? 0x10u : 0u;   /* MSAA6 B1: the x3st class */
            pin.fs_ms_w6 = (cls >= 7 && cls <= 9) || cls == 19 ? ms_w6 : 0;   /* MSBLW6: the 4x colour class only */
            /* GG2SPEC A.2 item 1: cls 6 = the zonly class (no pixel shader), the only class of such a pipeline; plain class, the textured class, the plain class with a depth32_float target, the indexed class, the loaded-target class: each when a template of it is configured;
                                          * D.24: 5 = the TEXTURED Load class (class value 9), derived from the Load template: DWM composes textured quads onto the loaded back buffer */
            int ti = cls == 18 ? f->rtc_tpl_tex : cls == 19 ? f->rtc_tpl_x3 : cls >= 14 ? f->rtc_tpl_vl[cls - 14] : cls == 0 ? f->rtc_tpl : cls == 1 ? f->rtc_tpl_tex : cls == 2 ? f->rtc_tpl_depth : cls == 3 ? f->rtc_tpl_idx : cls == 6 ? f->rtc_tpl_zonly : cls >= 12 ? f->rtc_tpl_load : cls >= 10 ? f->rtc_tpl_msl[cls - 10] : cls >= 7 ? f->rtc_tpl_ms[cls - 7] : f->rtc_tpl_load;
            const int tload = cls == 5 || cls == 13;   /* a textured class of the Load template (9, GENGAP 11) */
            const char *cname = cls == 18 ? "textured depth" : cls == 19 ? "4x x3st" : cls == 1 ? "textured" : cls == 2 ? "depth" : cls == 3 ? "indexed" : cls == 4 ? "load" : cls == 5 ? "textured load" : cls == 6 ? "zonly" : cls == 12 ? "depth load" : cls == 13 ? "textured depth load" : cls == 14 ? "2-target depth load" : cls == 15 ? "slice load" : cls == 16 ? "3-D load" : cls == 17 ? "no attachment" : cls == 10 ? "msaa load/store" : cls == 11 ? "msaa load/resolve" : cls >= 7 ? "msaa" : "plain";   /* MSAAFIX5: classes 10 / 11 are the 4x Load templates (the 193 log named them "msaa" like the colour class) */
            const uint32_t uni0 = pin.fs_uni_words;
            int r;

            if (ti < 0)
                continue;
            if (pp->blend_tile && agx_front_blendhang_refuses_class(d, cls)) {      /* BLENDHANG: an sRGB tile-read blend pipeline has no depth-pass class (the draws of such a pass are dropped like a missing pack, as in package 209) */
                flog(f, "CreatePipelineState: %s class not derived: an sRGB target blend that reads the tile in a pass with a depth target hung the GPU on hardware (BLENDHANG.md; AGXUMD_BLENDSRGB_DEPTH=1 derives it for a dev-lane bisect)", cname);
                continue;
            }
            {   /* the research notes Q2 item 2 (agx-tex8c): the pool request's stack inputs (reply ids 42 / 38) are the staging bytes, 4 x ustage_end (Apple: id 38 = id 42 = the highest staged word); AGXUMD_FSSTACK_OLD=1 = the
                 * agx-int-138 constant (8 for a textured class, 0 otherwise) */
                const char *eo = getenv("AGXUMD_FSSTACK_OLD");
                const char *es = getenv("AGXUMD_SPECTPR_OLD");
                const int old = eo && eo[0] == '1';

                pin.fs_spectpr_old = es && es[0] == '1';
                pin.fs_stack_old = (uint32_t)old;
                pin.fs_stack_bytes = agx_pipe_fs_stack_bytes((uint32_t)pp->ustage_end, cls == 1 || cls == 18 || tload, old);
            }
            pin.fs_tex_bit = tload && (pp->has_tex || pp->ps_gentex);      /* D3D11-PATH D.27: the Load template's block says 0x07 (no texture); the textured Load class samples (D.25: general-path programs too) */
            if (tload && (pp->has_tex || pp->ps_gentex))     /* D.25: a program of the general path reads its binding table there too */
                pin.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;   /* the derived block with the D5 pair: U0..U3 = the binding table at D5 +0xb80 (the textured block's moves, P: r_tex_cube), U4..U7 the pixel table */
            r = cls == 6 ? agx_gen1_add_pack_derived(f->gen1, *vkey, *pkey, f->packs[ti], f->packlen[ti], pv->record, pv->record_size, NULL, 0, &pin, &pout)
                         : cls == 5 || cls == 18 || (cls >= 12 && cls < 14) ? agx_gen1_add_pack_derived_cls(f->gen1, *vkey, *pkey, f->packs[ti], f->packlen[ti], pv->record, pv->record_size, pp->record, pp->record_size, &pin, &pout, cls == 18 ? 3 : cls == 5 ? 9 : cls - 2)
                         : agx_gen1_add_pack_derived(f->gen1, *vkey, *pkey, f->packs[ti], f->packlen[ti], pv->record, pv->record_size, pp->record, pp->record_size, &pin, &pout);
            pin.fs_uni_words = uni0;
            if (cls == 1 || tload)
                tex_tried++;
            if (r != AGX_GEN_OK) {
                if (cls != 18)           /* TEXDEPTH3: a miss of the derived class is no refusal of the pipeline */
                    agx_skip_note(AGX_SK_PSO_REFUSED);
                flog(f, "CreatePipelineState: %s template refused the derived pipeline words: %s", cname, agx_gen1_reason(f->gen1));
                continue;
            }
            if (cls == 1 || tload)
                tex_ok++;
            ok++;
            if (pin.vs_vpslot)
                flog(f, "CreatePipelineState: GEO4 viewport select: class %s outputs word 0x%x fs w4 0x%x flat %u smooth %u read %u; vs nouts %u code %u bytes nvary %u kv.vpidx %u; ps varying %u", cname, pout.vs_outputs_word, pout.fs_w4, pout.flat_comps, pout.smooth_comps, pin.fs_vpread, (unsigned)pv->nouts, (unsigned)pv->code_size, (unsigned)kv.nvary, (unsigned)kv.vpidx, (unsigned)pp->nvarying);
            if (pout.fs_sizes_b1)
                flog(f, "CreatePipelineState: pixel staging words %u: sizes byte 1 = %u (P9HANG.md round 2)", pin.fs_ustage_end, pout.fs_sizes_b1);
            flog(f, "CreatePipelineState: PppFs word 6 = %u", (unsigned)pout.fs_w6);
            if (kp.write_mask && (kp.write_mask & 15u) != 15u)
                flog(f, "CreatePipelineState: colour write mask 0x%x (D3D r1 g2 b4 a8)%s -> PppFr2 rt0_mask 0x%x (Metal order, P9HANG round 20)", kp.write_mask & 15u, kp.blend_enable ? " with blending" : "",
                     agx_gen1_hw_colour_mask(kp.write_mask & 15u));
            for (k = 1; k < 8; k++)
                if (kp.blend_t[k].enable || kp.blend_t[k].write_mask)
                    flog(f, "CreatePipelineState: render target %d: %s%s mask 0x%x (D3D) in the mixed epilogue (AGX_GG_MRTBLEND, GG3B: lldcol at the target's tile offset, store mask in the program; FR2 keeps target 0's mask)", k,
                         kp.blend_t[k].enable ? "blending" : "no blending", kp.blend_t[k].enable ? " (tile read)" : "", kp.blend_t[k].write_mask ? kp.blend_t[k].write_mask : 15u);
            if (pout.fs_end_empty)
                flog(f, "CreatePipelineState: pixel ESL end = op14763 + end (the program's preamble is empty: no op610 copy; P9HANG.md round 12, AGXUMD_FSEND_KEEP=1 keeps it)");
            if (pout.fs_sp_valid)
                flog(f, "CreatePipelineState: specTPR lo 0x%02x hi 0x%02x X %u (staging words %u, %s rule) fs_stack_bytes %u (%s)", pout.fs_sp_lo, pout.fs_sp_hi, pout.fs_sp_x, pin.fs_ustage_end, pin.fs_spectpr_old ? "OLD" : "specTPR",
                     pin.fs_stack_bytes, pin.fs_stack_old ? "OLD constant" : "4 x ustage_end");
            flog(f, "CreatePipelineState: derived (%s class): vs outputs 0x%x fs cf count %u (%u components) uniform window U0..U%u%s%s%s%s", cname, pout.vs_outputs_word,
                 pout.cf_count, pout.smooth_comps, pout.vs_uni_words - 1, pin.fs_gentex ? ", general pixel textures (arrays by register, Load sampler element set)" : "", pout.unproven ? ", UNPROVEN shape used (see M2-PREP Generator v2)" : "",
                 pout.fs_blend_win ? ", blend constant U4..U7 in the pixel window (round 28)" : pout.fs_blend_const ? ", pixel ESL block of r_bl_const (blend constant U4..U7)" : pout.fs_uni_words ? ", pixel CBV window U4..U7 (UNPROVEN: settled by g_c_fsbuf)" : "",
                 pin.fs_blend_tile ? ", blend: tile read (pass type Translucent)" : pin.fs_blend_key ? ", blend / write mask without a tile read" : "");
        }
        AGX_UNLOCK(&f->lock);
        if (!ok)
            return -1;
        if ((pp->has_tex || pp->ps_gentex) && tex_tried && !tex_ok) {
            /* round 26 (notepad 173): a pixel program that samples, with no textured class (the blend-constant D2D text pipeline: the textured / Load derivations are refused).  Its draws
             * always come with a texture, so every pass with one had no program pack of its class ("class tried 13") and the WHOLE list was refused (device removed, the notepad
             * document black).  Refused here instead: its draws are skipped (skip_undrawable) and the rest of the list runs */
            agx_skip_note(AGX_SK_PSO_REFUSED);
            flog(f, "CreatePipelineState: the pixel program samples textures but no textured class could be derived (%d tried): the pipeline is refused, its draws are skipped", tex_tried);
            return -1;
        }
    }
    return 0;
}

/* GG2SPEC A.2 item 2: a pipeline with no pixel shader is created only with the ZONLY bit, no render target and a depth format, through the compiler (a pack alone cannot serve it) and with the zonly template registered */
static int zonly_pso_ok(const agx_front *f, const agx_front_pso_desc *d)
{
    return d->num_rt == 0 && d->dsv_format != 0 && f->rtc && f->rtc_tpl_zonly >= 0;
}

typedef struct pso_job { agx_front *f; const agx_front_pso_desc *d; const agx_front_shader *vs, *ps; int rc; } pso_job;
static int pso_create_impl(agx_front *f, const agx_front_pso_desc *d, const agx_front_shader *vs, const agx_front_shader *ps);
static void pso_job_fn(void *p)
{
    pso_job *j = (pso_job *)p;

    j->rc = pso_create_impl(j->f, j->d, j->vs, j->ps);
}

int agx_front_pso_create(agx_front *f, const agx_front_pso_desc *d, const agx_front_shader *vs, const agx_front_shader *ps)
{
    pso_job j;

    if (!f || !d || !d->id || !vs || !vs->code || (ps ? !ps->code : !zonly_pso_ok(f, d)))
        return AGX_FRONT_E_ARG;
    j.f = f; j.d = d; j.vs = vs; j.ps = ps; j.rc = AGX_FRONT_E_ARG;
    (void)agx_bigstack_run(pso_job_fn, &j);
    bigstack_note(f, "CreatePipelineState");
    return j.rc;
}

/* ZNULLPS (draw_depth_only A1, ZVAL2-DECODE): a depth-only draw (0 render targets + a DSV) whose pixel shader writes colour only.  D3D drops the colour outputs of a NULL RTV, so such a pipeline is the NULL-pixel-shader
 * pipeline (the zonly class, captured: g8_depthclip_clip) when the compiled program has no SV_Depth, no discard and no UAV / side effect.  The probe compiles the shader with one NULL RTV slot (AGX3_RTF_NONE, GG3R R.2). */
static int ps_colour_only_dead(agx_front *f, const agx_front_pso_desc *d, const agx_front_shader *ps)
{
    agx_rtc_pso rp;
    agx_rtc_key kp;
    const agx_rtc_prog *pp = NULL;
    char why[300];

    memset(&rp, 0, sizeof rp);
    rp.num_rt = 1;                       /* rtv_format[0] = 0: a NULL RTV slot */
    rp.dsv_format = d->dsv_format;
    rp.depth_enable = (d->state && d->state->have_depth) ? d->state->depth_enable : 1;
    if (agx_rtc_ps_key(&rp, &kp, why, sizeof why) != 0 || agx_rtc_get(f->rtc, ps->code, ps->size, ps->key, &kp, &pp, why, sizeof why) != 0 || !pp)
        return 0;
    return !pp->ps_uav && !pp->ps_depth_out && !pp->ps_zero_word;
}

static int pso_create_impl(agx_front *f, const agx_front_pso_desc *d, const agx_front_shader *vs, const agx_front_shader *ps)
{
    pipe_ent ent;
    pipe_ent *slot;
    uint32_t i;
    int rc, compiled = 0, vs_fetch = 1, ps_samples = 1;
    uint32_t vs_srv = 0;

    agx_front_pso_desc dd;
    agx_front_elem ie[3];

    if (!f || !d || !d->id || !vs || !vs->code || (ps ? !ps->code : !zonly_pso_ok(f, d)) || d->num_rt > AGX_SCENE_MAX_RT || d->nelem > AGX_SCENE_MAX_ELEMS || (d->nelem && !d->elem))
        return AGX_FRONT_E_ARG;
    if (ps && f->rtc && d->num_rt == 0 && d->dsv_format != 0 && zonly_pso_ok(f, d) && ps_colour_only_dead(f, d, ps)) {
        flog(f, "CreatePipelineState: ZNULLPS: the pixel shader has colour outputs only (no SV_Depth / discard / UAV) and the pipeline has no render target: created as a NULL-pixel-shader depth-only pipeline");
        ps = NULL;
    }
    memset(&ent, 0, sizeof ent);
    ent.p.vs_key = vs->key;
    ent.p.ps_key = ps ? ps->key : 0;
    if (f->rtc) {
        uint64_t vk = 0, pk = 0;

        if (rtc_pair(f, d, vs, ps, &vk, &pk, &vs_fetch, &ent.p.vs_stride, &vs_srv, &ps_samples, &ent.p.vs_stride1, &ent.p.vs_inst1, &ent.p.vt) == 0) {
            ent.p.vs_srv = vs_srv;
            ent.p.vs_no_fetch = vs_fetch ? 0u : 1u;
            ent.p.vs_key = vk;
            ent.p.ps_key = pk;
            compiled = 1;
        } else if (!ps || f->rtc_mode == AGX_RTC_MODE_ONLY || ((!f->gen1 || !agx_gen1_has_pack(f->gen1, vs->key, ps->key)) && !f->gen)) {
            flog(f, "CreatePipelineState: %s: the pipeline is not created", f->rtc_mode == AGX_RTC_MODE_ONLY ? "no fallback in compile-only mode" : "no program pack and no shader cache entry to fall back to");
            return AGX_FRONT_E_NO_SHADER;
        } else {
            flog(f, "CreatePipelineState: falling back to the program pack of the pair (vs 0x%016llx ps 0x%016llx)", (unsigned long long)vs->key, (unsigned long long)ps->key);
        }
    }
    /* The pack's class insists on one 48-byte-stride vertex buffer in slot 0 (generator v1, py build.py Plan).  The alias draws from it; a COMPILED SV_VertexID shader does not read it, but the
     * class still needs it: the template's implicit buffer is bound as a plain filler (AGX UNRESOLVED(no-vertex-buffer-class)). */
    ent.implicit_key = implicit_for_key(f, compiled ? f->rtc_tpl_vs : vs->key) && !d->have_layout && !(compiled && !vs_fetch) ? (compiled ? f->rtc_tpl_vs : vs->key) : 0;
    if (ent.implicit_key) {      /* the template vertex layout of the implicit vertex buffer */
        memset(ie, 0, sizeof ie);
        ie[0].offset = 0;  ie[0].format = AGX_DXGI_R32G32B32A32_FLOAT; ie[0].input_register = 0;
        ie[1].offset = 16; ie[1].format = AGX_DXGI_R32G32B32A32_FLOAT; ie[1].input_register = 1;
        ie[2].offset = 32; ie[2].format = AGX_DXGI_R32G32_FLOAT;       ie[2].input_register = 2;
        dd = *d;
        dd.have_layout = 1;
        dd.nelem = 3;
        dd.elem = ie;
        d = &dd;
    }
    ent.ps_samples = ps_samples;
    ent.ps_uav_n = compiled ? f->ps_uav_n : 0;
    ent.ps_ro_n = compiled ? f->ps_ro_n : 0;
    ent.ps_bsz_n = compiled ? f->ps_bsz_n : 0;
    ent.ps_bsz_cell = compiled ? f->ps_bsz_cell : 0;
    memcpy(ent.ps_bsz_key, f->ps_bsz_key, sizeof ent.ps_bsz_key);
    memcpy(ent.ps_ro_u, f->ps_ro_u, sizeof ent.ps_ro_u);
    memcpy(ent.ps_ro_t, f->ps_ro_t, sizeof ent.ps_ro_t);
    ent.ps_img_n = compiled ? f->ps_img_n : 0;
    ent.ps_img_form = compiled ? f->ps_img_form : 0;
    memcpy(ent.ps_img_reg, f->ps_img_reg, sizeof ent.ps_img_reg);
    ent.ps_uav_flags = f->ps_uav_flags;
    memcpy(ent.ps_uav_reg, f->ps_uav_reg, sizeof ent.ps_uav_reg);
    memcpy(ent.ps_uav_slot, f->ps_uav_slot, sizeof ent.ps_uav_slot);
    ent.bl_ntex = compiled ? f->bl_ntex : 0;
    ent.vt_on = compiled ? f->vt_on : 0;
    ent.vt_ntex = f->vt_ntex;
    ent.vt_nsmp = f->vt_nsmp;
    memcpy(ent.vt_tex_reg, f->vt_tex_reg, sizeof ent.vt_tex_reg);
    memcpy(ent.vt_smp_reg, f->vt_smp_reg, sizeof ent.vt_smp_reg);
    ent.bl_nsmp = compiled ? f->bl_nsmp : 0;
    memcpy(ent.bl_tex_reg, f->bl_tex_reg, sizeof ent.bl_tex_reg);
    memcpy(ent.bl_smp_reg, f->bl_smp_reg, sizeof ent.bl_smp_reg);
    ent.p.pso_id = d->id;
    ent.p.topology_type = d->topology_type ? d->topology_type : (d->topology_is_triangle ? 3u : 0u);
    ent.p.num_rt = d->num_rt;
    for (i = 0; i < d->num_rt; i++)
        ent.p.rtv_format[i] = (i == 0 && d->rtv_formats[0] == 0) ? d->rtv_format : d->rtv_formats[i];
    ent.p.dsv_format = d->dsv_format;
    ent.p.sample_mask = d->sample_mask;
    ent.p.sample_count = d->sample_count;
    memcpy(ent.typed_fmt, d->typed_fmt, sizeof ent.typed_fmt);      /* PSTBUF: kept for the stride variants */
    ent.p.nelem = d->nelem;
    for (i = 0; i < d->nelem; i++) {
        ent.p.elem[i].input_register = d->elem[i].input_register;
        ent.p.elem[i].slot = d->elem[i].slot;
        ent.p.elem[i].offset = d->elem[i].offset;
        ent.p.elem[i].dxgi_format = d->elem[i].format;
        ent.p.elem[i].per_instance = d->elem[i].per_instance;
        ent.p.elem[i].step_rate = d->elem[i].step_rate;
    }
    if (d->state)
        ent.p.state = *d->state;
    else
        agx_front_default_state(&ent.p.state);
    v0_reason(f, &ent.p, d, ent.v0, sizeof ent.v0);
    if (compiled && !ent.v0[0])
        snprintf(ent.v0, sizeof ent.v0, "the shaders are compiled at run time: only generator v1 draws them");
    if (!ent.v0[0] && ent.p.state.have_raster && (ent.p.state.cull_mode != 1 || ent.p.state.front_ccw || !ent.p.state.depth_clip_enable))
        flog(f, "CreatePipelineState: note: cull mode %u / front face %s / depth clip %u are not applied: the template draws with its own cull state (AGX UNRESOLVED(template-cull))",
             ent.p.state.cull_mode, ent.p.state.front_ccw ? "ccw" : "cw", ent.p.state.depth_clip_enable);
    if (ent.v0[0] && f->gen && !compiled)
        flog(f, "CreatePipelineState: generator v0 cannot draw with this pipeline (%s); it is kept, a list that draws with it is refused at Execute", ent.v0);
    if (!ent.v0[0]) {
        rc = agx_gen_register_pso(f->gen, d->id, vs->code, vs->size, ps->code, ps->size);
        if (rc != AGX_GEN_OK) {
            agx_skip_note(AGX_SK_PSO_REFUSED);
            flog(f, "CreatePipelineState: generator refused the shaders (%d): %s", rc, agx_gen_reason(f->gen));
            if (compiled) {                  /* the packs rtc_pair registered have no pipeline */
                AGX_LOCK(&f->lock);
                drop_orphan_packs_locked(f, ent.p.vs_key, ent.p.ps_key);
                AGX_UNLOCK(&f->lock);
            }
            return AGX_FRONT_E_SHADER_UNKNOWN;
        }
    }
    AGX_LOCK(&f->lock);
    slot = NULL;
    for (i = 0; i < f->npipes; i++)
        if (f->pipes[i]->p.pso_id == d->id)
            slot = f->pipes[i];
    if (slot && slot->keep_sh) {
        agx_front_shader_free(&slot->vs_sh);
        agx_front_shader_free(&slot->ps_sh);
    }
    if (!slot) {
        if (f->npipes == f->pipecap) {
            uint32_t ncap = f->pipecap ? f->pipecap * 2 : 8;
            pipe_ent **n = (pipe_ent **)realloc(f->pipes, (size_t)ncap * sizeof *n);

            if (!n) {
                if (compiled)
                    drop_orphan_packs_locked(f, ent.p.vs_key, ent.p.ps_key);
                AGX_UNLOCK(&f->lock);
                return AGX_FRONT_E_NOMEM;
            }
            f->pipes = n;
            f->pipecap = ncap;
        }
        slot = (pipe_ent *)malloc(sizeof *slot);
        if (!slot) {
            if (compiled)
                drop_orphan_packs_locked(f, ent.p.vs_key, ent.p.ps_key);
            AGX_UNLOCK(&f->lock);
            return AGX_FRONT_E_NOMEM;
        }
        f->pipes[f->npipes++] = slot;
    }
    if (compiled)
        ent.keep_sh = keep_shaders(vs, ps, &ent.vs_sh, &ent.ps_sh);
    ent.base_id = d->base_id;
    ent.derived = compiled && f->gen1 != NULL;
    *slot = ent;
    AGX_UNLOCK(&f->lock);
    return AGX_FRONT_OK;
}

/* ------------------------------------------------------------------------------------------------ */
/* resources                                                                                          */
/* ------------------------------------------------------------------------------------------------ */

/* a render target of one of the agx_gen1_rt_format formats and any size 1..16384 is the generator's compressed target: data plane + tag plane, the allocation of the size rules (agx_gen1_rt_size:
 * data + tag rounded up to 0x4000).  dxgi_format 0 keeps the old call (RGBA8). */
static int rb_fmt(uint32_t dxgi, unsigned *fbc);

/* D3D11-PATH D.29: the codec geometry of a rendered (AGX_LAYOUT_COMPRESSED) colour target: compressed (data + tag plane) from 16x16 up, plain twiddled below (agx_gen1_rt_compressed: the
 * layout the generator stores it in, as Metal does).  rt_put writes a picture in that layout: raw records for a compressed target (the record type of the driver's pre-fill), the Morton texels
 * for a plain one; agx_fbc_decode reads both (a plain surface ignores the tag arguments). */
static agx_status rt_layout(struct agx_fbc_surf *s, uint32_t w, uint32_t h, unsigned fmt)
{
    return agx_fbc_layout(s, w, h, fmt, 1, agx_gen1_rt_compressed(w, h));
}

/* TYPELESS2: the resource ids (agx_d11_ident.id) of the plain render-target allocations of PixelFormatView-usage textures (G6DEC 2).  Their codec geometry is the plain twiddled form at any size */
int agx_front_nocomp_set(agx_front *f, uint32_t rid, int on)
{
    uint32_t i;

    if (!f || !rid)
        return -1;
    for (i = 0; i < f->nocomp_n; i++)
        if (f->nocomp_ids[i] == rid) {
            if (!on)
                f->nocomp_ids[i] = f->nocomp_ids[--f->nocomp_n];
            return 0;
        }
    if (!on)
        return 0;
    if (f->nocomp_n == f->nocomp_cap) {
        const uint32_t ncap = f->nocomp_cap ? f->nocomp_cap * 2u : 64u;
        uint32_t *p = (uint32_t *)realloc(f->nocomp_ids, (size_t)ncap * sizeof *p);

        if (!p)
            return -1;
        f->nocomp_ids = p;
        f->nocomp_cap = ncap;
    }
    f->nocomp_ids[f->nocomp_n++] = rid;
    return 0;
}

int agx_front_nocomp_get(const agx_front *f, uint32_t rid)
{
    uint32_t i;

    for (i = 0; f && rid && i < f->nocomp_n; i++)
        if (f->nocomp_ids[i] == rid)
            return 1;
    return 0;
}

static agx_status rt_layout_id(const agx_front *f, uint32_t rid, struct agx_fbc_surf *s, uint32_t w, uint32_t h, unsigned fmt)
{
    return agx_fbc_layout(s, w, h, fmt, 1, agx_gen1_rt_compressed_nc(w, h, (uint32_t)agx_front_nocomp_get(f, rid)));
}

/* UPFAST (NV12UP, R32): agx_fbc_encode_plain with the same bytes.  The reference encoder calls the 16-iteration bit interleave for every texel and stores byte by byte into the destination, which is
 * write-combined memory (7 - 10 ns per byte: 21.6 ms for a 1080p NV12 frame).  The Morton offset of a texel is separable (x bits even, y bits odd), so one table per axis inside a tile plus a tile base
 * per row / column gives it; the surface is built in cacheable scratch memory and stored by ONE sequential copy.  Every byte outside the image stays 0, as the reference zeroes the data plane first */
static agx_status plain_put_fast(const struct agx_fbc_surf *s, const uint8_t *img, size_t n, uint8_t *base)
{
    uint32_t ix[128], iy[128];
    const uint32_t tw = s->tw, th = s->th, mx = tw - 1, my = th - 1, bpp = s->bpp;
    uint8_t *tmp;
    uint32_t x, y, xb;

    if (!img || n < (uint64_t)s->w * s->h * bpp || !tw || !th || tw > 128 || th > 128 || (tw & mx) || (th & my) || s->compressed)
        return AGX_EINVAL;
    tmp = (uint8_t *)calloc(1, s->data_bytes);
    if (!tmp)
        return AGX_ENOMEM;
    for (x = 0; x < tw; x++)
        ix[x] = (uint32_t)agx_fbc_plain_off(s, x, 0);                /* tile 0, row 0: the interleave of x alone, times bpp */
    for (y = 0; y < th; y++)
        iy[y] = (uint32_t)agx_fbc_plain_off(s, 0, y);
    for (y = 0; y < s->h; y++) {
        const uint8_t *src = img + (uint64_t)y * s->w * bpp;
        const uint64_t rowb = (uint64_t)(y & ~my) * s->awidth * bpp + iy[y & my];

        for (xb = 0; xb < s->w; xb += tw) {
            uint8_t *d = tmp + rowb + (uint64_t)xb * th * bpp;
            const uint32_t cnt = s->w - xb < tw ? s->w - xb : tw;

            switch (bpp) {
            case 1: for (x = 0; x < cnt; x++) d[ix[x]] = src[xb + x]; break;
            case 2: for (x = 0; x < cnt; x++) memcpy(d + ix[x], src + 2u * (xb + x), 2); break;
            case 4: for (x = 0; x < cnt; x++) memcpy(d + ix[x], src + 4u * (xb + x), 4); break;
            case 8: for (x = 0; x < cnt; x++) memcpy(d + ix[x], src + 8u * (xb + x), 8); break;
            case 16: for (x = 0; x < cnt; x++) memcpy(d + ix[x], src + 16u * (xb + x), 16); break;
            default: for (x = 0; x < cnt; x++) memcpy(d + ix[x], src + (uint64_t)bpp * (xb + x), bpp); break;
            }
        }
    }
    memcpy(base, tmp, s->data_bytes);
    free(tmp);
    return AGX_OK;
}

static agx_status rt_put(const struct agx_fbc_surf *s, const uint8_t *img, size_t n, uint8_t *base)
{
    if (!s->compressed && (agx_gg_bits() & AGX_GG_UPFAST) && plain_put_fast(s, img, n, base) == AGX_OK)
        return AGX_OK;
    return s->compressed ? agx_fbc_encode(s, img, n, 0, base, s->data_bytes, base + s->data_bytes, s->tag_bytes) : agx_fbc_encode_plain(s, img, n, base, s->data_bytes);
}

int agx_front_plain_put_test(const struct agx_fbc_surf *s, const uint8_t *img, size_t n, uint8_t *base)
{
    return plain_put_fast(s, img, n, base) == AGX_OK ? 0 : -1;
}

void agx_front_texture_layout_ex(uint32_t width, uint32_t height, uint32_t dxgi_format, int render_target, uint64_t linear_bytes, uint32_t *layout, uint64_t *bytes)
{
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi_format ? dxgi_format : AGX_DXGI_R8G8B8A8_UNORM);
    agx_gen1_rtsize rs;

    *layout = AGX_LAYOUT_LINEAR;
    *bytes = linear_bytes;
    if (render_target && rf && agx_gen1_rt_size(rf, width, height, &rs) == 0) {
        *layout = AGX_LAYOUT_COMPRESSED;
        *bytes = rs.alloc;                          /* the allocation of the rule, not the linear size (a 1 x 16384 target: 64-aligned rows would be 1 MiB) */
    }
}

int agx_front_depth_layout(uint32_t width, uint32_t height, uint32_t dxgi_format, uint32_t samples, uint32_t mips, uint64_t *bytes, uint64_t *va, const char **why)
{
    agx_gen1_zls zl;
    static const char *const none = "";

    if (why)
        *why = none;
    if (!agx_gen1_zs_class(dxgi_format)) {
        if (why)
            *why = dxgi_format == AGX_DXGI_D16_UNORM ? "D16_UNORM: captured (r_dep_d16) and replayed, but the generator does not build it (the target lies inside the constants pool, tile size outside 64x64 unknown)"
                 : "only D32_FLOAT, D32_FLOAT_S8X24_UINT and D24_UNORM_S8_UINT (both built as depth32_float + stencil8) are depth formats of the generator";
        return -1;
    }
    if (samples > 1 && samples == 4 && mips <= 1 && dxgi_format == AGX_DXGI_D32_FLOAT && (agx_gg_bits() & AGX_GG_MSDEPTH) && (agx_gg_bits() & AGX_GG_MSAA)) {
        /* MSDEPTH: a 4x D32_FLOAT depth is the stretched plane (2 x 2 samples a pixel: g4_ms4_d32) and has no layout VA (the colour surface is its own 4x allocation; the generator takes the depth at the
         * application's VA, ZPLACE): size of the stretched extent, va 0 = any VA */
        uint32_t sx = 1, sy = 1;

        agx_msaa_stretch(samples, &sx, &sy);
        if (agx_gen1_zls_size(dxgi_format, width * sx, height * sy, &zl) != 0) {
            if (why)
                *why = "depth extent outside 1..16384";
            return -1;
        }
        if (bytes)
            *bytes = zl.alloc;
        if (va)
            *va = 0;
        return 0;
    }
    if (samples > 1 || mips > 1) {
        if (why)
            *why = "depth with several samples or mip levels is not built";
        return -1;
    }
    if (agx_gen1_zls_size(dxgi_format, width, height, &zl) != 0) {
        if (why)
            *why = "depth extent outside 1..16384";
        return -1;
    }
    if (bytes)
        *bytes = zl.alloc;
    if (va) {
        agx_gen1_rtsize rs;

        (void)agx_gen1_depth_size(width, height, &rs);      /* the depth plane follows a 4-byte colour target of the same size (agx_gen1_depth_va) */
        *va = agx_gen1_depth_va(rs.alloc);
    }
    return 0;
}

void agx_front_texture_layout(uint32_t width, uint32_t height, int render_target, uint64_t linear_bytes, uint32_t *layout, uint64_t *bytes)
{
    agx_front_texture_layout_ex(width, height, AGX_DXGI_R8G8B8A8_UNORM, render_target, linear_bytes, layout, bytes);
}

int agx_front_heap_register(agx_front *f, const agx_kmt_alloc *a)
{
    if (!f || (!f->gen && !f->gen1))
        return AGX_FRONT_E_NOGEN;
    if (!a || !a->handle || !(a->flags & AGX_KMT_ALLOC_CPU_VISIBLE))
        return AGX_FRONT_E_ARG;
    if (f->gen1 && agx_gen1_register_buffer(f->gen1, a) != AGX_GEN_OK)
        flog(f, "heap not registered with generator v1 (more than %u CPU visible heaps)", AGX_GEN_MAX_BUFS);
    if (!f->gen)
        return AGX_FRONT_OK;
    if (agx_gen_register_buffer(f->gen, a) != AGX_GEN_OK) {
        flog(f, "heap not registered with the generator (more than %u CPU visible heaps): vertex data in it cannot be read", AGX_GEN_MAX_BUFS);
        return AGX_FRONT_E_NOMEM;
    }
    return AGX_FRONT_OK;
}

void agx_front_heap_unregister(agx_front *f, uint64_t handle)
{
    if (f && f->gen)
        agx_gen_unregister_buffer(f->gen, handle);
    if (f && f->gen1)
        agx_gen1_unregister_buffer(f->gen1, handle);
}

/* ------------------------------------------------------------------------------------------------ */
/* command list                                                                                       */
/* ------------------------------------------------------------------------------------------------ */

static void lerror(agx_flist *l, int err)
{
    if (l->front && l->front->executing && l->soft_errors) {   /* GG1 item 8: the native D3D11 immediate context counts the failure and goes on: no device removal, and the flush still completes the list's fence */
        l->front->exec_refusals++;
        flog(l->front, "ExecuteCommandLists: the list failed at execution (class %d): counted, no device error (native D3D11 context; nothing reached the GPU of this list, its fence completes); %u such list%s so far",
             err & 0xff, l->front->exec_refusals, l->front->exec_refusals == 1 ? "" : "s");
    } else if (l->front && l->front->executing) {
        l->front->exec_refusals++;
        err |= AGX_FRONT_ERR_EXEC;
        flog(l->front, "ExecuteCommandLists: the list failed at execution (class %d): reported as DEVICE REMOVED through the device error callback, not as a list error (LINES.md); %u such list%s so far",
             err & 0xff, l->front->exec_refusals, l->front->exec_refusals == 1 ? "" : "s");
    }
    if (l->on_error)
        l->on_error(l->err_user, err);
}

static void refuse(agx_flist *l, int err, const char *fmt, ...)
{
    char buf[300];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    agx_skip_note_why(AGX_SK_LIST_REFUSED, buf);
    flog(l->front, "command list refused: %s", buf);
    l->refused = 1;
    l->refusals++;
    lerror(l, err);
}

/* PASSMERGE: may this pipeline read the tile colour (BLEND.md: a blend state or a colour write mask makes the pixel program's pass type Translucent)?  Unknown pipeline = yes */
static int pm_pso_tile_read(void *user, uint32_t pso_id)
{
    const agx_scene_pipeline *p = agx_front_pso_find((const agx_front *)user, pso_id);
    const agx_pso_state *st;
    uint32_t i;

    if (!p)
        return 1;
    st = &p->state;
    if (!st->have_blend)
        return 0;
    if (st->alpha_to_coverage)
        return 1;
    for (i = 0; i < AGX_SCENE_MAX_RT; i++)
        if (st->blend[i].enable || st->blend[i].logic_enable || (st->blend[i].write_mask & 15u) != 15u)
            return 1;
    return 0;
}

void agx_flist_init(agx_flist *l, agx_front *f, agx_flist_error_fn on_error, void *err_user)
{
    memset(l, 0, sizeof *l);
    agx_cl_init(&l->cl);
    l->cl.pass_merge = (agx_gg_bits() & AGX_GG_PASSMERGE) != 0;   /* PASSMERGE */
    if (l->cl.pass_merge) {
        l->cl.pso_tile_read = pm_pso_tile_read;
        l->cl.pso_user = f;
    }
    l->cl.noatt_ok = 1;   /* CAPIMPL4 P2: draws without a target or depth view open a pass without attachments */
    l->front = f;
    l->on_error = on_error;
    l->err_user = err_user;
}

void agx_flist_reset(agx_flist *l)
{
    agx_cl_reset(&l->cl);
    l->refused = 0;
    l->refusals = 0;
    l->skipped_draws = 0;
}

void agx_flist_free(agx_flist *l)
{
    agx_cl_free(&l->cl);
}

int agx_flist_close(agx_flist *l)
{
    if (agx_cl_close(&l->cl) != 0) {
        lerror(l, AGX_FRONT_ERR_FAIL);
        return -1;
    }
    return 0;
}

/* ---- PERF.md section 7: LAT3 (agxumd_lat3.h) ---- */
void agx_lat3_enter(void)
{
    agx_lat3 *t = &g_agx_lat3;

    if (t->on < 0) {
        const int lat = agx_kmt_knob("AGXUMD_LATLOG", "LatLog", 0) > 0;

        g_agx_ul.on = agx_kmt_knob("AGXUMD_LEDGER", "Ledger", 0) > 0;   /* NATIVE-PERF S0: the ledger needs the LAT3 stamps, written to no line unless LatLog is on too */
        t->quiet = !lat;
        t->on = lat || g_agx_ul.on > 0;
    }
    if (t->on <= 0)
        return;
    t->t_enter = agx_query_now_ticks();
    t->t_first_sub = t->t_last_wake = 0;
    t->submit_ticks = t->wait_ticks = 0;
    t->gen_scene = t->gen_image = t->gen_place = t->lock_ticks = t->pool_bytes = 0;
    t->pl_alloc = t->pl_copy = t->pl_free = 0;
    t->mk[0] = t->mk[1] = t->mk[2] = t->mk[3] = t->mk[4] = t->mk[5] = 0;
    t->p9_settle = t->p9_reldone = t->p9_pvwait = t->p9_freeh = 0;
    t->p9_pvn = t->p9_freehn = t->p9_settle_n = 0;
    t->subs = t->locks = t->passes = 0;
}

void agx_lat3_exit(void (*log)(void *user, const char *line), void *log_user)
{
    agx_lat3 *t = &g_agx_lat3;
    const uint64_t now = agx_query_now_ticks(), hz = agx_query_ticks_per_sec();
    char ln[720];

    if (t->on <= 0 || !t->t_enter)
        return;
    if (AGX_UL_ON()) {                                  /* NATIVE-PERF S0 */
        agx_ul_ecl(now - t->t_enter, t->gen_scene + t->gen_image, t->gen_place, t->submit_ticks, t->wait_ticks, t->lock_ticks, t->locks, t->pool_bytes, t->subs,
                   t->t_prev_exit ? t->t_enter - t->t_prev_exit : 0ull);
        if (g_agx_ul.periodic && agx_ul_due(now, hz))
            g_agx_ul.periodic();
    }
#define US(x) ((unsigned long long)((x) * 1000000ull / (hz ? hz : 1)))
    if (t->frames < 3000 && !t->quiet) {
        snprintf(ln, sizeof ln, "LAT3 ecl %u us: total %llu, pre %llu (gen %u pass(es): scene %llu, image %llu, place %llu, %u lock(s) %llu us, %llu KiB), submitcb %llu (%u submission(s)), wait %llu, "
                 "post %llu, gap %llu | place: alloc %llu, copy %llu, free %llu | enter->build %llu, build %llu, rec->sub %llu | p9: settle %llu (%u), reldone %llu, pvwait %llu (%u), freeh %llu (%u), split ddi %llu, settle %llu, rec/up %llu, rest %llu", t->frames, US(now - t->t_enter), t->t_first_sub ? US(t->t_first_sub - t->t_enter) : 0ull, t->passes, US(t->gen_scene), US(t->gen_image), US(t->gen_place), t->locks,
                 US(t->lock_ticks), (unsigned long long)(t->pool_bytes >> 10), US(t->submit_ticks), t->subs, US(t->wait_ticks), t->t_last_wake ? US(now - t->t_last_wake) : 0ull,
                 t->t_prev_exit ? US(t->t_enter - t->t_prev_exit) : 0ull, US(t->pl_alloc), US(t->pl_copy), US(t->pl_free), t->mk[0] ? US(t->mk[0] - t->t_enter) : 0ull, t->mk[1] ? US(t->mk[1] - t->mk[0]) : 0ull, t->mk[2] && t->t_first_sub ? US(t->t_first_sub - t->mk[1]) : 0ull,
                 US(t->p9_settle), t->p9_settle_n, US(t->p9_reldone), US(t->p9_pvwait), t->p9_pvn, US(t->p9_freeh), t->p9_freehn,
                 t->mk[3] ? US(t->mk[3] - t->t_enter) : 0ull, t->mk[3] ? US(t->mk[4] - t->mk[3]) : 0ull, t->mk[3] ? US(t->mk[5] - t->mk[4]) : 0ull, t->mk[5] && t->mk[0] ? US(t->mk[0] - t->mk[5]) : 0ull);
        if (t->emit)
            t->emit(ln);
        else if (log)
            log(log_user, ln);
    }
#undef US
    t->frames++;
    t->t_prev_exit = agx_query_now_ticks();
    t->t_enter = 0;
}

agx_cfront *agx_front_cfront(agx_front *f) { return f ? f->cf : NULL; }

void agx_front_cscope_counts(const agx_front *f, uint32_t *tables, uint32_t *full)
{
    if (tables)
        *tables = f ? f->cscope_tables : 0;
    if (full)
        *full = f ? f->cscope_full : 0;
}

int agx_front_cshader_create(agx_front *f, const void *bytes, size_t len, agx_front_shader *out)
{
    size_t size = len, need = 0, avail = 4;
    int r;

    if (!f || !bytes || !out)
        return AGX_FRONT_E_ARG;
    memset(out, 0, sizeof *out);
    if (len == 0) {
        size = 0;
        while ((r = agx_shader_declared_size(bytes, avail, &size, &need)) == 0 && need > avail && need <= 64)
            avail = need;
        if (r != 1 || size < 8 || size > (64u << 20)) {
            flog(f, "CreateComputeShader: bytes are not a recognisable DXBC/DXIL object (declared_size rc=%d size=%zu)", r, size);
            return AGX_FRONT_E_BYTES;
        }
    }
    out->code = (uint8_t *)malloc(size);
    if (!out->code)
        return AGX_FRONT_E_NOMEM;
    memcpy(out->code, bytes, size);
    out->size = size;
    out->key = agx_shader_key(out->code, out->size);   /* the hash of the runtime's bytes, also when they are converted below */
    static const agx_dxbc_sigs empty = {0};          /* a compute shader has no stage IO */

    if (agx_shader_classify(out->code, out->size, &out->info) != 0) {
        flog(f, "CreateComputeShader: malformed container");
        agx_front_shader_free(out);
        return AGX_FRONT_E_BYTES;
    }
    if ((r = convert_dxbc(f, "compute", out, &empty)) != 0)
        return r;
    flog(f, "compute shader: %zu bytes, hash 0x%016llx", out->size, (unsigned long long)out->key);
    return AGX_FRONT_OK;
}

/* GG6G2: a geometry shader object's code for the prerast compiles: the runtime's tokens + signatures (or a container) converted to DXIL as the vertex / pixel path does */
int agx_front_gshader_create(agx_front *f, const void *bytes, size_t len, const agx_dxbc_sigs *sigs, agx_front_shader *out)
{
    int r;

    if (!f || !bytes || !len || !out)
        return AGX_FRONT_E_ARG;
    memset(out, 0, sizeof *out);
    out->code = (uint8_t *)malloc(len);
    if (!out->code)
        return AGX_FRONT_E_NOMEM;
    memcpy(out->code, bytes, len);
    out->size = len;
    out->key = agx_shader_key(out->code, out->size);
    if (agx_shader_classify(out->code, out->size, &out->info) != 0) {
        flog(f, "CreateGeometryShader: malformed container");
        agx_front_shader_free(out);
        return AGX_FRONT_E_BYTES;
    }
    if ((r = convert_dxbc(f, "geometry", out, sigs)) != 0)
        return r;
    flog(f, "geometry shader: %s, %zu bytes, hash 0x%016llx", agx_shader_kind_str(out->info.kind), out->size, (unsigned long long)out->key);
    {   /* HSCOMPUTE: AGXUMD_SHADERDUMP=<dir> also writes the geometry / hull / domain DXIL as <dir>/<hash>.gs.dxil (once per hash), to replay an oversized HS on the host (agx3cc --stage hscs) */
        const char *dir = getenv("AGXUMD_SHADERDUMP");
        char path[600];
        FILE *df;

        if (dir && dir[0] && snprintf(path, sizeof path, "%s/%016llx.gs.dxil", dir, (unsigned long long)out->key) < (int)sizeof path) {
            if ((df = dump_open(path, "rb")) != NULL)
                fclose(df);
            else if ((df = dump_open(path, "wb")) != NULL) {
                size_t wn = fwrite(out->code, 1, out->size, df);

                fclose(df);
                flog(f, "geometry / hull / domain shader 0x%016llx dumped to %s (%zu bytes)", (unsigned long long)out->key, path, wn);
            }
        }
    }
    return AGX_FRONT_OK;
}

typedef struct cpso_job { agx_front *f; uint32_t id; const void *dxil; size_t len; const uint32_t *typed_fmt; const agx_rtc_key *key; char *why; size_t whycap; int rc; } cpso_job;
static void cpso_job_fn(void *p)
{
    cpso_job *j = (cpso_job *)p;

    j->rc = j->key ? agx_cfront_pso_create_key(j->f->cf, j->id, j->dxil, j->len, agx_shader_key(j->dxil, j->len), j->key, j->why, j->whycap)
                   : agx_cfront_pso_create_t(j->f->cf, j->id, j->dxil, j->len, agx_shader_key(j->dxil, j->len), j->typed_fmt, j->why, j->whycap);
}

int agx_front_cpso_create(agx_front *f, uint32_t id, const void *dxil, size_t len, char *why, size_t whycap)
{
    return agx_front_cpso_create_t(f, id, dxil, len, NULL, why, whycap);
}

static int cpso_create(agx_front *f, uint32_t id, const void *dxil, size_t len, const uint32_t *typed_fmt, const agx_rtc_key *key, char *why, size_t whycap);

int agx_front_cpso_create_t(agx_front *f, uint32_t id, const void *dxil, size_t len, const uint32_t *typed_fmt, char *why, size_t whycap)
{
    return cpso_create(f, id, dxil, len, typed_fmt, NULL, why, whycap);
}

int agx_front_cpso_create_key(agx_front *f, uint32_t id, const void *dxil, size_t len, const agx_rtc_key *key, char *why, size_t whycap)
{
    return cpso_create(f, id, dxil, len, NULL, key, why, whycap);
}

static int cpso_create(agx_front *f, uint32_t id, const void *dxil, size_t len, const uint32_t *typed_fmt, const agx_rtc_key *key, char *why, size_t whycap)
{
    int rc;
    cpso_job j;

    if (!f || !f->cf || id == 0 || !dxil || !len)
        return AGX_FRONT_E_ARG;
    j.f = f; j.id = id; j.dxil = dxil; j.len = len; j.typed_fmt = typed_fmt; j.key = key; j.why = why; j.whycap = whycap; j.rc = -1;
    (void)agx_bigstack_run(cpso_job_fn, &j);
    bigstack_note(f, "CreateComputePipelineState");
    rc = j.rc;
    if (rc != 0) {
        agx_skip_note_why(AGX_SK_PSO_REFUSED, why && whycap ? why : "no reason");
        flog(f, "CreateComputePipelineState: refused: %s", why && whycap ? why : "(no reason)");
        return AGX_FRONT_E_NO_SHADER;
    }
    return AGX_FRONT_OK;
}

void agx_front_cpso_destroy(agx_front *f, uint32_t id)
{
    if (f && f->cf)
        agx_cfront_pso_destroy(f->cf, id);
}

void agx_flist_set_compute_root_signature(agx_flist *l, uint32_t id, const agx_cd_sig *sig)
{
    l->cd_have_sig = sig != NULL;
    l->cd_sig_id = id;
    if (sig)
        l->cd_sig = *sig;
    memset(&l->cd_args, 0, sizeof l->cd_args);
}

void agx_flist_set_compute_pipeline(agx_flist *l, uint32_t pso_id)
{
    l->cd_pso = pso_id;
}

void agx_flist_set_compute_root_consts(agx_flist *l, uint32_t param, uint32_t dest_off, uint32_t n, const uint32_t *data)
{
    const char *why = "";

    if (!l->cd_have_sig)
        refuse(l, AGX_FRONT_ERR_INVALIDARG, "SetComputeRoot32BitConstants: no compute root signature set");
    else if (agx_cd_set_consts(&l->cd_sig, &l->cd_args, param, dest_off, n, data, &why) != 0)
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "SetComputeRoot32BitConstants: %s", why);
}

void agx_flist_set_compute_root_view(agx_flist *l, uint32_t param, uint64_t va, uint64_t size)
{
    const char *why = "";

    if (!l->cd_have_sig)
        refuse(l, AGX_FRONT_ERR_INVALIDARG, "SetComputeRoot view: no compute root signature set");
    else if (agx_cd_set_view(&l->cd_sig, &l->cd_args, param, va, size, &why) != 0)
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "SetComputeRoot view: %s", why);
}

void agx_flist_set_compute_table(agx_flist *l, uint32_t param, const agx_cd_desc *d, uint32_t n)
{
    const char *why = "";

    if (!l->cd_have_sig)
        refuse(l, AGX_FRONT_ERR_INVALIDARG, "SetComputeRootDescriptorTable: no compute root signature set");
    else if (agx_cd_set_table(&l->cd_sig, &l->cd_args, param, d, n, &why) != 0)
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "SetComputeRootDescriptorTable: %s", why);
}

void agx_flist_dispatch(agx_flist *l, uint32_t x, uint32_t y, uint32_t z)
{
    const agx_rtc_prog *p;
    agx_dispatch *d;
    char why[300];

    if (x == 0 || y == 0 || z == 0)
        return;                                   /* a dispatch of nothing */
    if (x > 65535u || y > 65535u || z > 65535u) {
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "Dispatch(%u, %u, %u): more than 65535 groups in a dimension", x, y, z);
        return;
    }
    p = l->front && l->front->cf ? agx_cfront_pso_find(l->front->cf, l->cd_pso) : NULL;
    if (!l->cd_have_sig || !p) {
        refuse(l, AGX_FRONT_ERR_INVALIDARG, "Dispatch: %s", !l->cd_have_sig ? "no compute root signature set" : "no compute pipeline set (or it is not a compiled kernel)");
        return;
    }
    d = (agx_dispatch *)calloc(1, sizeof *d);
    if (!d) {
        refuse(l, AGX_FRONT_ERR_FAIL, "Dispatch: out of memory");
        return;
    }
    d->pso_id = l->cd_pso;
    d->groups[0] = x;
    d->groups[1] = y;
    d->groups[2] = z;
    if (agx_cd_resolve(&l->cd_sig, &l->cd_args, p, d, why, sizeof why) != 0) {
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "Dispatch: %s", why);
        free(d);
        return;
    }
    agx_cl_dispatch(&l->cl, d);
    free(d);
}

/* INTEGRATION.md 102: ExecuteIndirect of dispatches: the dispatch is resolved against the arguments in force now with one group; the group counts come from the argument buffer at execution */
void agx_flist_dispatch_indirect(agx_flist *l, uint32_t max, uint64_t args_va, uint32_t stride, uint64_t count_va)
{
    const agx_rtc_prog *p;
    agx_dispatch *d;
    char why[300];

    if (max == 0)
        return;
    p = l->front && l->front->cf ? agx_cfront_pso_find(l->front->cf, l->cd_pso) : NULL;
    if (!l->cd_have_sig || !p) {
        refuse(l, AGX_FRONT_ERR_INVALIDARG, "ExecuteIndirect (dispatch): %s", !l->cd_have_sig ? "no compute root signature set" : "no compute pipeline set (or it is not a compiled kernel)");
        return;
    }
    d = (agx_dispatch *)calloc(1, sizeof *d);
    if (!d) {
        refuse(l, AGX_FRONT_ERR_FAIL, "ExecuteIndirect: out of memory");
        return;
    }
    d->pso_id = l->cd_pso;
    d->groups[0] = d->groups[1] = d->groups[2] = 1;
    if (agx_cd_resolve(&l->cd_sig, &l->cd_args, p, d, why, sizeof why) != 0) {
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "ExecuteIndirect (dispatch): %s", why);
        free(d);
        return;
    }
    agx_cl_dispatch_indirect(&l->cl, d, max, args_va, stride, count_va);
    free(d);
}

void agx_flist_draw_indirect(agx_flist *l, int indexed, uint32_t max, uint64_t args_va, uint32_t stride, uint64_t count_va)
{
    if (max == 0 || skip_undrawable(l))
        return;
    if (!indexed)
        bind_implicit_vb(l);
    stride_variant(l);
    agx_cl_draw_indirect(&l->cl, indexed, max, args_va, stride, count_va);
    if (l->cl.error) {
        flog(l->front, "command list: indirect draw recorded in error (no render target bound)");
        lerror(l, AGX_FRONT_ERR_FAIL);
    }
}

void agx_flist_uav_clear(agx_flist *l, const agx_uav_clear *c)
{
    agx_cl_uav_clear(&l->cl, c);
}

void agx_flist_write_imm(agx_flist *l, const agx_write_imm *w)
{
    agx_cl_write_imm(&l->cl, w);
}

void agx_flist_fail(agx_flist *l, int err, const char *what)
{
    flog(l->front, "command list: %s", what);
    lerror(l, err);
}

void agx_flist_set_root_signature(agx_flist *l, uint32_t id)
{
    agx_cl_set_root_signature(&l->cl, id);
}

void agx_flist_set_pipeline(agx_flist *l, uint32_t pso_id)
{
    agx_pipeline_ref ref;

    memset(&ref, 0, sizeof ref);
    ref.pso_id = pso_id;                   /* the code addresses are the generator's: they exist only after the pass is placed */
    agx_cl_set_pipeline(&l->cl, &ref);
}

void agx_flist_set_viewports(agx_flist *l, uint32_t count, const agx_viewport *first)
{
    if (count == 0 || !first)
        return;
    /* slots 1.. are only reachable through a geometry shader's viewport index (none exists in 184); with AGX_GG_PERDRAW all of them are recorded (GG4U2 P.2) */
    if (count > 1)
        agx_cl_set_viewports(&l->cl, count, first);
    else
        agx_cl_set_viewport(&l->cl, first);
}

void agx_flist_set_scissors(agx_flist *l, uint32_t count, const agx_rect *first)
{
    if (count == 0 || !first)
        return;
    if (count > 1)
        agx_cl_set_scissors(&l->cl, count, first);
    else
        agx_cl_set_scissor(&l->cl, first);
}

void agx_flist_set_topology(agx_flist *l, int topology)
{
    if (topology == AGX_TOPO_UNDEFINED)
        return;
    /* LINES.md: lists / strips of triangles and lines and point lists go to the generator (which refuses what it cannot build, per draw); fans, adjacency and patches have no AGX
     * primitive (agx3_primitive) and stay refused here */
    if (topology >= AGX_TOPO_TRIANGLELIST && topology <= AGX_TOPO_POINTLIST) {
        agx_cl_set_topology(&l->cl, (agx_topology)topology);
        return;
    }
    refuse(l, AGX_FRONT_ERR_NOTIMPL, "primitive topology other than triangle / line list or strip and point list (fans, adjacency, patches)");
}

void agx_flist_set_vertex_buffers(agx_flist *l, uint32_t start, uint32_t num, const agx_vertex_buffer *views)
{
    for (uint32_t i = 0; i < num; i++) {
        agx_vertex_buffer vb = views[i];

        if (start + i >= AGX_SCENE_MAX_VB) {
            refuse(l, AGX_FRONT_ERR_NOTIMPL, "vertex buffer in slot %u (the IR keeps %u slots)", start + i, AGX_SCENE_MAX_VB);
            continue;
        }
        vb.slot = start + i;
        agx_cl_set_vertex_buffer(&l->cl, &vb);
    }
}

void agx_flist_set_index_buffer(agx_flist *l, uint64_t gpu_va, uint32_t size_bytes, uint32_t dxgi_format)
{
    agx_index_buffer_view ib;

    memset(&ib, 0, sizeof ib);
    ib.gpu_va = gpu_va;
    ib.size_bytes = size_bytes;
    if (dxgi_format == 57u)                      /* DXGI_FORMAT_R16_UINT */
        ib.format = AGX_INDEX_U16;
    else if (dxgi_format == 42u)                 /* DXGI_FORMAT_R32_UINT */
        ib.format = AGX_INDEX_U32;
    else {
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "index buffer format %u (only R16_UINT and R32_UINT exist in D3D12)", dxgi_format);
        return;
    }
    agx_cl_set_index_buffer(&l->cl, &ib);
}

void agx_flist_set_render_targets(agx_flist *l, uint32_t num, const agx_target *targets, const agx_target *dsv)
{
    if (num > AGX_SCENE_MAX_RT) {
        refuse(l, AGX_FRONT_ERR_INVALIDARG, "%u render targets (D3D12 has %u at most)", num, AGX_SCENE_MAX_RT);
        return;
    }
    if (num == 0 && !dsv) {
        agx_cl_set_render_target(&l->cl, NULL);
        return;
    }
    agx_cl_set_render_targets(&l->cl, num, targets, dsv);
}

void agx_flist_clear_rtv(agx_flist *l, const agx_target *t, const float rgba[4], uint32_t num_rects)
{
    if (num_rects != 0) {
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "clear with rectangles (partial clears)");
        return;
    }
    agx_cl_clear_rtv(&l->cl, t, rgba);
    if (l->cl.error) {
        flog(l->front, "command list: clear recorded in error");
        lerror(l, AGX_FRONT_ERR_FAIL);
    }
}

void agx_flist_clear_dsv(agx_flist *l, const agx_target *t, uint32_t clear_flags, float depth, uint32_t stencil, uint32_t num_rects)
{
    if (num_rects != 0) {
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "clear with rectangles (partial clears)");
        return;
    }
    agx_cl_clear_dsv(&l->cl, t, clear_flags, depth, stencil);
    if (l->cl.error) {
        flog(l->front, "command list: depth/stencil clear recorded in error (no flags, or a bad target)");
        lerror(l, AGX_FRONT_ERR_FAIL);
    }
}

static void bind_implicit_vb(agx_flist *l)
{
    const pipe_ent *e;
    implicit_vb *iv;
    agx_vertex_buffer vb;

    if (!l->front || !l->cl.have_pipeline || (l->cl.vb_have & 1u))
        return;
    e = pipe_find(l->front, l->cl.pipeline.pso_id);
    iv = e && e->implicit_key ? implicit_for_key(l->front, e->implicit_key) : NULL;
    if (!iv)
        return;
    memset(&vb, 0, sizeof vb);
    vb.slot = 0;
    vb.gpu_va = iv->a.gpu_va;
    vb.size_bytes = iv->bytes;
    vb.stride_bytes = iv->stride;
    agx_cl_set_vertex_buffer(&l->cl, &vb);
}

/* D3D12 gives the vertex stride with the vertex-buffer view, the compiled fetch of the general vertex mode bakes it (VARYINGS.md 3.1): a draw whose slot-0 view has another stride than its compiled
 * pipeline is drawn with a variant of that pipeline compiled for the view's stride (made once, kept with the pipeline: base_id).  The variant is recorded as a pipeline change before the draw. */
static void stride_variant(agx_flist *l)
{
    agx_front *f = l->front;
    const pipe_ent *e;
    agx_front_pso_desc d;
    agx_front_elem el[AGX_SCENE_MAX_ELEMS];
    agx_front_shader vs, ps;
    agx_pipeline_ref ref;
    uint32_t i, stride, base, have, vid = 0, tuple = 0, req[16];

    if (!f || !f->rtc || !l->cl.have_pipeline || !l->cl.vb_have)
        return;
    e = pipe_find(f, l->cl.pipeline.pso_id);
    if (!e || !e->keep_sh || !e->p.nelem)
        return;
    stride = l->cl.vbs[0].stride_bytes;
    have = e->p.vs_stride ? e->p.vs_stride : 48u;
    memset(req, 0, sizeof req);
    if (e->p.vt.n) {            /* GG4U2 V.2: a table-mode program is compiled for the tuple of the strides bound in its used slots */
        uint32_t s, need = 0;

        for (i = 0; i < e->p.vt.n; i++) {
            s = e->p.vt.slot[i];
            if (!(l->cl.vb_have >> s & 1u))
                continue;
            req[s] = l->cl.vbs[s].stride_bytes ? l->cl.vbs[s].stride_bytes : AGX_RTC_STRIDE_ZERO;
            if (req[s] != (e->p.vt.stride[i] ? e->p.vt.stride[i] : AGX_RTC_STRIDE_ZERO) && !(req[s] == AGX_RTC_STRIDE_ZERO && e->p.vt.step[i] == 1))
                need = 1;
        }
        if (!need)
            return;
        tuple = 1;
    } else if (!(l->cl.vb_have & 1u) || stride == have || stride == 0)
        return;
    base = e->base_id ? e->base_id : e->p.pso_id;
    AGX_LOCK(&f->lock);
    for (i = 0; i < f->npipes; i++)
        if (f->pipes[i]->base_id == base && (tuple ? f->pipes[i]->p.vt.n && !memcmp(f->pipes[i]->p.vt.req, req, sizeof req) : f->pipes[i]->p.vs_stride == stride))
            vid = f->pipes[i]->p.pso_id;
    if (!vid)
        vid = f->next_variant++;
    AGX_UNLOCK(&f->lock);
    if (!pipe_find(f, vid)) {
        memset(&d, 0, sizeof d);
        d.id = vid;
        d.num_rt = e->p.num_rt;
        d.rtv_format = e->p.rtv_format[0];
        for (i = 0; i < AGX_SCENE_MAX_RT; i++)
            d.rtv_formats[i] = e->p.rtv_format[i];
        d.topology_type = e->p.topology_type;
        d.topology_is_triangle = e->p.topology_type == 3;
        d.dsv_format = e->p.dsv_format;
        d.sample_mask = e->p.sample_mask;
        d.sample_count = e->p.sample_count;
        memcpy(d.typed_fmt, e->typed_fmt, sizeof d.typed_fmt);      /* PSTBUF */
        d.have_layout = 1;
        d.nelem = e->p.nelem;
        for (i = 0; i < e->p.nelem; i++) {
            el[i].slot = e->p.elem[i].slot; el[i].offset = e->p.elem[i].offset; el[i].format = e->p.elem[i].dxgi_format;
            el[i].per_instance = e->p.elem[i].per_instance; el[i].input_register = e->p.elem[i].input_register; el[i].step_rate = e->p.elem[i].step_rate;
        }
        d.elem = el;
        d.state = &e->p.state;
        if (tuple) {
            d.vb_tuple = 1;
            memcpy(d.vb_strides, req, sizeof req);
        } else
            d.vb_stride = stride;
        d.base_id = base;
        vs = e->vs_sh;
        ps = e->ps_sh;
        flog(f, "draw: vertex stride %u differs from the %u pipeline %u was compiled for: variant %u compiled for it", stride, have, l->cl.pipeline.pso_id, vid);
        if (agx_front_pso_create(f, &d, &vs, ps.code ? &ps : NULL) != AGX_FRONT_OK || !pipe_find(f, vid)) {
            flog(f, "draw: the stride variant could not be made; the draw keeps pipeline %u (the generator refuses it)", l->cl.pipeline.pso_id);
            return;
        }
    }
    memset(&ref, 0, sizeof ref);
    ref.pso_id = vid;
    agx_cl_set_pipeline(&l->cl, &ref);
}

/* D.17 (098: every refused pipeline removed DWM's device): a pipeline the compiler or the derivation refused exists as an object with id 0 (agx_device_pfnCreatePipelineState); its draws are
 * skipped here, logged once per list (the reason was logged at CreatePipelineState), and the list stays valid: no list error, no device removal, the other draws and clears run */
static int skip_undrawable(agx_flist *l)
{
    if (!l->cl.have_pipeline || l->cl.pipeline.pso_id != 0)
        return 0;
    agx_skip_note(AGX_SK_LIST_DRAW_UNDRAWABLE);
    if (!l->skipped_draws++)
        flog(l->front, "draw: skipped: the pipeline in force could not be created for this GPU (CreatePipelineState logged why); the list's other work runs");
    return 1;
}

/* D.24: D3D12 draws nothing for a zero vertex / index / instance count (a no-op, not an error); generator v1 refuses a zero-count draw (the stream's draw words need count >= 1), so the
 * recorder drops it: a pass with only such draws is a clear-only pass (null_draw_passes) */
static int skip_zero_count(agx_flist *l, uint32_t count, uint32_t instances)
{
    if (count != 0 && instances != 0)
        return 0;
    agx_skip_note(AGX_SK_LIST_DRAW_ZERO);
    if (!l->zero_draws++)
        flog(l->front, "draw: a draw with %u %s and %u instances draws nothing (D3D12): dropped from the list", count, "vertices / indices", instances);
    return 1;
}

void agx_flist_draw(agx_flist *l, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance)
{
    if (skip_undrawable(l) || skip_zero_count(l, vertex_count, instance_count))
        return;
    bind_implicit_vb(l);
    stride_variant(l);
    agx_cl_draw(&l->cl, vertex_count, instance_count, first_vertex, first_instance);
    if (l->cl.error) {
        flog(l->front, "command list: draw recorded in error (no render target bound)");
        lerror(l, AGX_FRONT_ERR_FAIL);
    }
}

void agx_flist_draw_indexed(agx_flist *l, uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t base_vertex, uint32_t first_instance)
{
    if (skip_undrawable(l) || skip_zero_count(l, index_count, instance_count))
        return;
    stride_variant(l);
    agx_cl_draw_indexed(&l->cl, index_count, instance_count, first_index, base_vertex, first_instance);
    if (l->cl.error) {
        flog(l->front, "command list: indexed draw recorded in error (no render target bound)");
        lerror(l, AGX_FRONT_ERR_FAIL);
    }
}

void agx_flist_set_srv(agx_flist *l, uint32_t root_param, const agx_srv *srv)
{
    agx_cl_set_srv(&l->cl, root_param, srv);
}

void agx_flist_set_sampler(agx_flist *l, uint32_t root_param, const agx_sampler_desc *smp)
{
    agx_cl_set_sampler(&l->cl, root_param, smp);
}

void agx_flist_set_srv_reg(agx_flist *l, uint32_t root_param, uint32_t reg, const agx_srv *srv)
{
    agx_cl_set_srv_reg(&l->cl, root_param, reg, srv);
}

void agx_flist_set_vs_srv(agx_flist *l, uint32_t k, const agx_srv *srv)
{
    agx_cl_set_vs_srv(&l->cl, k, srv);
}

void agx_flist_set_vs_sampler(agx_flist *l, uint32_t k, const agx_sampler_desc *smp)
{
    agx_cl_set_vs_sampler(&l->cl, k, smp);
}

void agx_flist_set_sampler_reg(agx_flist *l, uint32_t root_param, uint32_t reg, const agx_sampler_desc *smp)
{
    agx_cl_set_sampler_reg(&l->cl, root_param, reg, smp);
}

/* SetGraphicsRootShaderResourceView: the DDI resolved the root parameter to the register t<reg>.  The size of the buffer is the registered allocation the address lies in, from the address to its end
 * (a root view has no size; the generator copies the bytes it pulls from, agx_gen1 fetch_data), so an address outside every registered allocation is refused here. */
void agx_flist_set_srv_buf(agx_flist *l, uint32_t reg, uint64_t gpu_va)
{
    agx_kmt_alloc *a = l->front ? mem_find(l->front, gpu_va, 1) : NULL;
    uint64_t room;

    if (reg >= agx_cl_tex_limit()) {
        refuse(l, AGX_FRONT_ERR_NOTIMPL, "root SRV t%u (the draw path serves t0..t%u)", reg, agx_cl_tex_limit() - 1);
        return;
    }
    if (!a) {
        refuse(l, AGX_FRONT_ERR_INVALIDARG, "root SRV t%u at 0x%llx: the address is not inside a registered allocation", reg, (unsigned long long)gpu_va);
        return;
    }
    room = a->gpu_va + a->size - gpu_va;
    if (room > AGX_FRONT_SRV_BUF_MAX) {
        flog(l->front, "SetGraphicsRootShaderResourceView: t%u: %llu bytes behind the address, the pulled copy is limited to %u", reg, (unsigned long long)room, (unsigned)AGX_FRONT_SRV_BUF_MAX);
        room = AGX_FRONT_SRV_BUF_MAX;
    }
    agx_cl_set_srv_buf(&l->cl, reg, gpu_va, (uint32_t)room);
}

void agx_flist_set_cbv(agx_flist *l, uint32_t slot, uint64_t gpu_va, uint32_t size_bytes)
{
    agx_cl_set_cbv(&l->cl, slot, gpu_va, size_bytes);
}

void agx_flist_set_psimg(agx_flist *l, const agx_psimg *t)
{
    agx_cl_set_psimg(&l->cl, t);
}

void agx_flist_set_occl(agx_flist *l, uint32_t slot1, uint64_t va)
{
    agx_cl_set_occl(&l->cl, slot1, va);
}

void agx_flist_set_stencil_ref(agx_flist *l, uint32_t ref)
{
    agx_cl_set_stencil_ref(&l->cl, ref);
}

void agx_flist_set_blend_factor(agx_flist *l, const float f[4])
{
    agx_cl_set_blend_factor(&l->cl, f);
}

void agx_flist_set_root_consts(agx_flist *l, uint32_t slot, uint32_t dest_off, uint32_t n, const uint32_t *data)
{
    agx_cl_set_root_consts(&l->cl, slot, dest_off, n, data);
}

void agx_flist_copy_texture(agx_flist *l, const agx_copy_texture *c)
{
    agx_cl_copy_texture(&l->cl, c);
}

void agx_flist_copy_readback(agx_flist *l, const agx_copy_readback *c)
{
    agx_cl_copy_readback(&l->cl, c);
}

/* DWMCOPY.md: the formats a copy pass carries bit-exactly (sampled as float, written back through the PBE: UNORM up to 16 bits and the float formats round-trip; sRGB, SNORM and the integer
 * formats are left to the CPU copy) */
static int blit_format(uint32_t dxgi)
{
    switch (dxgi) {
    case 87: case 88: case 28: case 61: case 49: case 24: case 10: case 54: case 34: case 41: case 56: case 35: case 11:
    case 65:    /* P9HANG round 22: A8_UNORM (round 21a: r8 storage; the copy samples (0, 0, 0, R) and the A8 target stores alpha); 170 refused explorer / XAML's A8 -> A8 copies into compressed glyph surfaces */
        return agx_gen1_rt_format(dxgi) != NULL && agx_gen1_tex_format(dxgi) != NULL;    /* BGRA8 BGRX8 RGBA8 R8 RG8 RGB10A2 RGBA16F R16F RG16F R32F R16 RG16 RGBA16 (UNORM), A8 */
    default:
        return 0;
    }
}

/* BBDSV RBSRGB: formats that differ only in sRGB-ness (a D3D11 copy between members of one typeless family is raw bytes; Diligent reads a UNORM back buffer into an sRGB STAGING texture) */
static int blit_srgb_pair(uint32_t src, uint32_t dst)
{
    return (src == 28u && dst == 29u) || (src == 87u && dst == 91u) || (src == 88u && dst == 93u);
}

/* the internal copy pipeline for a destination format (tools/copyblit/copyblit.hlsl), made once per format; 0 = none (logged).  VIDGPU: `key` names the cache row (the format, or the format with the
 * video flag) and ps the pixel program (the copy program, or tools/videoblit/videoblit.hlsl); the vertex shader is the copy pipeline's */
static uint32_t blit_pso_ex(agx_front *f, uint32_t key, uint32_t dxgi, const unsigned char *psb, size_t pslen);
static uint32_t blit_pso(agx_front *f, uint32_t dxgi)
{
    return blit_pso_ex(f, dxgi, dxgi, agx_copyblit_ps, sizeof agx_copyblit_ps);
}

static uint32_t blit_pso_ex(agx_front *f, uint32_t key, uint32_t dxgi, const unsigned char *psb, size_t pslen)
{
    agx_front_pso_desc d;
    agx_front_shader vs, ps;
    agx_pso_state st;
    uint32_t k, id = 0;
    int rc;

    AGX_LOCK(&f->lock);
    for (k = 0; k < f->nblitp; k++)
        if (f->blitp[k].fmt == key) {
            id = f->blitp[k].id;
            AGX_UNLOCK(&f->lock);
            return id == 0xffffffffu ? 0 : id;      /* made once, or failed once (not tried again) */
        }
    if (f->nblitp < sizeof f->blitp / sizeof f->blitp[0])
        id = f->next_variant++;
    AGX_UNLOCK(&f->lock);
    if (!id || (!f->gen1 && !f->rtc))
        return 0;
    memset(&d, 0, sizeof d);
    agx_front_default_state(&st);
    st.cull_mode = 1;                               /* none: the covering triangle is drawn whatever its winding */
    st.scissor_enable = 1;                      /* CYANPROBE2 bug B: blit_plan's viewport is the whole source stretched to the destination, the box is cut by b.sc; without ScissorEnable eff_scissor (GG4SPEC S0) drops it */
    d.id = id;
    d.num_rt = 1;
    d.rtv_format = d.rtv_formats[0] = dxgi;
    d.topology_type = 3;
    d.topology_is_triangle = 1;
    d.sample_mask = 0xffffffffu;
    d.sample_count = 1;
    d.state = &st;
    if (agx_front_shader_create(f, AGX_STAGE_VERTEX, agx_copyblit_vs, sizeof agx_copyblit_vs, &vs) != AGX_FRONT_OK) {
        flog(f, "copy pass: the copy vertex shader was not accepted");
        return 0;
    }
    if (agx_front_shader_create(f, AGX_STAGE_PIXEL, psb, pslen, &ps) != AGX_FRONT_OK) {
        agx_front_shader_free(&vs);
        flog(f, "copy pass: the copy pixel shader was not accepted");
        return 0;
    }
    rc = agx_front_pso_create(f, &d, &vs, &ps);
    agx_front_shader_free(&vs);
    agx_front_shader_free(&ps);
    if (rc != AGX_FRONT_OK) {
        flog(f, "copy pass: the internal pipeline for format %u could not be made (%d)", dxgi, rc);
        id = 0xffffffffu;
    }
    AGX_LOCK(&f->lock);
    if (f->nblitp < sizeof f->blitp / sizeof f->blitp[0]) {
        f->blitp[f->nblitp].fmt = key;
        f->blitp[f->nblitp].id = id;
        f->nblitp++;
    }
    AGX_UNLOCK(&f->lock);
    return id == 0xffffffffu ? 0 : id;
}

/* host tests: names the copy pipeline of a destination format without compiling it (blit_pso then returns `id`), so blit_copy / agx_flist_blit record without a compiler */
void agx_front_blit_pso_test_set(agx_front *f, uint32_t dxgi, uint32_t id)
{
    AGX_LOCK(&f->lock);
    if (f->nblitp < sizeof f->blitp / sizeof f->blitp[0]) {
        f->blitp[f->nblitp].fmt = dxgi;
        f->blitp[f->nblitp].id = id;
        f->nblitp++;
    }
    AGX_UNLOCK(&f->lock);
}

/* the sampler of the copy pass: clamp, no comparison; point (D3D12_FILTER_MIN_MAG_MIP_POINT = 0) or MIN_MAG_MIP_LINEAR (0x15) */
static void blit_sampler(agx_sampler_desc *s, int linear)
{
    memset(s, 0, sizeof *s);
    s->filter = linear ? 0x15u : 0;
    s->addr_u = s->addr_v = s->addr_w = 3;              /* CLAMP */
    s->compare_func = 1;                                /* NEVER (no comparison) */
    s->max_lod = 3.402823466e+38f;
    s->max_anisotropy = 1;
}

/* DWMCOPY.md: a texture -> texture copy into a GPU-written destination (a compressed target, or a linear render target) becomes a render pass of its own that samples the source and writes
 * the destination box through the PBE (agx_cl_blit): the destination may be GPU-only (DWM's shared surfaces refuse a CPU view) and the copy is ordered against the list's passes like a
 * draw.  The source is any texture the generator samples (linear, twiddled, a compressed target in place).  0 = recorded, -1 = not a copy for the pass (the CPU copy is recorded instead). */
static int blit_plan(agx_front *f, const agx_copy_resource *c, agx_cl_blit_desc *bp, uint32_t *bx0, uint32_t *by0, uint32_t *bx1, uint32_t *by1)
{
    agx_cl_blit_desc b;
    uint32_t x0 = 0, y0 = 0, x1 = c->width, y1 = c->height, w, h;

    const int srgbpair = c->format != c->dst_format && blit_srgb_pair(c->format, c->dst_format);   /* BBDSV RBSRGB: sampled and stored as the UNORM twin = a raw byte copy */

    if (!f || c->is_buffer || !(c->dst_layout == AGX_LAYOUT_COMPRESSED || c->dst_linrt) || !c->dst_rt_ok || (c->format != c->dst_format && !srgbpair) || !blit_format(c->format) ||
        c->src_va == 0 || c->dst_va == 0 || c->src_va == c->dst_va)
        return -1;
    if (c->has_box) {
        if (c->box[0] < 0 || c->box[1] < 0 || c->box[3] <= c->box[0] || c->box[4] <= c->box[1] || (uint32_t)c->box[3] > c->width || (uint32_t)c->box[4] > c->height || c->box[2] != 0 || c->box[5] != 1)
            return -1;                      /* the CPU path states the reason */
        x0 = (uint32_t)c->box[0]; y0 = (uint32_t)c->box[1]; x1 = (uint32_t)c->box[3]; y1 = (uint32_t)c->box[4];
    }
    w = x1 - x0;
    h = y1 - y0;
    if (c->dst_x + w > c->dst_width || c->dst_y + h > c->dst_height)
        return -1;
    memset(&b, 0, sizeof b);
    b.pso.pso_id = blit_pso(f, c->format);                /* c->format == c->dst_format, or the UNORM twin of an sRGB destination (RBSRGB) */
    if (!b.pso.pso_id)
        return -1;
    b.dst = c->dst_rt;
    if (srgbpair) {
        b.dst.format = agx_gen1_rt_abi(agx_gen1_rt_format(c->format));
        b.dst.dxgi_format = c->format;
    }
    b.vp.x = (float)((int64_t)c->dst_x - (int64_t)x0);
    b.vp.y = (float)((int64_t)c->dst_y - (int64_t)y0);
    b.vp.w = (float)c->width;
    b.vp.h = (float)c->height;
    b.vp.zmin = 0.0f;
    b.vp.zmax = 1.0f;
    b.sc.left = (int32_t)c->dst_x;
    b.sc.top = (int32_t)c->dst_y;
    b.sc.right = (int32_t)(c->dst_x + w);
    b.sc.bottom = (int32_t)(c->dst_y + h);
    b.src.resource_id = c->src_resource_id;
    b.src.gpu_va = c->src_va;
    b.src.size_bytes = c->src_bytes;
    b.src.width = c->width;
    b.src.height = c->height;
    b.src.pitch_bytes = c->src_pitch;
    b.src.dxgi_format = b.src.view_format = c->format;
    b.src.layout = c->src_layout;
    b.src.mip_levels = 1;
    b.src.swizzle = 0x1688u;                            /* D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING */
    b.src.res_mips = c->src_mips;
    b.src.linrt = c->src_linrt;
    b.src.nocomp = (uint32_t)agx_front_nocomp_get(f, c->src_resource_id);   /* TYPELESS2: a plain source is sampled with the plain read state */
    b.dst.nocomp = (uint32_t)agx_front_nocomp_get(f, c->dst_resource_id);
    blit_sampler(&b.smp, 0);
    *bp = b;
    *bx0 = x0; *by0 = y0; *bx1 = x1; *by1 = y1;
    return 0;
}

/* The copy-pass log: the first copy_log_cap() lines, then every 1024th. 64 was too few for a DM3 session (dwm's copies of the cyan-icon writers came later); 4096 holds one. AGXUMD_COPYLOG=N overrides it
 * (0 = only every 1024th). */
#ifdef _MSC_VER
/* declared here, not via <windows.h> (portable set); /W4 /WX takes C4996 for getenv (INT170: the SCANCAP knob broke the 170 UMD build) */
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char *name, char *buf, unsigned long size);
static const char *copylog_getenv(const char *n) { static char v[64]; return GetEnvironmentVariableA(n, v, sizeof v) > 0 ? v : NULL; }
#else
#define copylog_getenv getenv
#endif

static uint32_t copy_log_cap(void)
{
    static uint32_t cap = 0xffffffffu;
    const char *e;

    if (cap == 0xffffffffu) {
        cap = 4096u;
        e = copylog_getenv("AGXUMD_COPYLOG");
        if (e != NULL && *e != 0)
            cap = (uint32_t)strtoul(e, NULL, 0);
    }
    return cap;
}

static int copy_log_due(const agx_front *f)
{
    return f->blit_copies < copy_log_cap() || f->blit_copies % 1024 == 0;
}

static int blit_copy(agx_flist *l, const agx_copy_resource *c)
{
    agx_front *f = l->front;
    agx_cl_blit_desc b;
    uint32_t x0, y0, x1, y1;

    if (blit_plan(f, c, &b, &x0, &y0, &x1, &y1) != 0)
        return -1;
    agx_cl_blit(&l->cl, &b);
    if (copy_log_due(f))
        flog(f, "copy pass: %ux%u fmt %u layout %u (src va 0x%llx) box %u,%u-%u,%u -> %ux%u fmt %u layout %u linrt %u at %u,%u (dst va 0x%llx), pipeline %u",
         c->width, c->height, c->format, c->src_layout, (unsigned long long)c->src_va, x0, y0, x1, y1, c->dst_width, c->dst_height, c->dst_format, c->dst_layout, c->dst_linrt, c->dst_x, c->dst_y,
         (unsigned long long)c->dst_va, b.pso.pso_id);
    f->blit_copies++;
    return 0;
}

/* N3.5: the sampled copy of DXGI's Blt: a source rect stretched onto a destination rect (point, or MIN_MAG_MIP_LINEAR for Stretch), any blit format pair.  Same pass as blit_copy; with equal rect
 * sizes the viewport and scissor are blit_copy's byte for byte.  0 = recorded, -1 = refused (nothing recorded) */
int agx_flist_blit(agx_flist *l, const agx_srv *src, const agx_rect *sr, const agx_target *dst, const agx_rect *dr, int linear)
{
    agx_front *f;
    agx_cl_blit_desc b;
    int32_t sw, sh, dw, dh;
    float sx, sy;

    if (!l || !src || !sr || !dst || !dr)
        return -1;
    f = l->front;
    if (!f || !src->gpu_va || !dst->gpu_va || src->gpu_va == dst->gpu_va || !blit_format(dst->dxgi_format) || agx_gen1_tex_format(src->view_format) == NULL)
        return -1;
    sw = sr->right - sr->left; sh = sr->bottom - sr->top;
    dw = dr->right - dr->left; dh = dr->bottom - dr->top;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || sr->left < 0 || sr->top < 0 || (uint32_t)sr->right > src->width || (uint32_t)sr->bottom > src->height ||
        dr->left < 0 || dr->top < 0 || (uint32_t)dr->right > dst->width || (uint32_t)dr->bottom > dst->height)
        return -1;
    memset(&b, 0, sizeof b);
    b.pso.pso_id = blit_pso(f, dst->dxgi_format);
    if (!b.pso.pso_id)
        return -1;
    sx = (float)dw / (float)sw;
    sy = (float)dh / (float)sh;
    b.dst = *dst;
    b.vp.x = (float)dr->left - (float)sr->left * sx;
    b.vp.y = (float)dr->top - (float)sr->top * sy;
    b.vp.w = (float)src->width * sx;
    b.vp.h = (float)src->height * sy;
    b.vp.zmin = 0.0f;
    b.vp.zmax = 1.0f;
    b.sc = *dr;
    b.src = *src;
    b.src.mip_levels = 1;
    b.src.swizzle = 0x1688u;
    blit_sampler(&b.smp, linear);
    agx_cl_blit(&l->cl, &b);
    if (copy_log_due(f))
        flog(f, "copy pass: blit %ux%u fmt %u (src va 0x%llx) rect %d,%d-%d,%d -> %ux%u fmt %u rect %d,%d-%d,%d %s, pipeline %u", src->width, src->height, src->view_format,
             (unsigned long long)src->gpu_va, sr->left, sr->top, sr->right, sr->bottom, dst->width, dst->height, dst->dxgi_format, dr->left, dr->top, dr->right, dr->bottom,
             linear ? "linear" : "point", b.pso.pso_id);
    f->blit_copies++;
    return 0;
}

/* VIDGPU (AGX_GG_VIDGPU, S3a): the video processor's NV12 -> RGB blit as one render pass (tools/videoblit/videoblit.hlsl).  ysrv = the luma plane (t0, R8_UNORM), csrv = the chroma plane (t1, R8G8_UNORM,
 * half size), both sampled with the bilinear clamp sampler; dst = the output (one colour target, loaded); target = the rectangle the pass draws (viewport and scissor); cbv0 / cbv1 = the pixel
 * constant buffers b0 / b1 (agx_vid_gpu_params; CPU-written blocks in a registered allocation).  Same pass as agx_flist_blit.  0 = recorded, -1 = refused (nothing recorded) */
int agx_flist_video_blit(agx_flist *l, const agx_srv *ysrv, const agx_srv *csrv, const agx_target *dst, const agx_rect *target, uint64_t cbv0_va, uint32_t cbv0_size, uint64_t cbv1_va, uint32_t cbv1_size)
{
    agx_front *f;
    agx_cl_blit_desc b;
    uint32_t id;

    if (!l || !ysrv || !csrv || !dst || !target || !cbv0_va || !cbv0_size || !cbv1_va || !cbv1_size)
        return -1;
    f = l->front;
    if (!f || !ysrv->gpu_va || !csrv->gpu_va || !dst->gpu_va || ysrv->resource_id == dst->resource_id || csrv->resource_id == dst->resource_id || ysrv->resource_id == csrv->resource_id || !blit_format(dst->dxgi_format) ||
        agx_gen1_tex_format(ysrv->view_format) == NULL || agx_gen1_tex_format(csrv->view_format) == NULL) {   /* the planes and the output are told apart by identity: small allocations share a layout VA window */
        if (f)
            flog(f, "video pass: refused: va y 0x%llx c 0x%llx dst 0x%llx, dst fmt %u (blit format %d), views %u / %u", (unsigned long long)ysrv->gpu_va, (unsigned long long)csrv->gpu_va, (unsigned long long)dst->gpu_va,
                 (unsigned)dst->dxgi_format, blit_format(dst->dxgi_format), (unsigned)ysrv->view_format, (unsigned)csrv->view_format);
        return -1;
    }
    if (target->left < 0 || target->top < 0 || target->right <= target->left || target->bottom <= target->top || (uint32_t)target->right > dst->width || (uint32_t)target->bottom > dst->height) {
        flog(f, "video pass: refused: target %d,%d-%d,%d outside the %ux%u output", target->left, target->top, target->right, target->bottom, (unsigned)dst->width, (unsigned)dst->height);
        return -1;
    }
    id = blit_pso_ex(f, 0x80000000u | dst->dxgi_format, dst->dxgi_format, agx_videoblit_ps, sizeof agx_videoblit_ps);
    if (!id) {
        flog(f, "video pass: refused: no video pipeline for format %u (gen1 %p rtc %p)", (unsigned)dst->dxgi_format, (const void *)f->gen1, (const void *)f->rtc);
        return -1;
    }
    memset(&b, 0, sizeof b);
    b.pso.pso_id = id;
    b.dst = *dst;
    b.vp.x = (float)target->left;
    b.vp.y = (float)target->top;
    b.vp.w = (float)(target->right - target->left);
    b.vp.h = (float)(target->bottom - target->top);
    b.vp.zmin = 0.0f;
    b.vp.zmax = 1.0f;
    b.sc = *target;
    b.src = *ysrv;
    b.src.mip_levels = 1;
    b.src.swizzle = 0x1688u;
    b.has_src2 = 1;
    b.src2 = *csrv;
    b.src2.mip_levels = 1;
    b.src2.swizzle = 0x1688u;
    blit_sampler(&b.smp, 1);
    b.cbv_va[0] = cbv0_va; b.cbv_size[0] = cbv0_size;
    b.cbv_va[1] = cbv1_va; b.cbv_size[1] = cbv1_size;
    agx_cl_blit(&l->cl, &b);
    if (copy_log_due(f))
        flog(f, "copy pass: video %ux%u (luma va 0x%llx, chroma va 0x%llx) -> %ux%u fmt %u target %d,%d-%d,%d, pipeline %u", ysrv->width, ysrv->height, (unsigned long long)ysrv->gpu_va,
             (unsigned long long)csrv->gpu_va, dst->width, dst->height, dst->dxgi_format, target->left, target->top, target->right, target->bottom, id);
    f->blit_copies++;
    return 0;
}

/* host tests: names the video pipeline of a destination format without compiling it */
void agx_front_video_pso_test_set(agx_front *f, uint32_t dxgi, uint32_t id)
{
    AGX_LOCK(&f->lock);
    if (f->nblitp < sizeof f->blitp / sizeof f->blitp[0]) {
        f->blitp[f->nblitp].fmt = 0x80000000u | dxgi;
        f->blitp[f->nblitp].id = id;
        f->nblitp++;
    }
    AGX_UNLOCK(&f->lock);
}

void agx_flist_copy_resource(agx_flist *l, const agx_copy_resource *c)
{
    if (blit_copy(l, c) == 0)
        return;
    agx_cl_copy_resource(&l->cl, c);
}

void agx_flist_query_stamp(agx_flist *l, uint64_t *slot)
{
    agx_cl_query_stamp(&l->cl, slot);
}

void agx_flist_query_resolve(agx_flist *l, const agx_query_resolve *q)
{
    agx_cl_query_resolve(&l->cl, q);
}

void agx_flist_copy_buffer(agx_flist *l, const agx_copy_buffer *c)
{
    agx_cl_copy_buffer(&l->cl, c);
}

void agx_flist_barrier(agx_flist *l, uint32_t resource_id, uint32_t before, uint32_t after)
{
    agx_cl_barrier(&l->cl, resource_id, before, after);
}

/* ------------------------------------------------------------------------------------------------ */
/* scene and the generator-v0 check                                                                   */
/* ------------------------------------------------------------------------------------------------ */

/* FMTALL: the storage codec (agx_fbc) of a colour-target format, derived from the one Apple-derived table instead of a parallel list.  The codec is chosen by the class of the Apple row (bytes per pixel, channel
 * count, tile-buffer pixel class) and must equal the class of a proven codec: the compressed storage only moves bits, so a format of the same bytes and channel widths is exact in it (the INTRT integer
 * targets in the rgba8 / rg16f / rgba16f storages, R16_UNORM in r16f, R32_UINT in r32f, R32G32B32A32_UINT in rgba32f: the proven member of each class is
 *   1 B 1 ch = r8 (R8_UNORM)         2 B 2 ch = rg8 (R8G8_UNORM)        2 B 1 ch = r16f (R16_FLOAT)       4 B 4 ch 8-bit = rgba8 (R8G8B8A8_UNORM)   4 B 4 ch 10-bit = rgb10a2 (R10G10B10A2_UNORM)
 *   4 B 2 ch = rg16f (R16G16_FLOAT)  4 B 1 ch = r32f (R32_FLOAT)        8 B 4 ch = rgba16f (R16G16B16A16_FLOAT)    16 B 4 ch = rgba32f (R32G32B32A32_FLOAT).
 * No proven member: 8 B 2 ch (R32G32_*: the 2 x 32-bit channel structure of a compressed record is not in agx_fbc) and R11G11B10_FLOAT (3 channels): those stay memory-only and are not claimed as targets.
 * Needs the generator's render row (agx_gen1_rt_format: RTFMT / INTRT) as well.  -1 with the bit clear, without the hardware row or the render row, or without a proven class */
int agx_front_fmtall_codec(uint32_t dxgi, unsigned *fbc)
{
    const agx_fmt_hw *h;
    const agx_fmt *f;
    unsigned c;

    /* MSRG16 (MSAA202, alpha_to_coverage): R16G16_UNORM (DXGI 35) takes the FMTALL codec (4 B 2 ch = rg16f storage) without the rest of FMTALL, which still regresses compressed_format_compatibility */
    if (!(h = agx_fmt_hw_get(dxgi)) || !(f = agx_fmt_get(dxgi)) || !h->rt_w8 || h->bytes != f->bytes || !agx_gen1_rt_format(dxgi))
        return -1;
    switch ((unsigned)h->bytes << 4 | h->ncomp) {
    case 1 << 4 | 1: c = AGX_FBC_R8; break;
    case 2 << 4 | 2: c = AGX_FBC_RG8; break;
    case 2 << 4 | 1: c = AGX_FBC_R16F; break;
    case 4 << 4 | 4: c = h->rt_w8 == 0x12 || h->rt_w8 == 0x13 ? AGX_FBC_RGB10A2 : AGX_FBC_RGBA8; break;
    case 4 << 4 | 2: c = AGX_FBC_RG16F; break;
    case 4 << 4 | 1: c = AGX_FBC_R32F; break;
    case 8 << 4 | 4: c = AGX_FBC_RGBA16F; break;
    case 16 << 4 | 4: c = AGX_FBC_RGBA32F; break;
    default: return -1;
    }
    *fbc = c;
    return 0;
}

uint32_t agx_front_format_bytes(uint32_t dxgi_format)
{
    switch (dxgi_format) {
    case AGX_DXGI_R8G8B8A8_UNORM:
    case AGX_DXGI_R8G8B8A8_UNORM_SRGB:
    case AGX_DXGI_R8G8B8A8_SNORM:
    case AGX_DXGI_B8G8R8A8_UNORM:
    case AGX_DXGI_B8G8R8A8_UNORM_SRGB:
    case AGX_DXGI_B8G8R8X8_UNORM:
    case AGX_DXGI_R10G10B10A2_UNORM:
    case AGX_DXGI_R16G16_FLOAT:
    case AGX_DXGI_R32_FLOAT:
    case AGX_DXGI_D32_FLOAT:
        return 4;
    case AGX_DXGI_R16G16B16A16_FLOAT:
        return 8;
    case AGX_DXGI_R32G32B32A32_FLOAT:
        return 16;
    case 3:                     /* ALULINK: R32G32B32A32_UINT / SINT, the rgba32 storage (the bytes are the integers; the Wine integer-instruction tests render into them) */
    case 4:
        return 16;
    case AGX_DXGI_R16_FLOAT:
        return 2;
    case AGX_DXGI_D16_UNORM:
    case AGX_DXGI_R8G8_UNORM:
        return 2;
    case AGX_DXGI_R8_UNORM:
    case AGX_DXGI_A8_UNORM:     /* round 21a: the r8 storage */
        return 1;
    default:
        break;
    }
    {
        unsigned fbc;

        return agx_front_fmtall_codec(dxgi_format, &fbc) == 0 ? agx_fbc_bpp(fbc) : 0;   /* FMTALL: derived from the Apple-derived table, 0 with the bit clear */
    }
}

static const agx_scene_pipeline *scene_lookup(void *user, uint32_t id)
{
    return agx_front_pso_find((const agx_front *)user, id);
}

int agx_front_scene(const agx_front *f, const agx_flist *l, uint32_t pass, agx_scene *out, char *why, size_t whycap)
{
    return agx_scene_build(&l->cl, pass, scene_lookup, (void *)f, out, why, whycap);
}

#define V0_MAX_REASONS 8

typedef struct v0_reasons {
    char text[V0_MAX_REASONS][300];
    uint32_t n;
} v0_reasons;

static void add_reason(v0_reasons *r, const char *fmt, ...)
{
    va_list ap;

    if (r->n >= V0_MAX_REASONS)
        return;
    va_start(ap, fmt);
    vsnprintf(r->text[r->n], sizeof r->text[0], fmt, ap);
    va_end(ap);
    r->n++;
}

/* what the template generator draws: one pass, one 64x64 compressed RGBA8 target cleared first, no depth, one draw of one triangle (3 vertices, 1 instance, list,
 * 48-byte vertices from slot 0), no texture; every reason found is collected */
static void v0_check_pass(const agx_front *f, const agx_scene *sc, v0_reasons *r)
{
    const agx_scene_draw *d;
    const agx_scene_target *t;

    if (sc->num_rt != 1) {
        add_reason(r, "%u render targets (the template renders one)", sc->num_rt);
        return;
    }
    t = &sc->rt[0];
    if (sc->depth.present)
        add_reason(r, "depth/stencil target bound (AGX UNRESOLVED(depth))");
    if (t->layout != AGX_LAYOUT_COMPRESSED || t->dxgi_format == AGX_DXGI_B8G8R8A8_UNORM || t->width != 64 || t->height != 64 || t->size_bytes < AGX_GEN_TPL_RT_SIZE)
        add_reason(r, "render target %ux%u layout %u: the template renders a 64x64 compressed RGBA8 target of at least 0x%x bytes "
                   "(AGX UNRESOLVED(other-target-sizes))", t->width, t->height, t->layout, AGX_GEN_TPL_RT_SIZE);
    if (sc->ndraws != 1) {
        add_reason(r, "%u draws in one pass: the template draws once (AGX UNRESOLVED(multi-draw))", sc->ndraws);
        return;
    }
    d = &sc->draws[0];
    if (d->indexed)
        add_reason(r, "indexed draw: the template draws one non-indexed triangle (AGX UNRESOLVED(indexed))");
    if (d->count != 3 || d->instance_count != 1 || d->first != 0 || d->first_instance != 0)
        add_reason(r, "draw of %u vertices x %u instances from %u/%u: the template draws one triangle (3 vertices, 1 instance)",
                   d->count, d->instance_count, d->first, d->first_instance);
    else if (d->topology != AGX_TOPO_TRIANGLELIST)
        add_reason(r, "draw without a triangle list topology");
    if (d->pipeline == 0xffffffffu)
        add_reason(r, "draw without a pipeline state");
    else {
        const char *why = agx_front_pso_v0_reason(f, sc->pipes[d->pipeline].pso_id);

        if (why && *why)
            add_reason(r, "pipeline %u: %s", sc->pipes[d->pipeline].pso_id, why);
    }
    if (d->vb_mask != 1u)
        add_reason(r, "vertex buffers in slot mask 0x%x: the template reads slot 0 only", d->vb_mask);
    else if (d->vb[0].stride_bytes != AGX_GEN_TPL_VTX_STRIDE || d->vb[0].size_bytes < AGX_GEN_TPL_VTX_BYTES)
        add_reason(r, "vertex buffer view with stride %u: the template reads 3 vertices of 48 bytes from slot 0", d->vb[0].stride_bytes);
    if (d->has_texture || d->has_sampler)
        add_reason(r, "texture / sampler bound: the template draws without sampling (AGX UNRESOLVED(texture))");
    if (t->load_action != AGX_SCENE_CLEAR)
        add_reason(r, "draw without a clear of the target first: the template clears (AGX UNRESOLVED(load-pass))");
}

static void v0_check_list(const agx_front *f, const agx_flist *l, v0_reasons *r)
{
    uint32_t n = agx_cl_pass_count(&l->cl), i;
    agx_scene *sc;
    char why[200];

    if (n > 1)
        add_reason(r, "more than one render pass in a command list (a second clear, another target, a barrier between draws): "
                   "the template renders one pass (AGX UNRESOLVED(multi-pass))");
    sc = (agx_scene *)malloc(sizeof *sc);
    if (!sc) {
        add_reason(r, "out of memory building the scene");
        return;
    }
    for (i = 0; i < n && r->n < V0_MAX_REASONS; i++) {
        if (agx_front_scene(f, l, i, sc, why, sizeof why) != 0)
            add_reason(r, "pass %u: %s", i, why);
        else
            v0_check_pass(f, sc, r);
    }
    free(sc);
}

/* ------------------------------------------------------------------------------------------------ */
/* M2: memory registry, implicit vertex data, CPU readback of a render target                          */
/* ------------------------------------------------------------------------------------------------ */

int agx_front_mem_register(agx_front *f, const agx_kmt_alloc *a)
{
    if (!f || !a || !a->handle)
        return AGX_FRONT_E_ARG;
    for (uint32_t i = 0; i < FRONT_MAX_MEM; i++)
        if (!f->mem[i].handle) {
            f->mem[i] = *a;
            return AGX_FRONT_OK;
        }
    flog(f, "front: more than %u registered allocations", FRONT_MAX_MEM);
    return AGX_FRONT_E_NOMEM;
}

void agx_front_mem_unregister(agx_front *f, uint64_t handle)
{
    if (!f)
        return;
    for (uint32_t i = 0; i < FRONT_MAX_MEM; i++)
        if (f->mem[i].handle == handle)
            memset(&f->mem[i], 0, sizeof f->mem[i]);
}

static agx_kmt_alloc *mem_find(agx_front *f, uint64_t va, uint64_t len)
{
    for (uint32_t i = 0; i < FRONT_MAX_MEM; i++) {
        agx_kmt_alloc *a = &f->mem[i];

        if (a->handle && va >= a->gpu_va && va + len <= a->gpu_va + a->size)
            return a;
    }
    return NULL;
}

int agx_front_add_implicit_vb(agx_front *f, uint64_t vs_key, const void *data, uint32_t bytes, uint32_t stride)
{
    implicit_vb *iv = NULL;
    void *cpu = NULL;

    if (!f || !data || !bytes || !stride)
        return AGX_FRONT_E_ARG;
    for (uint32_t i = 0; i < FRONT_MAX_IMPLICIT && !iv; i++)
        if (!f->implicit[i].used)
            iv = &f->implicit[i];
    if (!iv)
        return AGX_FRONT_E_NOMEM;
    if (agx_kmt_alloc_buffer(f->kmt, bytes, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &iv->a) != AGX_KMT_OK)
        return AGX_FRONT_E_NOMEM;
    if (agx_kmt_lock(f->kmt, &iv->a, &cpu) != AGX_KMT_OK) {      /* unlocked again below: the generator locks it itself when a pass is built */
        (void)agx_kmt_free(f->kmt, &iv->a);
        return AGX_FRONT_E_NOMEM;
    }
    memcpy(cpu, data, bytes);
    (void)agx_kmt_unlock(f->kmt, &iv->a);
    iv->vs_key = vs_key;
    iv->bytes = bytes;
    iv->stride = stride;
    iv->used = 1;
    (void)agx_front_heap_register(f, &iv->a);
    return AGX_FRONT_OK;
}

void agx_front_prefill_target(agx_front *f, const agx_kmt_alloc *a, uint32_t width, uint32_t height)
{
    agx_front_prefill_target_ex(f, a, width, height, AGX_DXGI_R8G8B8A8_UNORM);
}

/* the tag plane of a compressed target of the format is pre-filled with the raw tag of its bytes per pixel (0x7f 4 B, 0x3f 2 B, 0x1f 1 B: py formats.py tag_fill) */
void agx_front_prefill_target_ex(agx_front *f, const agx_kmt_alloc *a, uint32_t width, uint32_t height, uint32_t dxgi_format)
{
    struct agx_fbc_surf sf;
    agx_kmt_alloc t;
    void *cpu = NULL;
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(agx_gen1_zs_class(dxgi_format) == 3 ? AGX_DXGI_R16_FLOAT : agx_gen1_zs_class(dxgi_format) ? AGX_DXGI_R8G8B8A8_UNORM : dxgi_format);   /* depth32_float: the plane of a 4-byte target, raw tag 0x7f (+ stencil8: its tag plane below); depth16: a 2-byte target, 0x3f */

    unsigned fbcf = AGX_FBC_RGBA8;

    if (!f || !a || !rf || rb_fmt(rf->dxgi, &fbcf) != 0 || agx_fbc_layout(&sf, width, height, fbcf, 1, 1) != AGX_OK || (uint64_t)sf.data_bytes + sf.tag_bytes > a->size)
        return;
    t = *a;
    if (agx_kmt_lock(f->kmt, &t, &cpu) != AGX_KMT_OK)
        return;
    memset(cpu, 0, (size_t)a->size);
    memset((uint8_t *)cpu + sf.data_bytes, (int)rf->tag_fill, sf.tag_bytes);
    {
        agx_gen1_zls zl;

        if (agx_gen1_zs_class(dxgi_format) == 2 && agx_gen1_zls_size(dxgi_format, width, height, &zl) == 0 && zl.alloc <= a->size)
            memset((uint8_t *)cpu + zl.stencil_off + zl.stencil_data, 0x1f, zl.stencil_tag);    /* py build.py depth_rt runs: the stencil tag plane 0x1f (a 1-byte plane) */
    }
    (void)agx_kmt_unlock(f->kmt, &t);
}

/* swap2: the same pre-fill as agx_front_prefill_target_ex, as a description the KMD writes at the first residency of a GPU-only target (AGX_PREFILL_PACK); 0 when the format has no compressed layout
 * or the planes do not fit alloc_bytes */
uint64_t agx_front_prefill_desc(uint32_t width, uint32_t height, uint32_t dxgi_format, uint64_t alloc_bytes)
{
    struct agx_fbc_surf sf;
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(agx_gen1_zs_class(dxgi_format) == 3 ? AGX_DXGI_R16_FLOAT : agx_gen1_zs_class(dxgi_format) ? AGX_DXGI_R8G8B8A8_UNORM : dxgi_format);   /* depth + stencil8: the depth plane's run only; depth16: the plane of a 2-byte target */
    unsigned fbcf = AGX_FBC_RGBA8;

    if (!rf || rb_fmt(rf->dxgi, &fbcf) != 0 || agx_fbc_layout(&sf, width, height, fbcf, 1, 1) != AGX_OK || sf.tag_bytes == 0 || (uint64_t)sf.data_bytes + sf.tag_bytes > alloc_bytes)
        return 0;
    return AGX_PREFILL_PACK(sf.data_bytes, sf.tag_bytes, rf->tag_fill);
}

uint32_t agx_front_uploads_done(const agx_front *f)
{
    return f ? f->uploads_done : 0;
}

uint32_t agx_front_defer_jobs(const agx_front *f) { return f ? f->defer_jobs : 0; }
uint32_t agx_front_deep_jobs(const agx_front *f) { return f ? f->deep_jobs : 0; }
uint32_t agx_front_code_same_jobs(const agx_front *f) { return f ? f->code_same_jobs : 0; }
uint32_t agx_front_readbacks_done(const agx_front *f)
{
    return f ? f->readbacks_done : 0;
}

/* the DXGI formats the readback accepts: the render-target formats (agx_gen1_rt_format): the storage format of the framebuffer codec (agx_fbc) of each.  The readback copies the decoded texels as
 * stored (a D3D copy is bit-exact): rgba8 / snorm bytes (28, 31) -> rgba8, sRGB (29) -> srgba8, bgra8 / bgra8 sRGB / bgrx8 (87, 91, 88), r8 (61), rg8 (49), rgba16f (10), rg16f (34), r16f (54), r32f (41),
 * rgba32f (2), rgb10a2 (24) */
static int rb_fmt(uint32_t dxgi, unsigned *fbc)
{
    switch (dxgi) {
    case AGX_DXGI_R8G8B8A8_UNORM:
    case AGX_DXGI_R8G8B8A8_SNORM: *fbc = AGX_FBC_RGBA8; return 0;
    case AGX_DXGI_R8G8B8A8_UNORM_SRGB: *fbc = AGX_FBC_SRGBA8; return 0;
    case AGX_DXGI_B8G8R8A8_UNORM:
    case AGX_DXGI_B8G8R8A8_UNORM_SRGB:
    case AGX_DXGI_B8G8R8X8_UNORM: *fbc = AGX_FBC_BGRA8; return 0;
    case AGX_DXGI_R8_UNORM:
    case AGX_DXGI_A8_UNORM: *fbc = AGX_FBC_R8; return 0;      /* round 21a: the alpha byte is the r8 byte */
    case AGX_DXGI_R8G8_UNORM: *fbc = AGX_FBC_RG8; return 0;
    case AGX_DXGI_R16G16B16A16_FLOAT: *fbc = AGX_FBC_RGBA16F; return 0;
    case AGX_DXGI_R16G16_FLOAT: *fbc = AGX_FBC_RG16F; return 0;
    case AGX_DXGI_R16_FLOAT: *fbc = AGX_FBC_R16F; return 0;
    case AGX_DXGI_R32_FLOAT: *fbc = AGX_FBC_R32F; return 0;
    case AGX_DXGI_R32G32B32A32_FLOAT: *fbc = AGX_FBC_RGBA32F; return 0;
    case AGX_DXGI_R10G10B10A2_UNORM: *fbc = AGX_FBC_RGB10A2; return 0;
    case 3:                     /* ALULINK: R32G32B32A32_UINT / SINT: the codec moves bits, the rgba32 storage is exact for integers */
    case 4:
        *fbc = AGX_FBC_RGBA32F; return 0;
    }
    return agx_front_fmtall_codec(dxgi, fbc);
}

int agx_front_rt_fbc_format(uint32_t dxgi, unsigned *fbc)
{
    return rb_fmt(dxgi, fbc);
}

/* DEPTHRB: the CPU readback of a depth(-stencil) texture.  The depth plane of a depth resource is the lossless-compressed plane of a 4-byte colour target (D32F; D16: 2 bytes), the stencil plane of
 * D24S8 / D32S8X24 a 1-byte one at agx_gen1_zls.stencil_off; agx_fbc decodes them as depth32f / r16u / stencil8 (host proof: tests/agxumd_host/test_depthrb.c on captured planes, DEPTHRB.md).
 * The destination footprint says what is written: the D3D11 packed texel (D24S8: unorm24 depth | stencil << 24; D32S8X24: float depth, stencil byte at +4, 3 zero bytes), a depth-only or
 * stencil-only plane footprint (D3D12 planes: subresource 0 depth, subresource 1 stencil), or the plain depth word. */
enum { DRB_NONE = 0, DRB_F32, DRB_U16, DRB_U24, DRB_U24S8, DRB_F32S8, DRB_S8, DRB_S8_HI, DRB_S8_B4 };
enum { DX_R32G8X24_TL = 19, DX_D32S8 = 20, DX_R32X8X24_TL = 21, DX_X32G8X24 = 22, DX_R32_TL = 39, DX_D32 = 40, DX_R32F = 41, DX_R24G8_TL = 44, DX_D24S8 = 45, DX_R24X8 = 46, DX_X24G8 = 47,
       DX_R16_TL = 53, DX_D16 = 55, DX_R16U = 56, DX_R8_TL = 60, DX_R8U = 61, DX_R8UI = 62 };

/* (resource format, subresource, footprint format) -> mode and the bytes of one destination texel; 0 or a reason */
static const char *depth_rb_mode(uint32_t src, uint32_t sub, uint32_t dst, unsigned *mode, unsigned *obpp)
{
    const int d32 = src == DX_D32S8 || src == DX_R32G8X24_TL, d24 = src == DX_D24S8 || src == DX_R24G8_TL;

    *mode = DRB_NONE;
    *obpp = 0;
    if (!agx_gen1_zs_class(src))
        return "the source is not a depth format of the generator";
    if (sub == 0) {
        if (src == DX_D32 && (dst == DX_D32 || dst == DX_R32_TL || dst == DX_R32F)) { *mode = DRB_F32; *obpp = 4; }
        else if ((src == DX_D16 || src == DX_R16_TL) && (dst == DX_D16 || dst == DX_R16_TL || dst == DX_R16U || dst == 54u)) { *mode = DRB_U16; *obpp = 2; }
        else if (d24 && (dst == DX_D24S8 || dst == DX_R24G8_TL)) { *mode = DRB_U24S8; *obpp = 4; }
        else if (d24 && dst == DX_R24X8) { *mode = DRB_U24; *obpp = 4; }
        else if (d32 && (dst == DX_D32S8 || dst == DX_R32G8X24_TL)) { *mode = DRB_F32S8; *obpp = 8; }
        else if (d32 && (dst == DX_R32X8X24_TL || dst == DX_R32_TL || dst == DX_R32F)) { *mode = DRB_F32; *obpp = 4; }
    } else if (sub == 1 && (d24 || d32)) {
        if (dst == DX_R8_TL || dst == DX_R8U || dst == DX_R8UI) { *mode = DRB_S8; *obpp = 1; }
        else if (d24 && dst == DX_X24G8) { *mode = DRB_S8_HI; *obpp = 4; }
        else if (d32 && dst == DX_X32G8X24) { *mode = DRB_S8_B4; *obpp = 8; }
    }
    return *mode ? NULL : "this (resource format, subresource, footprint format) combination of a depth texture is not read back";
}

/* the bytes one destination texel of `mode` holds, from the decoded depth word (float bits / 16-bit unorm) and the stencil byte (a texel the plane does not name is 0) */
static void depth_rb_texel(unsigned mode, uint32_t dword, unsigned st, uint8_t *o)
{
    uint32_t v = 0, hi = 0;

    switch (mode) {
    case DRB_F32: v = dword; break;
    case DRB_U16: v = dword & 0xffffu; break;
    case DRB_U24:
    case DRB_U24S8: {                                   /* D3D11 FLOAT -> UNORM: saturate (NaN = 0), scale by 2^24 - 1, round to nearest */
        float fl;
        double d;

        memcpy(&fl, &dword, 4);
        d = fl > 0.0f ? (fl < 1.0f ? (double)fl : 1.0) : 0.0;
        v = (uint32_t)(d * 16777215.0 + 0.5);
        if (mode == DRB_U24S8)
            v |= (uint32_t)st << 24;
        break;
    }
    case DRB_F32S8: v = dword; hi = st; break;
    case DRB_S8: v = st; break;
    case DRB_S8_HI: v = (uint32_t)st << 24; break;
    case DRB_S8_B4: hi = st; break;
    }
    o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8); o[2] = (uint8_t)(v >> 16); o[3] = (uint8_t)(v >> 24);
    if (mode == DRB_F32S8 || mode == DRB_S8_B4) {
        o[4] = (uint8_t)hi; o[5] = o[6] = o[7] = 0;
    }
}

/* the bytes of one destination texel of a depth readback (agx_copy_resource copies name the format of the source; 0 = not a depth readback shape) */
static uint32_t depth_rb_bpp(uint32_t src_format)
{
    unsigned mode, obpp;

    return depth_rb_mode(src_format, 0, src_format, &mode, &obpp) == NULL ? obpp : 0;
}

/* MSAAFIX6: a compressed colour target whose tag plane is still the driver's pre-fill (every subtile one raw record) and whose decoded picture is all zero was never written by the GPU: logged once per
 * resource.  Apple's resolve destination of g6_ms4_sar640 decodes right with the same decoder (host test), so an all-zero readback of a resolve destination means the pass did not store there. */
static void msaa_untouched_note(agx_front *f, uint32_t rid, const struct agx_fbc_surf *ps, const uint8_t *tags, const uint8_t *img, size_t n, unsigned bpp)
{
    size_t i;
    uint32_t seen = 0;

    if (!ps->tag_bytes || agx_fbc_rec_size(bpp, tags[0]) != 32u * bpp)      /* not the raw record of the pre-fill (a target cleared to zero holds solid records) */
        return;
    for (i = 0; i < ps->tag_bytes; i++)
        if (tags[i] != tags[0])
            return;
    for (i = 0; i < n; i++)
        if (img[i])
            return;
    for (i = 0; i < f->untouched_n && i < 8u; i++)
        seen |= f->untouched_id[i] == rid;
    if (seen)
        return;
    if (f->untouched_n < 8u)
        f->untouched_id[f->untouched_n++] = rid;
    flog(f, "readback: resource %u: all %u tag bytes are 0x%02x and every decoded byte is zero: the GPU never wrote this target (a resolve destination: the pass did not store the resolve there)", (unsigned)rid, (unsigned)ps->tag_bytes, tags[0]);
}

static int run_readback(agx_front *f, const agx_copy_readback *c)
{
    struct agx_fbc_surf s, ss = { 0 };
    unsigned fmt = 0, bpp = 0, mode = DRB_NONE, obpp = 0;
    uint32_t x0 = 0, y0 = 0, x1 = c->src_width, y1 = c->src_height, w, h, y, x, st_off = 0;
    uint64_t span = 0;
    agx_kmt_alloc *src, *dst;
    int lock_src = 0, lock_dst = 0, rc = -1;
    void *scpu = NULL, *dcpu = NULL;
    uint8_t *img = NULL, *simg = NULL;
    const int colour = rb_fmt(c->src_format, &fmt) == 0 && c->dst_format == c->src_format && c->src_subresource == 0;

    if (colour) {
        obpp = bpp = agx_fbc_bpp(fmt);
    } else {
        const char *why = c->src_layout == AGX_LAYOUT_COMPRESSED ? depth_rb_mode(c->src_format, c->src_subresource, c->dst_format, &mode, &obpp) : "a depth texture is read back from its compressed storage only";
        agx_gen1_zls zl;

        if (why || agx_gen1_zls_size(c->src_format, c->src_width, c->src_height, &zl) != 0) {
            flog(f, "readback: only subresource 0 of a texture of a render-target format (agx_gen1_rt_format) into the same format, or a depth texture (D32_FLOAT, D16_UNORM, D24_UNORM_S8_UINT, D32_FLOAT_S8X24_UINT: "
                    "subresource 0 = depth plane or the packed texel, subresource 1 = stencil plane) into a footprint of its planes, is supported (src format %u dst format %u subresource %u%s%s)",
                 c->src_format, c->dst_format, c->src_subresource, why ? ": " : "", why ? why : "");
            return -1;
        }
        st_off = zl.stencil_off;
        fmt = mode == DRB_U16 ? AGX_FBC_R16U : mode == DRB_S8 || mode == DRB_S8_HI || mode == DRB_S8_B4 ? AGX_FBC_STENCIL8 : AGX_FBC_DEPTH32F;
        bpp = agx_fbc_bpp(fmt);
    }
    if (c->has_box) {
        if (c->box[0] < 0 || c->box[1] < 0 || c->box[3] <= c->box[0] || c->box[4] <= c->box[1] || (uint32_t)c->box[3] > c->src_width || (uint32_t)c->box[4] > c->src_height || c->box[2] != 0 || c->box[5] != 1) {
            flog(f, "readback: bad box");
            return -1;
        }
        x0 = (uint32_t)c->box[0]; y0 = (uint32_t)c->box[1]; x1 = (uint32_t)c->box[3]; y1 = (uint32_t)c->box[4];
    }
    w = x1 - x0;
    h = y1 - y0;
    if (c->dst_row_pitch < w * obpp) {
        flog(f, "readback: pitch %u < row bytes %u", c->dst_row_pitch, w * obpp);
        return -1;
    }
    if ((c->src_layout == AGX_LAYOUT_COMPRESSED ? rt_layout_id(f, c->src_resource_id, &s, c->src_width, c->src_height, fmt) : agx_fbc_layout(&s, c->src_width, c->src_height, fmt, 1, 0)) != AGX_OK) {
        flog(f, "readback: no layout for %ux%u", c->src_width, c->src_height);
        return -1;
    }
    if (c->src_layout != AGX_LAYOUT_COMPRESSED && c->src_pitch && c->src_pitch < c->src_width * bpp) {
        flog(f, "readback: source pitch %u < row bytes %u", c->src_pitch, c->src_width * bpp);
        return -1;
    }
    span = c->zv.on ? c->zv.alloc_bytes : c->src_layout == AGX_LAYOUT_COMPRESSED ? (uint64_t)s.data_bytes + s.tag_bytes
           : c->src_pitch ? (uint64_t)c->src_pitch * (c->src_height - 1) + (uint64_t)c->src_width * bpp : (uint64_t)c->src_width * c->src_height * bpp;
    if (mode == DRB_S8 || mode == DRB_S8_HI || mode == DRB_S8_B4 || mode == DRB_U24S8 || mode == DRB_F32S8) {     /* the stencil plane: its own 1-byte target at st_off of the allocation */
        if (rt_layout(&ss, c->src_width, c->src_height, AGX_FBC_STENCIL8) != AGX_OK) {
            flog(f, "readback: no stencil layout for %ux%u", c->src_width, c->src_height);
            return -1;
        }
        if (mode == DRB_S8 || mode == DRB_S8_HI || mode == DRB_S8_B4)
            s = ss;
        if (!c->zv.on)
            span = (uint64_t)st_off + ss.data_bytes + ss.tag_bytes;
    }
    src = mem_find(f, c->src_va, span);
    dst = c->dst_buf ? NULL : mem_find(f, c->dst_va, (uint64_t)c->dst_row_pitch * (h - 1) + (uint64_t)w * obpp);
    if (!src || (!dst && !c->dst_buf)) {
        flog(f, "readback: the %s (va 0x%llx) is not a registered allocation", src ? "destination" : "source", (unsigned long long)(src ? c->dst_va : c->src_va));
        return -1;
    }
    (void)agx_kmt_defer_settle(f->kmt, src->gpu_va, src->size);   /* PERF.md section 13: a kept CPU view (src->cpu) reads or writes without a new lock: deferred target invalidates first */
    if (!(scpu = src->cpu)) {
        if (agx_kmt_lock(f->kmt, src, &scpu) != AGX_KMT_OK) { flog(f, "readback: lock of the source failed"); return -1; }
        lock_src = 1;
    }
    if (dst) {
    (void)agx_kmt_defer_settle(f->kmt, dst->gpu_va, dst->size);   /* PERF.md section 13: a kept CPU view (dst->cpu) reads or writes without a new lock: deferred target invalidates first */
    if (!(dcpu = dst->cpu)) {
        if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "readback: lock of the destination failed"); goto out; }
        lock_dst = 1;
    }
    } else
        dcpu = c->dst_buf;
    img = (uint8_t *)malloc((size_t)c->src_width * c->src_height * bpp);
    if (!img)
        goto out;
    {
        const uint8_t *base = (const uint8_t *)scpu + (c->src_va - src->gpu_va);
        const int stencil_only = mode == DRB_S8 || mode == DRB_S8_HI || mode == DRB_S8_B4;
        unsigned pass;

        for (pass = 0; pass < 2; pass++) {
            /* pass 0: the plane `s` describes (colour, depth, or the stencil alone); pass 1: the stencil plane of a packed texel (U24S8, F32S8) into simg */
            const struct agx_fbc_surf *ps = pass ? &ss : &s;
            const uint8_t *pb = pass || stencil_only ? base + st_off : base;
            const uint8_t *tpb = pb + ps->data_bytes;
            if (c->zv.on) {                  /* GG3B: the plane and its tags are named by the view (the tags are not right behind the data of a chain / array allocation) */
                pb = base + (pass || stencil_only ? c->zv.stencil_off : c->zv.depth_off);
                tpb = base + (pass || stencil_only ? c->zv.stencil_tag_off : c->zv.depth_tag_off);
            }
            uint8_t *out = pass ? simg : img;

            if (pass) {
                if (mode != DRB_U24S8 && mode != DRB_F32S8)
                    break;
                simg = (uint8_t *)malloc((size_t)c->src_width * c->src_height);
                if (!simg)
                    goto out;
                out = simg;
            }
            if (c->src_layout == AGX_LAYOUT_COMPRESSED) {
                struct agx_fbc_stats st;

                memset(&st, 0, sizeof st);
                if (agx_fbc_decode(ps, pb, ps->data_bytes, tpb, ps->tag_bytes, out, (size_t)c->src_width * c->src_height * (pass ? 1u : bpp), &st) != AGX_OK) {
                    flog(f, "readback: the compressed target does not decode");
                    goto out;
                }
                if (st.unknown)
                    flog(f, "readback: %u subtiles of the target hold records the decoder does not know", st.unknown);
                if ((agx_gg_bits() & AGX_GG_MSAA) && colour && !pass && f->log)     /* MSAAFIX6: tell a resolve the GPU never wrote from a decode problem (the decoder reads Apple's resolve destination right) */
                    msaa_untouched_note(f, c->src_resource_id, ps, tpb, img, (size_t)c->src_width * c->src_height * bpp, bpp);
            } else if (c->src_pitch) {               /* a RW texture's linear rows at the resource pitch (INTEGRATION.md 026) */
                for (y = 0; y < c->src_height; y++)
                    memcpy(out + (size_t)y * c->src_width * bpp, pb + (size_t)y * c->src_pitch, (size_t)c->src_width * bpp);
            } else {
                memcpy(out, pb, (size_t)c->src_width * c->src_height * bpp);
            }
        }
    }
    for (y = 0; y < h; y++) {
        uint8_t *drow = (uint8_t *)dcpu + (dst ? c->dst_va - dst->gpu_va : 0) + (uint64_t)y * c->dst_row_pitch;
        const size_t srow = (size_t)(y0 + y) * c->src_width + x0;

        if (mode == DRB_NONE) {
            memcpy(drow, img + srow * bpp, (size_t)w * bpp);
            continue;
        }
        for (x = 0; x < w; x++) {
            uint32_t dword = 0;
            uint8_t texel[8];

            if (mode == DRB_F32 || mode == DRB_F32S8 || mode == DRB_U24 || mode == DRB_U24S8)
                memcpy(&dword, img + (srow + x) * 4, 4);
            else if (mode == DRB_U16)
                dword = (uint32_t)img[(srow + x) * 2] | (uint32_t)img[(srow + x) * 2 + 1] << 8;
            depth_rb_texel(mode, dword, simg ? simg[srow + x] : (mode == DRB_S8 || mode == DRB_S8_HI || mode == DRB_S8_B4) ? img[srow + x] : 0u, texel);
            memcpy(drow + (size_t)x * obpp, texel, obpp);
        }
    }
    f->readbacks_done++;
    rc = 0;
out:
    free(img);
    free(simg);
    if (lock_dst)
        (void)agx_kmt_unlock(f->kmt, dst);
    if (lock_src)
        (void)agx_kmt_unlock(f->kmt, src);
    return rc;
}

/* D.24 (101 DisplayMode 3: 10 of DWM's 63 device removals): CopyTextureRegion buffer -> a COMPRESSED texture (a render target the application also samples: DWM's 32x32 / 48x48 BGRA8 surfaces).
 * The CPU writes the target's own data + tag planes the way the generator stores them (agx_fbc, the layout the readback decodes and D.7 samples in place): the target is decoded (unless the copy
 * covers all of it), the footprint's rows go into the picture, the picture is encoded back.  Level 0 of a one-level target of a render-target format (agx_front_rt_fbc_format).  Order: the upload runs
 * before the passes of its list (run_uploads), like every CPU upload: a clear / draw of the SAME list into this target that the application put before the copy would land after it. */
/* S1-W1 DEPTHUP (Wine gather_c): the depth-class formats of a depth texture with an SRV (R32_TYPELESS 39 / D32_FLOAT 40 -> the R32F plane, R16_TYPELESS 53 / D16_UNORM 55 -> the R16 unorm plane;
 * DEPTHSRV.md fact 1: the ZLS-written plane is its colour twin's plane) */
static int depthup_fmt(uint32_t dxgi, unsigned *fbc)
{
    switch (dxgi) {
    case 39: case 40: *fbc = AGX_FBC_R32F; return 0;   /* D16COPY implies only the 16-bit half */
    case 53: case 55: *fbc = AGX_FBC_R16U; return 0;
    }
    return -1;
}

/* UPLOADPLAIN (NV12B-DECODE): convert a compressed rendered target to the plain twiddled form in place (decode, mark the resource id nocomp, encode plain: the data plane keeps its size, the tag plane is no
 * longer used).  Why: the GPU keeps tags it has read (hardware 2026-11-29, nvprobe13: draw -> GPU read -> CPU re-encode (tag 0xb4 -> raw 0x1f) -> GPU read of the same VA = 0xff for every texel, also with the same
 * data, also after an unrelated job, after a PS read instead of the compute read, and with every cache-scope / defer / async knob off; a new VA or a GPU draw over the target cures it): CPU writes of a tag
 * plane the GPU has cached are not seen.  A plain surface has no tag plane to go stale.  The caller (agx_d11_update) holds the list idle.  0 = done, -1 = not converted (nothing changed) */
int agx_front_make_plain(agx_front *f, uint64_t va, uint32_t rid, uint32_t w, uint32_t h, uint32_t dxgi)
{
    struct agx_fbc_surf sc, sp;
    unsigned fmt;
    agx_kmt_alloc *a;
    void *cpu = NULL;
    int lock = 0, rc = -1;
    uint8_t *img = NULL;
    size_t n;

    if (!f || rb_fmt(dxgi, &fmt) != 0 || agx_front_nocomp_get(f, rid))
        return -1;
    if (agx_fbc_layout(&sc, w, h, fmt, 1, agx_gen1_rt_compressed_nc(w, h, 0)) != AGX_OK || !sc.compressed)
        return -1;
    if (agx_fbc_layout(&sp, w, h, fmt, 1, 0) != AGX_OK)
        return -1;
    a = mem_find(f, va, (uint64_t)sc.data_bytes + sc.tag_bytes);
    if (!a)
        return -1;
    (void)agx_kmt_defer_settle(f->kmt, a->gpu_va, a->size);
    if (!(cpu = a->cpu)) {
        if (agx_kmt_lock(f->kmt, a, &cpu) != AGX_KMT_OK)
            return -1;
        lock = 1;
    }
    n = (size_t)w * h * sc.bpp;
    img = (uint8_t *)calloc(1, n);
    if (img) {
        uint8_t *base = (uint8_t *)cpu + (va - a->gpu_va);
        if (agx_fbc_decode(&sc, base, sc.data_bytes, base + sc.data_bytes, sc.tag_bytes, img, n, NULL) == AGX_OK && agx_front_nocomp_set(f, rid, 1) == 0 &&
            agx_fbc_encode_plain(&sp, img, n, base, sp.data_bytes) == AGX_OK) {
            flog(f, "NV12B make_plain: %ux%u fmt %u data 0x%x -> plain (tag plane 0x%x unused)", w, h, fmt, sp.data_bytes, sc.tag_bytes);
            rc = 0;
        }
    }
    free(img);
    if (lock)
        (void)agx_kmt_unlock(f->kmt, a);
    return rc;
}

static int run_upload_compressed(agx_front *f, const agx_copy_texture *c)
{
    struct agx_fbc_surf s;
    unsigned fmt, bpp;
    uint32_t x0 = 0, y0 = 0, x1 = c->src_width, y1 = c->src_height, cw, ch, y, mips = c->dst_mips ? c->dst_mips : 1u;
    agx_kmt_alloc *src, *dst;
    void *scpu = NULL, *dcpu = NULL;
    int lock_src = 0, lock_dst = 0, rc = -1;
    uint8_t *img = NULL, *base;
    size_t n;

    if ((depthup_fmt(c->dst_format, &fmt) != 0 && rb_fmt(c->dst_format, &fmt) != 0) || c->dst_subresource != 0 || mips != 1 || c->dst_z) {
        flog(f, "upload: into a compressed (rendered) texture: level 0 of a one-level texture of a render-target format is supported (format %u, subresource %u of %u levels)", c->dst_format, c->dst_subresource, mips);
        return -1;
    }
    if (c->has_box) {
        if (c->box[0] < 0 || c->box[1] < 0 || c->box[2] != 0 || c->box[5] != 1 || c->box[3] <= c->box[0] || c->box[4] <= c->box[1] || (uint32_t)c->box[3] > c->src_width || (uint32_t)c->box[4] > c->src_height) {
            flog(f, "upload: the source box is empty, has a depth or lies outside the %ux%u footprint", c->src_width, c->src_height);
            return -1;
        }
        x0 = (uint32_t)c->box[0]; y0 = (uint32_t)c->box[1]; x1 = (uint32_t)c->box[3]; y1 = (uint32_t)c->box[4];
    }
    cw = x1 - x0;
    ch = y1 - y0;
    bpp = agx_fbc_bpp(fmt);
    if (c->dst_x + cw > c->dst_width || c->dst_y + ch > c->dst_height || c->src_row_pitch < (x0 + cw) * bpp) {
        flog(f, "upload: %ux%u texels at (%u,%u) do not fit the %ux%u compressed texture (or the pitch %u is short)", cw, ch, c->dst_x, c->dst_y, c->dst_width, c->dst_height, c->src_row_pitch);
        return -1;
    }
    if (rt_layout_id(f, c->dst_resource_id, &s, c->dst_width, c->dst_height, fmt) != AGX_OK) {      /* TYPELESS2 / D.29: a target with a side under 16 px is plain twiddled (no tag plane): the Morton texels are written */
        flog(f, "upload: no compressed layout for %ux%u", c->dst_width, c->dst_height);
        return -1;
    }
    src = mem_find(f, c->src_va + (uint64_t)y0 * c->src_row_pitch, (uint64_t)c->src_row_pitch * (ch - 1) + (uint64_t)(x0 + cw) * bpp);
    dst = mem_find(f, c->dst_va, (uint64_t)s.data_bytes + s.tag_bytes);
    if (!src || !dst) {
        flog(f, "upload: the %s (va 0x%llx) is not a registered allocation", src ? "compressed texture" : "source buffer", (unsigned long long)(src ? c->dst_va : c->src_va));
        return -1;
    }
    (void)agx_kmt_defer_settle(f->kmt, src->gpu_va, src->size);
    if (!(scpu = src->cpu)) {
        if (agx_kmt_lock(f->kmt, src, &scpu) != AGX_KMT_OK) { flog(f, "upload: lock of the source failed"); return -1; }
        lock_src = 1;
    }
    (void)agx_kmt_defer_settle(f->kmt, dst->gpu_va, dst->size);
    if (!(dcpu = dst->cpu)) {
        if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "upload: lock of the compressed texture failed"); goto out; }
        lock_dst = 1;
    }
    n = (size_t)c->dst_width * c->dst_height * bpp;
    img = (uint8_t *)calloc(1, n);
    if (!img)
        goto out;
    base = (uint8_t *)dcpu + (c->dst_va - dst->gpu_va);
    if ((c->dst_x || c->dst_y || cw != c->dst_width || ch != c->dst_height) &&
        agx_fbc_decode(&s, base, s.data_bytes, base + s.data_bytes, s.tag_bytes, img, n, NULL) != AGX_OK) {
        flog(f, "upload: the compressed texture does not decode (a part of it is written: the rest is kept)");
        goto out;
    }
    for (y = 0; y < ch; y++)
        memcpy(img + ((size_t)(c->dst_y + y) * c->dst_width + c->dst_x) * bpp, (const uint8_t *)scpu + (c->src_va - src->gpu_va) + (uint64_t)(y0 + y) * c->src_row_pitch + (uint64_t)x0 * bpp, (size_t)cw * bpp);
    if (rt_put(&s, img, n, base) != AGX_OK) {
        flog(f, "upload: the picture does not encode into the compressed texture");
        goto out;
    }
    f->uploads_done++;
    rc = 0;
out:
    free(img);
    if (lock_dst)
        (void)agx_kmt_unlock(f->kmt, dst);
    if (lock_src)
        (void)agx_kmt_unlock(f->kmt, src);
    return rc;
}

/* CopyTextureRegion buffer -> texture, the CPU upload (no GPU copy pass is proven): the footprint's rows (or the sub-box of it) go into the texture's own allocation, linear: level `dst_subresource`
 * of the chain (agx_gen1_mip_offset; level 0 = the start, rows of the resource pitch), at (dst_x, dst_y).  The generator swizzles them into the texture's GPU layout (Morton / twiddled storage + tag plane,
 * agxumd_gen1.c build_texture) when a pass samples the texture, so the texture may be sampled by a list other than the one that uploaded it.  Any sampled format (agx_gen1_tex_format, block formats
 * in whole blocks), any mip level of the chain, any sub-box (UpdateSubresource of D3D11On12); a copy that does not fit the level, a box with a depth, another format: refused with the reason. */
static int run_upload(agx_front *f, const agx_copy_texture *c)
{
    const agx_gen1_texfmt *tf = agx_gen1_tex_format(c->dst_format);
    unsigned dup_fmt = 0;
    agx_kmt_alloc *src, *dst;
    void *scpu = NULL, *dcpu = NULL;
    int lock_src = 0, lock_dst = 0, rc = -1;
    uint32_t y, lv = c->dst_subresource, lw, lh, bw, bh, x0 = 0, y0 = 0, x1, y1, cw, ch, rowb, rows, dpitch, mips = c->dst_mips ? c->dst_mips : 1u;
    uint64_t doff, soff;

    if (c->dst_va == 0)
        return 0;                        /* a recorder that names no destination memory (host tests): the scene's mip_up path carries the bytes */
    if (c->src_format == c->dst_format && c->dst_layout == AGX_LAYOUT_COMPRESSED && c->src_depth <= 1 && (tf || depthup_fmt(c->dst_format, &dup_fmt) == 0))
        return run_upload_compressed(f, c);
    if (!tf || c->src_format != c->dst_format || c->dst_layout != AGX_LAYOUT_LINEAR || c->src_depth > 1) {
        flog(f, "upload: a linear texture of a sampled format (agx_gen1_tex_format) from a footprint of the same format is supported (dst format %u src format %u layout %u depth %u)",
             c->dst_format, c->src_format, c->dst_layout, c->src_depth);
        return -1;
    }
    if (lv >= mips) {
        flog(f, "upload: subresource %u of a texture with %u mip level(s)", lv, mips);
        return -1;
    }
    bw = tf->bw > 1 ? tf->bw : 1u;
    bh = tf->bh > 1 ? tf->bh : 1u;
    lw = c->dst_width >> lv ? c->dst_width >> lv : 1u;
    lh = c->dst_height >> lv ? c->dst_height >> lv : 1u;
    x1 = c->src_width;
    y1 = c->src_height;
    if (c->has_box) {
        if (c->box[0] < 0 || c->box[1] < 0 || c->box[2] != 0 || c->box[5] != 1 || c->box[3] <= c->box[0] || c->box[4] <= c->box[1] || (uint32_t)c->box[3] > c->src_width || (uint32_t)c->box[4] > c->src_height) {
            flog(f, "upload: the source box (%d,%d,%d)-(%d,%d,%d) is empty, has a depth or lies outside the %ux%u footprint", c->box[0], c->box[1], c->box[2], c->box[3], c->box[4], c->box[5], c->src_width, c->src_height);
            return -1;
        }
        x0 = (uint32_t)c->box[0]; y0 = (uint32_t)c->box[1]; x1 = (uint32_t)c->box[3]; y1 = (uint32_t)c->box[4];
    }
    cw = x1 - x0;
    ch = y1 - y0;
    if (c->dst_z || c->dst_x + cw > lw || c->dst_y + ch > lh) {
        flog(f, "upload: %ux%u texels at (%u,%u,%u) do not fit level %u (%ux%u)", cw, ch, c->dst_x, c->dst_y, c->dst_z, lv, lw, lh);
        return -1;
    }
    if ((x0 % bw) || (y0 % bh) || (c->dst_x % bw) || (c->dst_y % bh) || ((cw % bw) && c->dst_x + cw != lw) || ((ch % bh) && c->dst_y + ch != lh)) {
        flog(f, "upload: a block-compressed copy must start on and cover whole %ux%u blocks (box %u,%u %ux%u -> %u,%u)", bw, bh, x0, y0, cw, ch, c->dst_x, c->dst_y);
        return -1;
    }
    rowb = agx_gen1_tex_row_bytes(tf, cw);                 /* bytes of one copied row (of a block row) */
    rows = agx_gen1_tex_rows(tf, ch);
    dpitch = lv == 0 ? c->dst_pitch : agx_gen1_mip_pitch(tf, c->dst_width, lv);
    doff = (lv ? agx_gen1_mip_offset(tf, c->dst_width, c->dst_height, lv) : 0) + (uint64_t)(c->dst_y / bh) * dpitch + (uint64_t)(c->dst_x / bw) * tf->bpp;
    soff = (uint64_t)(y0 / bh) * c->src_row_pitch + (uint64_t)(x0 / bw) * tf->bpp;
    if (c->src_row_pitch < rowb + (uint64_t)(x0 / bw) * tf->bpp || dpitch < rowb + (uint64_t)(c->dst_x / bw) * tf->bpp) {
        flog(f, "upload: pitch %u / %u < row bytes %u", c->src_row_pitch, dpitch, rowb);
        return -1;
    }
    src = mem_find(f, c->src_va + soff, (uint64_t)c->src_row_pitch * (rows - 1) + (uint64_t)rowb);
    dst = mem_find(f, c->dst_va + doff, (uint64_t)dpitch * (rows - 1) + (uint64_t)rowb);
    if (!src || !dst) {
        flog(f, "upload: the %s (va 0x%llx) is not a registered allocation", src ? "texture" : "source buffer", (unsigned long long)(src ? c->dst_va + doff : c->src_va + soff));
        return -1;
    }
    (void)agx_kmt_defer_settle(f->kmt, src->gpu_va, src->size);   /* PERF.md section 13: a kept CPU view (src->cpu) reads or writes without a new lock: deferred target invalidates first */
    if (!(scpu = src->cpu)) {
        if (agx_kmt_lock(f->kmt, src, &scpu) != AGX_KMT_OK) { flog(f, "upload: lock of the source failed"); return -1; }
        lock_src = 1;
    }
    (void)agx_kmt_defer_settle(f->kmt, dst->gpu_va, dst->size);   /* PERF.md section 13: a kept CPU view (dst->cpu) reads or writes without a new lock: deferred target invalidates first */
    if (!(dcpu = dst->cpu)) {
        if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "upload: lock of the texture failed"); goto out; }
        lock_dst = 1;
    }
    for (y = 0; y < rows; y++)
        memcpy((uint8_t *)dcpu + (c->dst_va + doff - dst->gpu_va) + (uint64_t)y * dpitch, (const uint8_t *)scpu + (c->src_va + soff - src->gpu_va) + (uint64_t)y * c->src_row_pitch, (size_t)rowb);
    if (agx_gen1_tex_inplace_tw(tf, c->dst_width, c->dst_height, mips, c->dst_layers > 1 ? c->dst_layers : 1u)) {
        /* D3D11-PATH D.14: a texture sampled in place from its twiddled storage: the level just written is swizzled again behind the linear chain (the CPU swizzle macOS does in replaceRegion) */
        const uint64_t base = c->dst_va - dst->gpu_va;
        int boxed = 1;

        if (base + agx_gen1_tex_tw_alloc(tf, c->dst_width, c->dst_height, mips) > dst->size) {
            flog(f, "upload: the twiddled storage of the %ux%u texture (%u levels) does not fit its allocation", c->dst_width, c->dst_height, mips);
            goto out;
        }
        if (agx_gg_bits() & AGX_GG_RETWBOX) {       /* RETWBOX: only the written box, from the source rows (the storage was swizzled as a whole before: agx_gen1_tex_tw_box says 1 when not) */
            boxed = agx_gen1_tex_tw_box(tf, c->dst_width, c->dst_height, mips, lv, c->dst_x, c->dst_y, c->dst_x + cw, c->dst_y + ch, (const uint8_t *)scpu + (c->src_va + soff - src->gpu_va), c->src_row_pitch,
                                        (uint8_t *)dcpu + base + agx_gen1_tex_tw_offset(tf, c->dst_width, c->dst_height, mips));
            if (boxed < 0) {
                flog(f, "upload: the twiddled storage of the %ux%u texture (%u levels) does not take the %ux%u box", c->dst_width, c->dst_height, mips, cw, ch);
                goto out;
            }
        }
        if (boxed != 0 && agx_gen1_tex_tw_level(tf, c->dst_width, c->dst_height, mips, lv, (const uint8_t *)dcpu + base, (uint8_t *)dcpu + base + agx_gen1_tex_tw_offset(tf, c->dst_width, c->dst_height, mips)) != 0) {
            flog(f, "upload: the twiddled storage of the %ux%u texture (%u levels) does not fit its allocation", c->dst_width, c->dst_height, mips);
            goto out;
        }
    }
    f->uploads_done++;
    rc = 0;
out:
    if (lock_dst)
        (void)agx_kmt_unlock(f->kmt, dst);
    if (lock_src)
        (void)agx_kmt_unlock(f->kmt, src);
    return rc;
}

/* D3D11-UMD-NOTES.md N1.6: one upload outside agx_front_execute.  run_upload changes only memory (the texture's linear rows, its in-place twiddled copy) and f->uploads_done; the scene's
 * mip_up bookkeeping is built from the copy ops of a LIST at pass build, never here, and a copy with no destination VA is carried by that list path alone.  -1 = refused or not applicable:
 * the caller records the copy op instead (a failure of run_upload itself is logged by flog and will fail again in the list, which is the proper error path). */
int agx_front_upload_now(agx_front *f, const agx_copy_texture *c)
{
    if (!f || !c || f->executing || c->dst_va == 0)
        return -1;
    return run_upload(f, c);
}

static void run_uploads(agx_front *f, agx_flist *l)
{
    for (uint32_t i = 0; i < l->cl.count; i++)
        if (l->cl.ops[i].kind == AGX_OP_COPY_TEXTURE && run_upload(f, &l->cl.ops[i].u.copy_tex) != 0)
            lerror(l, AGX_FRONT_ERR_FAIL);
}

/* CopyResource / CopyTextureRegion between resources: the CPU copy on the mapped memory (no GPU copy pass is proven).  Buffer -> buffer and linear texture -> linear texture run BEFORE the passes of the
 * list (like the uploads: nothing in the generators writes a buffer or a linear texture); a compressed (rendered) source is decoded AFTER the passes, through the readback decoder.  Trade-off against a
 * GPU blit: no pass is needed and no format limit beyond the byte size, but the copy is ordered against the list's draws only by that rule (a copy that reads what an earlier draw of the SAME list wrote
 * into a linear/buffer resource would be wrong; nothing can write one yet), and a compressed destination is refused (there is no encoder). */
static int copy_is_post(const agx_copy_resource *c)
{
    return !c->is_buffer && (c->src_layout == AGX_LAYOUT_COMPRESSED || c->src_linrt);   /* DISPLAY.md 12.9: a linear render target is GPU-written too */
}

int agx_front_copy_is_post(const agx_copy_resource *c)
{
    return c ? copy_is_post(c) : 0;
}

int agx_front_copy_is_blit(agx_front *f, const agx_copy_resource *c)
{
    agx_cl_blit_desc b;
    uint32_t x0, y0, x1, y1;

    return c && blit_plan(f, c, &b, &x0, &y0, &x1, &y1) == 0;
}

/* GG1B: a byte copy between two formats is exact when both have the same element bytes / block and the same typeless family.  0 = not compatible, 1 = same format, 2 = compatible cross-format */
static int copy_fmt_compat(const agx_copy_resource *c)
{
    const agx_fmt *s, *d;

    if (c->format == c->dst_format)
        return 1;
    s = agx_fmt_get(c->format);
    d = agx_fmt_get(c->dst_format);
    return s && d && s->family == d->family && s->bytes == d->bytes && s->bw == d->bw && s->bh == d->bh ? 2 : 0;
}

/* once per (front, src format, dst format, accepted / refused): returns 1 the first time */
static int copy_xfmt_first(agx_front *f, const agx_copy_resource *c, int refused)
{
    const uint32_t key = (c->format << 16) | c->dst_format | (refused ? 0x80000000u : 0u);
    uint32_t i;

    for (i = 0; i < f->xfmt_n && i < 8u; i++)
        if (f->xfmt_logged[i] == key)
            return 0;
    if (f->xfmt_n < 8u)
        f->xfmt_logged[f->xfmt_n++] = key;
    return 1;
}

/* COPYFMT: a texture copy by element.  The element of a format is its block (BC) or its texel (bytes of agx_fmt); a block texture and an uncompressed texture of the same element bytes copy block <-> texel, the
 * box in source texels and the destination offset in destination texels (D3D11: RGBA32 4x4 <-> BC3 16x16 is one element each).  Formats the front has no codec for (BC, R32G32) copy as raw elements of one
 * family.  Both layouts must be plain rows (no compressed target).  1 = served (*rc = 0 done / -1 refused and logged), 0 = not this kind of copy */
static int copy_elements(agx_front *f, const agx_copy_resource *c, int *rc)
{
    const agx_fmt *s = agx_fmt_get(c->format), *d = agx_fmt_get(c->dst_format);
    uint32_t x0 = 0, y0 = 0, x1 = c->width, y1 = c->height, ex0, ey0, ew, eh, dex, dey, srow, drow, y;
    agx_kmt_alloc *src, *dst;
    void *scpu = NULL, *dcpu = NULL;
    int lock_src = 0, lock_dst = 0;

    if (!s || !d || (s->cls != AGX_FMTC_COLOUR && s->cls != AGX_FMTC_BLOCK) || (d->cls != AGX_FMTC_COLOUR && d->cls != AGX_FMTC_BLOCK) || !s->bytes || s->bytes != d->bytes || c->src_layout == AGX_LAYOUT_COMPRESSED || c->src_linrt || c->dst_layout == AGX_LAYOUT_COMPRESSED || c->dst_linrt)
        return 0;
    if (c->has_box) {
        if (c->box[0] < 0 || c->box[1] < 0 || c->box[3] <= c->box[0] || c->box[4] <= c->box[1] || (uint32_t)c->box[3] > c->width || (uint32_t)c->box[4] > c->height || c->box[2] != 0 || c->box[5] != 1) {
            flog(f, "copy: bad box");
            *rc = -1;
            return 1;
        }
        x0 = (uint32_t)c->box[0]; y0 = (uint32_t)c->box[1]; x1 = (uint32_t)c->box[3]; y1 = (uint32_t)c->box[4];
    }
    if (x0 % s->bw || y0 % s->bh || c->dst_x % d->bw || c->dst_y % d->bh) {
        flog(f, "copy: a box / destination offset off the block grid (format %u -> %u)", c->format, c->dst_format);
        *rc = -1;
        return 1;
    }
    ex0 = x0 / s->bw; ey0 = y0 / s->bh;
    ew = (x1 + s->bw - 1) / s->bw - ex0; eh = (y1 + s->bh - 1) / s->bh - ey0;
    dex = c->dst_x / d->bw; dey = c->dst_y / d->bh;
    srow = (c->width + s->bw - 1) / s->bw; drow = (c->dst_width + d->bw - 1) / d->bw;
    if (dex + ew > drow || dey + eh > (c->dst_height + d->bh - 1) / d->bh) {
        flog(f, "copy: the box does not fit the destination");
        *rc = -1;
        return 1;
    }
    if (c->src_pitch < srow * s->bytes || c->dst_pitch < drow * d->bytes) {
        flog(f, "copy: pitch below the row bytes");
        *rc = -1;
        return 1;
    }
    src = mem_find(f, c->src_va, (uint64_t)c->src_pitch * (ey0 + eh - 1) + (uint64_t)(ex0 + ew) * s->bytes);
    dst = mem_find(f, c->dst_va, (uint64_t)c->dst_pitch * (dey + eh - 1) + (uint64_t)(dex + ew) * d->bytes);
    if (!src || !dst) {
        flog(f, "copy: the %s (va 0x%llx) is not a registered allocation", src ? "destination" : "source", (unsigned long long)(src ? c->dst_va : c->src_va));
        *rc = -1;
        return 1;
    }
    (void)agx_kmt_defer_settle(f->kmt, src->gpu_va, src->size);
    if (!(scpu = src->cpu)) {
        if (agx_kmt_lock(f->kmt, src, &scpu) != AGX_KMT_OK) { flog(f, "copy: lock of the source failed"); *rc = -1; return 1; }
        lock_src = 1;
    }
    (void)agx_kmt_defer_settle(f->kmt, dst->gpu_va, dst->size);
    if (!(dcpu = dst->cpu)) {
        if (src == dst)
            dcpu = scpu;
        else if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "copy: lock of the destination failed"); *rc = -1; if (lock_src) (void)agx_kmt_unlock(f->kmt, src); return 1; }
        else
            lock_dst = 1;
    }
    for (y = 0; y < eh; y++)
        memmove((uint8_t *)dcpu + (c->dst_va - dst->gpu_va) + (uint64_t)(dey + y) * c->dst_pitch + (uint64_t)dex * d->bytes,
                (const uint8_t *)scpu + (c->src_va - src->gpu_va) + (uint64_t)(ey0 + y) * c->src_pitch + (uint64_t)ex0 * s->bytes, (size_t)ew * s->bytes);
    f->copies_done++;
    if (lock_dst)
        (void)agx_kmt_unlock(f->kmt, dst);
    if (lock_src)
        (void)agx_kmt_unlock(f->kmt, src);
    *rc = 0;
    return 1;
}

static int run_copy_rows(agx_front *f, const agx_copy_resource *c)
{
    agx_kmt_alloc *src, *dst;
    void *scpu = NULL, *dcpu = NULL;
    int lock_src = 0, lock_dst = 0, rc = -1;

    if (c->dst_va == 0 || c->src_va == 0)
        return 0;                        /* a recorder that names no memory (host tests of the recording side) */
    if (c->is_buffer) {
        if (c->bytes == 0)
            return 0;
        src = mem_find(f, c->src_va, c->bytes);
        dst = mem_find(f, c->dst_va, c->bytes);
    } else {
        uint32_t bpp = agx_front_format_bytes(c->format), x0 = 0, y0 = 0, x1 = c->width, y1 = c->height, w, h, y;

        const int compat = copy_fmt_compat(c);

        if (c->src_layout == AGX_LAYOUT_COMPRESSED && depth_rb_bpp(c->format))      /* DEPTHRB: the packed texel of a depth texture (D24S8 4 bytes, D32S8X24 8 bytes) */
            bpp = depth_rb_bpp(c->format);

        if ((!bpp || !compat) && copy_elements(f, c, &rc))
            return rc;

        if (c->dst_layout == AGX_LAYOUT_COMPRESSED && c->src_layout != AGX_LAYOUT_COMPRESSED && compat && bpp == 2) {   /* D16COPY: plain 2-byte rows -> a compressed D16 plane */
            agx_copy_texture t;
            unsigned dfb;

            if (depthup_fmt(c->dst_format, &dfb) == 0) {
                memset(&t, 0, sizeof t);
                t.dst_resource_id = c->dst_resource_id; t.dst_x = c->dst_x; t.dst_y = c->dst_y; t.dst_width = c->dst_width; t.dst_height = c->dst_height; t.dst_format = c->dst_format;
                t.src_va = c->src_va; t.src_format = c->dst_format; t.src_width = c->width; t.src_height = c->height; t.src_depth = 1; t.src_row_pitch = c->src_pitch;
                t.has_box = c->has_box; memcpy(t.box, c->box, sizeof t.box); t.dst_va = c->dst_va; t.dst_layout = c->dst_layout; t.dst_mips = 1;
                return run_upload_compressed(f, &t);
            }
        }
        if (!bpp || !compat || c->dst_layout == AGX_LAYOUT_COMPRESSED) {
            if (copy_xfmt_first(f, c, 1))
                flog(f, "copy: texture copies need the same one of the 1-4 byte formats (or two formats of one family with the same element bytes) on both sides and a linear destination (format %u -> %u, dst layout %u)", c->format, c->dst_format, c->dst_layout);
            return -1;
        }
        if (compat == 2 && copy_xfmt_first(f, c, 0))
            flog(f, "copy: a raw byte copy between formats %u -> %u of one family (same element bytes), accepted", c->format, c->dst_format);
        if (c->has_box) {
            if (c->box[0] < 0 || c->box[1] < 0 || c->box[3] <= c->box[0] || c->box[4] <= c->box[1] || (uint32_t)c->box[3] > c->width || (uint32_t)c->box[4] > c->height || c->box[2] != 0 || c->box[5] != 1) {
                flog(f, "copy: bad box");
                return -1;
            }
            x0 = (uint32_t)c->box[0]; y0 = (uint32_t)c->box[1]; x1 = (uint32_t)c->box[3]; y1 = (uint32_t)c->box[4];
        }
        w = x1 - x0;
        h = y1 - y0;
        if (c->dst_x + w > c->dst_width || c->dst_y + h > c->dst_height) {
            flog(f, "copy: the box does not fit the destination");
            return -1;
        }
        if (c->src_layout == AGX_LAYOUT_COMPRESSED) {     /* a rendered target: decode it into the destination rows (the readback decoder, the destination is a linear footprint) */
            agx_copy_readback rb;

            memset(&rb, 0, sizeof rb);
            rb.src_resource_id = c->src_resource_id; rb.dst_resource_id = c->dst_resource_id;
            rb.src_va = c->src_va; rb.src_layout = c->src_layout;
            rb.src_width = c->width; rb.src_height = c->height; rb.src_format = c->format;
            if (c->src_zshape) {      /* GG3B Z.2: a depth allocation of levels / layers: the plane of the slice.  Only level 0 slices are read (their layout is the colour rule at the slice stride, GG3SPEC 1.3); a level > 0 plane is inferred */
                const uint32_t mips = c->src_mips ? c->src_mips : 1u;

                if (c->src_sub % mips != 0 || agx_zview_make((uint32_t)agx_gen1_zs_class(c->format), c->width, c->height, c->src_layers ? c->src_layers : 1u, mips, 0, c->src_sub / mips, &rb.zv) != 0) {
                    flog(f, "copy: subresource %u of the depth allocation (%u levels, %u layers): only the level 0 slices are read back (the plane of a level > 0 is inferred, not proven)", c->src_sub, mips, c->src_layers);
                    return -1;
                }
            }
            rb.dst_va = c->dst_va + (uint64_t)c->dst_y * c->dst_pitch + (uint64_t)c->dst_x * bpp;
            rb.dst_row_pitch = c->dst_pitch; rb.dst_format = c->format;
            if (((c->format == DX_D32S8 && c->dst_format == DX_X32G8X24) || (c->format == DX_D24S8 && c->dst_format == DX_X24G8)) && !c->has_box && c->dst_x == 0 && c->dst_y == 0 &&
                c->width == c->dst_width && c->height == c->dst_height && !c->src_zshape) {
                /* DSCOPYSRV (vkd3d stencil.shader_test:30): the standalone X32_TYPELESS_G8X24_UINT / X24_TYPELESS_G8_UINT texture keeps the D3D11 packed texel (float depth + stencil byte at +4 /
                 * unorm24 | stencil << 24: the DEPTHRB decode of the source's own format) and is sampled by the 8 / 4-byte colour twin format with the stencil in .g (agx_d11 srv swizzle); a GPU-tiled
                 * destination takes the texels through the CPU tiler */
                const uint32_t tb = c->format == DX_D32S8 ? 8u : 4u;
                uint8_t *tmp = (uint8_t *)calloc(1, (size_t)c->width * c->height * tb);
                agx_kmt_alloc *da = NULL;
                void *dc = NULL;
                int dlock = 0, r2 = -1;

                if (!tmp)
                    return -1;
                rb.dst_buf = tmp; rb.dst_row_pitch = c->width * tb; rb.dst_va = 0;
                rc = run_readback(f, &rb);
                if (rc == 0 && (da = mem_find(f, c->dst_va, c->dst_bytes ? c->dst_bytes : (uint64_t)c->dst_pitch * c->dst_height))) {
                    (void)agx_kmt_defer_settle(f->kmt, da->gpu_va, da->size);
                    if ((dc = da->cpu) || (dlock = (agx_kmt_lock(f->kmt, da, &dc) == AGX_KMT_OK))) {
                        uint8_t *db = (uint8_t *)dc + (c->dst_va - da->gpu_va);

                        if (c->dst_tiled) {
                            agx_layout_in li;
                            agx_layout L;

                            memset(&li, 0, sizeof li);
                            li.dim = 3; li.w = c->dst_width; li.h = c->dst_height; li.depth = 1; li.mips = c->dst_mips ? c->dst_mips : 1u; li.samples = 1;
                            li.fmt = agx_fmt_get(c->dst_format); li.tiling = AGX_TILING_GPU;
                            if (li.fmt && agx_layout_make(&li, &L) == 0) {
                                agx_tile_store(&L, 0, 0, tmp, c->width * tb, 0, 0, c->width, c->height, db);
                                r2 = 0;
                            }
                        } else {
                            uint32_t yy;

                            for (yy = 0; yy < c->height; yy++)
                                memcpy(db + (uint64_t)yy * c->dst_pitch, tmp + (size_t)yy * c->width * tb, (size_t)c->width * tb);
                            r2 = 0;
                        }
                        agx_kmt_note_written(f->kmt, c->dst_va, c->dst_bytes ? c->dst_bytes : da->size);
                        if (dlock)
                            (void)agx_kmt_unlock(f->kmt, da);
                    }
                }
                free(tmp);
                if (rc == 0 && r2 != 0) {
                    flog(f, "copy: DSCOPYSRV: the destination texels could not be written");
                    rc = -1;
                }
                return rc;
            }
            if (c->has_box) {
                rb.has_box = 1;
                memcpy(rb.box, c->box, sizeof rb.box);
            }
            rc = run_readback(f, &rb);
            if (rc == 0)
                f->copies_done++;
            return rc;
        }
        if (c->src_pitch < c->width * bpp || c->dst_pitch < c->dst_width * bpp) {
            flog(f, "copy: pitch below the row bytes");
            return -1;
        }
        src = mem_find(f, c->src_va, (uint64_t)c->src_pitch * (y1 - 1) + (uint64_t)x1 * bpp);
        dst = mem_find(f, c->dst_va, (uint64_t)c->dst_pitch * (c->dst_y + h - 1) + (uint64_t)(c->dst_x + w) * bpp);
        if (!src || !dst) {
            flog(f, "copy: the %s (va 0x%llx) is not a registered allocation", src ? "destination" : "source", (unsigned long long)(src ? c->dst_va : c->src_va));
            return -1;
        }
        (void)agx_kmt_defer_settle(f->kmt, src->gpu_va, src->size);   /* PERF.md section 13: a kept CPU view (src->cpu) reads or writes without a new lock: deferred target invalidates first */
        if (!(scpu = src->cpu)) {
            if (agx_kmt_lock(f->kmt, src, &scpu) != AGX_KMT_OK) { flog(f, "copy: lock of the source failed"); return -1; }
            lock_src = 1;
        }
        (void)agx_kmt_defer_settle(f->kmt, dst->gpu_va, dst->size);   /* PERF.md section 13: a kept CPU view (dst->cpu) reads or writes without a new lock: deferred target invalidates first */
        if (!(dcpu = dst->cpu)) {
            if (src == dst) dcpu = scpu;
            else if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "copy: lock of the destination failed"); goto out; }
            else lock_dst = 1;
        }
        for (y = 0; y < h; y++)
            memmove((uint8_t *)dcpu + (c->dst_va - dst->gpu_va) + (uint64_t)(c->dst_y + y) * c->dst_pitch + (uint64_t)c->dst_x * bpp,
                    (const uint8_t *)scpu + (c->src_va - src->gpu_va) + (uint64_t)(y0 + y) * c->src_pitch + (uint64_t)x0 * bpp, (size_t)w * bpp);
        f->copies_done++;
        rc = 0;
        goto out;
    }
    if (!src || !dst) {
        flog(f, "copy: the %s (va 0x%llx) is not a registered allocation", src ? "destination" : "source", (unsigned long long)(src ? c->dst_va : c->src_va));
        return -1;
    }
    (void)agx_kmt_defer_settle(f->kmt, src->gpu_va, src->size);   /* PERF.md section 13: a kept CPU view (src->cpu) reads or writes without a new lock: deferred target invalidates first */
    if (!(scpu = src->cpu)) {
        if (agx_kmt_lock(f->kmt, src, &scpu) != AGX_KMT_OK) { flog(f, "copy: lock of the source failed"); return -1; }
        lock_src = 1;
    }
    (void)agx_kmt_defer_settle(f->kmt, dst->gpu_va, dst->size);   /* PERF.md section 13: a kept CPU view (dst->cpu) reads or writes without a new lock: deferred target invalidates first */
    if (!(dcpu = dst->cpu)) {
        if (src == dst)
            dcpu = scpu;
        else if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "copy: lock of the destination failed"); goto out; }
        else
            lock_dst = 1;
    }
    memmove((uint8_t *)dcpu + (c->dst_va - dst->gpu_va), (const uint8_t *)scpu + (c->src_va - src->gpu_va), (size_t)c->bytes);
    f->copies_done++;
    rc = 0;
out:
    if (lock_dst)
        (void)agx_kmt_unlock(f->kmt, dst);
    if (lock_src)
        (void)agx_kmt_unlock(f->kmt, src);
    return rc;
}

/* D3D11-PATH D.14: a copy into a texture sampled in place from its twiddled storage swizzles level 0 again (the copies write level 0 rows only) */
static int retwiddle_level0(agx_front *f, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, uint32_t mips);
static int retwiddle_box_level0(agx_front *f, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, uint32_t mips, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);

static int run_copy_resource(agx_front *f, const agx_copy_resource *c)
{
    int rc = run_copy_rows(f, c);

    if (rc != 0 || c->is_buffer)
        return rc;
    if (agx_gg_bits() & AGX_GG_RETWBOX) {            /* RETWBOX: only the copied box of level 0 is swizzled again (retwiddle_box_level0 returns 1 when the whole level must be) */
        uint32_t x0 = 0, y0 = 0, x1 = c->width, y1 = c->height;

        if (c->has_box && c->box[0] >= 0 && c->box[1] >= 0 && c->box[3] > c->box[0] && c->box[4] > c->box[1]) {
            x0 = (uint32_t)c->box[0]; y0 = (uint32_t)c->box[1]; x1 = (uint32_t)c->box[3]; y1 = (uint32_t)c->box[4];
        }
        if (x1 > x0 && y1 > y0 && c->dst_x + (x1 - x0) <= c->dst_width && c->dst_y + (y1 - y0) <= c->dst_height) {
            const int br = retwiddle_box_level0(f, c->dst_va, c->dst_width, c->dst_height, c->dst_format, c->dst_mips, c->dst_x, c->dst_y, c->dst_x + (x1 - x0), c->dst_y + (y1 - y0));

            if (br <= 0)
                return br;
        }
    }
    return retwiddle_level0(f, c->dst_va, c->dst_width, c->dst_height, c->dst_format, c->dst_mips);
}

static int run_query_resolve(agx_front *f, const agx_query_resolve *q)
{
    uint32_t es = agx_query_elem_size(q->type);
    uint64_t bytes = (uint64_t)es * q->count;
    agx_kmt_alloc *dst;
    void *dcpu = NULL;
    int lock_dst = 0, rc = -1;

    if (!es) {
        flog(f, "ResolveQueryData: query type %u is not known", q->type);
        return -1;
    }
    if (q->dst_va == 0 || bytes == 0)
        return 0;
    dst = mem_find(f, q->dst_va, bytes);
    if (!dst) {
        flog(f, "ResolveQueryData: the destination (va 0x%llx) is not a registered allocation", (unsigned long long)q->dst_va);
        return -1;
    }
    (void)agx_kmt_defer_settle(f->kmt, dst->gpu_va, dst->size);   /* PERF.md section 13: a kept CPU view (dst->cpu) reads or writes without a new lock: deferred target invalidates first */
    if (!(dcpu = dst->cpu)) {
        if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "ResolveQueryData: lock of the destination failed"); return -1; }
        lock_dst = 1;
    }
    if (q->type == AGX_QTYPE_TIMESTAMP && q->src)
        memcpy((uint8_t *)dcpu + (q->dst_va - dst->gpu_va), q->src, bytes);          /* the cells EndQuery stamped when this list (or an earlier one) was executed */
    else
        (void)agx_query_fill(q->type, (uint8_t *)dcpu + (q->dst_va - dst->gpu_va), q->count, agx_query_now_ticks());
    f->queries_done++;
    rc = 0;
    if (lock_dst)
        (void)agx_kmt_unlock(f->kmt, dst);
    return rc;
}

uint32_t agx_front_copies_done(const agx_front *f) { return f ? f->copies_done : 0; }
uint32_t agx_front_blit_copies(const agx_front *f) { return f ? f->blit_copies : 0; }
uint32_t agx_front_queries_done(const agx_front *f) { return f ? f->queries_done : 0; }

/* ------------------------------------------------------------------------------------------------ */
/* INTEGRATION.md 102 (D3D11-PATH D.23): UAV clears, immediate writes and indirect arguments on the CPU */
/* ------------------------------------------------------------------------------------------------ */

uint32_t agx_front_cpu_ops_done(const agx_front *f) { return f ? f->cpu_ops_done : 0; }
uint32_t agx_front_indirect_done(const agx_front *f) { return f ? f->indirect_done : 0; }

static int vid_view(agx_front *f, uint64_t va, uint64_t span, agx_kmt_alloc **a, uint8_t **base, int *locked);
static uint32_t null_pso(agx_front *f, const agx_ir_pass *ip);

/* float -> half, round to nearest even (D3D's FLOAT -> FLOAT16 conversion) */
static uint16_t f2h(float x)
{
    uint32_t u, sign, e, m;

    memcpy(&u, &x, 4);
    sign = (u >> 16) & 0x8000u;
    e = (u >> 23) & 0xffu;
    m = u & 0x7fffffu;
    if (e == 0xffu)
        return (uint16_t)(sign | 0x7c00u | (m ? 0x200u : 0));
    if (e > 142u)                                   /* above the largest half: infinity */
        return (uint16_t)(sign | 0x7c00u);
    if (e < 113u) {                                 /* a half subnormal or zero */
        uint32_t sh, r, half;

        if (e < 102u)
            return (uint16_t)sign;
        m |= 0x800000u;
        sh = 126u - e;                              /* 14 .. 24 */
        r = m >> sh;
        half = 1u << (sh - 1);
        if ((m & ((1u << sh) - 1)) > half || ((m & ((1u << sh) - 1)) == half && (r & 1u)))
            r++;
        return (uint16_t)(sign | r);
    }
    {
        uint32_t h = ((e - 112u) << 10) | (m >> 13), rest = m & 0x1fffu;

        if (rest > 0x1000u || (rest == 0x1000u && (h & 1u)))
            h++;                                    /* may carry into the exponent: still right */
        return (uint16_t)(sign | h);
    }
}

static uint32_t to_unorm(float v, unsigned bits)
{
    const double mx = (double)((bits >= 32 ? 0xffffffffu : (1u << bits) - 1u));

    if (!(v > 0.0f))                                /* NaN and negatives */
        return 0;
    if (v >= 1.0f)
        return (uint32_t)mx;
    return (uint32_t)((double)v * mx + 0.5);
}

static uint32_t to_snorm(float v, unsigned bits)
{
    const double mx = (double)((1u << (bits - 1)) - 1u);
    double d;
    int32_t i;

    if (v != v)
        return 0;
    d = v < -1.0f ? -1.0 : v > 1.0f ? 1.0 : (double)v;
    d *= mx;
    i = (int32_t)(d < 0 ? d - 0.5 : d + 0.5);
    return (uint32_t)i & (bits >= 32 ? 0xffffffffu : (1u << bits) - 1u);
}

/* kind: 0 float, 1 unorm, 2 uint, 3 snorm, 4 sint, 5 typeless (bits only) */
typedef struct uclr_fmt { uint16_t dxgi; uint8_t nch, bits, kind, bgra; } uclr_fmt;
static const uclr_fmt g_uclr_fmt[] = {
    { 1, 4, 32, 5, 0 }, { 2, 4, 32, 0, 0 }, { 3, 4, 32, 2, 0 }, { 4, 4, 32, 4, 0 },
    { 5, 3, 32, 5, 0 }, { 6, 3, 32, 0, 0 }, { 7, 3, 32, 2, 0 }, { 8, 3, 32, 4, 0 },
    { 9, 4, 16, 5, 0 }, { 10, 4, 16, 0, 0 }, { 11, 4, 16, 1, 0 }, { 12, 4, 16, 2, 0 }, { 13, 4, 16, 3, 0 }, { 14, 4, 16, 4, 0 },
    { 15, 2, 32, 5, 0 }, { 16, 2, 32, 0, 0 }, { 17, 2, 32, 2, 0 }, { 18, 2, 32, 4, 0 },
    { 27, 4, 8, 5, 0 }, { 28, 4, 8, 1, 0 }, { 30, 4, 8, 2, 0 }, { 31, 4, 8, 3, 0 }, { 32, 4, 8, 4, 0 },
    { 33, 2, 16, 5, 0 }, { 34, 2, 16, 0, 0 }, { 35, 2, 16, 1, 0 }, { 36, 2, 16, 2, 0 }, { 37, 2, 16, 3, 0 }, { 38, 2, 16, 4, 0 },
    { 39, 1, 32, 5, 0 }, { 41, 1, 32, 0, 0 }, { 42, 1, 32, 2, 0 }, { 43, 1, 32, 4, 0 },
    { 48, 2, 8, 5, 0 }, { 49, 2, 8, 1, 0 }, { 50, 2, 8, 2, 0 }, { 51, 2, 8, 3, 0 }, { 52, 2, 8, 4, 0 },
    { 53, 1, 16, 5, 0 }, { 54, 1, 16, 0, 0 }, { 56, 1, 16, 1, 0 }, { 57, 1, 16, 2, 0 }, { 58, 1, 16, 3, 0 }, { 59, 1, 16, 4, 0 },
    { 60, 1, 8, 5, 0 }, { 61, 1, 8, 1, 0 }, { 62, 1, 8, 2, 0 }, { 63, 1, 8, 3, 0 }, { 64, 1, 8, 4, 0 },
    { 87, 4, 8, 1, 1 }, { 88, 4, 8, 1, 1 }, { 90, 4, 8, 5, 1 },
};

/* GG5SPEC T.5: a non-negative float -> an unsigned small float of 5 exponent bits and `mb` mantissa bits (R11G11B10_FLOAT: 6 and 5), round to nearest even; negatives and zero -> 0, NaN -> a NaN, infinity -> infinity, above the
 * largest finite value -> the largest finite value (I: D3D11 leaves the overflow of the conversion to the implementation; a clear to such a value is not common) */
static uint32_t to_ufloat5(float v, unsigned mb)
{
    const uint32_t expo = 0x1fu << mb, maxfin = (0x1eu << mb) | ((1u << mb) - 1u);
    uint32_t u, e, m, r;

    memcpy(&u, &v, 4);
    e = (u >> 23) & 0xffu;
    m = u & 0x7fffffu;
    if (e == 0xffu)
        return m ? (expo | (1u << (mb - 1))) : (u >> 31 ? 0 : expo);
    if ((u >> 31) || v == 0.0f)
        return 0;
    if (e > 142u)
        return maxfin;
    if (e < 113u) {                                 /* below the smallest normal 2^-14: the subnormals, k * 2^(-14 - mb) */
        const double x = (double)v * (double)(1u << mb) * 16384.0;
        double fl = (double)(uint32_t)x, d = x - fl;

        r = (uint32_t)fl;
        if (d > 0.5 || (d == 0.5 && (r & 1u)))
            r++;
        return r;
    }
    {
        const uint32_t sh = 23u - mb, rest = m & ((1u << sh) - 1u), half = 1u << (sh - 1);

        r = ((e - 112u) << mb) | (m >> sh);
        if (rest > half || (rest == half && (r & 1u)))
            r++;
        return r > maxfin ? maxfin : r;
    }
}

int agx_uav_clear_pack(uint32_t dxgi, int raw, int is_float, const uint32_t u[4], const float v[4], uint8_t out[16], uint32_t *bytes, const char **why)
{
    const uclr_fmt *t = NULL;
    uint32_t c;

    memset(out, 0, 16);
    *bytes = 0;
    if (dxgi == 0 || (raw && dxgi == 39)) {         /* structured / raw: the first value, as a 32-bit word (D3D: only the first element of the array is used) */
        if (is_float) {
            *why = "ClearUnorderedAccessViewFloat of a raw or structured buffer view (D3D allows only the Uint clear there)";
            return -1;
        }
        memcpy(out, &u[0], 4);
        *bytes = 4;
        return 0;
    }
    if (dxgi == 26) {   /* GG5SPEC T.5 (AGX_GG_UAVTEX): R11G11B10_FLOAT, a float clear only */
        const uint32_t w = to_ufloat5(v[0], 6) | to_ufloat5(v[1], 6) << 11 | to_ufloat5(v[2], 5) << 22;

        if (!is_float) {
            *why = "ClearUnorderedAccessViewUint of R11G11B10_FLOAT (D3D: FLOAT / UNORM / SNORM views only)";
            return -1;
        }
        memcpy(out, &w, 4);
        *bytes = 4;
        return 0;
    }
    if (dxgi == 24 || dxgi == 25) {                 /* R10G10B10A2_UNORM / _UINT */
        uint32_t w;

        if (is_float && dxgi == 25) {
            *why = "ClearUnorderedAccessViewFloat of an integer format";
            return -1;
        }
        w = is_float ? (to_unorm(v[0], 10) | to_unorm(v[1], 10) << 10 | to_unorm(v[2], 10) << 20 | to_unorm(v[3], 2) << 30)
                     : ((u[0] & 0x3ffu) | (u[1] & 0x3ffu) << 10 | (u[2] & 0x3ffu) << 20 | (u[3] & 3u) << 30);
        memcpy(out, &w, 4);
        *bytes = 4;
        return 0;
    }
    for (c = 0; c < sizeof g_uclr_fmt / sizeof g_uclr_fmt[0]; c++)
        if (g_uclr_fmt[c].dxgi == dxgi)
            t = &g_uclr_fmt[c];
    if (!t) {
        *why = "the view's format is not one the UAV clear packs (32 / 16 / 8-bit channels, R10G10B10A2, B8G8R8A8)";
        return -1;
    }
    if (is_float && (t->kind == 2 || t->kind == 4 || t->kind == 5)) {
        *why = "ClearUnorderedAccessViewFloat of an integer or typeless format (D3D: FLOAT / UNORM / SNORM views only)";
        return -1;
    }
    for (c = 0; c < t->nch; c++) {
        const uint32_t src = t->bgra ? (c == 0 ? 2u : c == 2 ? 0u : c) : c;   /* B8G8R8A8: byte 0 holds blue */
        uint32_t w;

        if (!is_float)
            w = u[src];
        else if (t->kind == 0)
            w = t->bits == 32 ? 0 : f2h(v[src]);
        else if (t->kind == 1)
            w = to_unorm(v[src], t->bits);
        else
            w = to_snorm(v[src], t->bits);
        if (is_float && t->kind == 0 && t->bits == 32)
            memcpy(&w, &v[src], 4);
        if (t->bits == 8)
            out[c] = (uint8_t)w;
        else if (t->bits == 16) {
            const uint16_t h = (uint16_t)w;

            memcpy(out + 2 * c, &h, 2);
        } else
            memcpy(out + 4 * c, &w, 4);
    }
    *bytes = (uint32_t)t->nch * t->bits / 8u;
    return 0;
}

static void fill_pattern(uint8_t *p, uint64_t n, const uint8_t *pat, uint32_t eb)
{
    agx_fill_pattern(p, n, pat, eb);   /* CPUBURN.md: doubling copies, the same bytes as the old memcpy per element */
}

/* the rectangles of a texture clear clipped to the level (none = the whole level); returns the count */
static uint32_t uclr_rects(const agx_uav_clear *c, agx_rect *r)
{
    uint32_t n = 0;

    if (c->nrects == 0) {
        r[0].left = 0; r[0].top = 0; r[0].right = (int32_t)c->width; r[0].bottom = (int32_t)c->height;
        return 1;
    }
    for (uint32_t i = 0; i < c->nrects && i < AGX_UCLR_MAX_RECTS; i++) {
        agx_rect q = c->rects[i];

        if (q.left < 0) q.left = 0;
        if (q.top < 0) q.top = 0;
        if (q.right > (int32_t)c->width) q.right = (int32_t)c->width;
        if (q.bottom > (int32_t)c->height) q.bottom = (int32_t)c->height;
        if (q.right > q.left && q.bottom > q.top)
            r[n++] = q;
    }
    return n;
}

/* D3D11-PATH D.14: a texture sampled in place from its twiddled storage gets level 0 swizzled again after the CPU changed the linear rows (what run_copy_resource does after a copy) */
static int retwiddle_level0(agx_front *f, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, uint32_t mips)
{
    const agx_gen1_texfmt *tf = agx_gen1_tex_format(dxgi);
    agx_kmt_alloc *dst;
    void *dcpu;
    int lock = 0, rc;
    uint64_t ul_t0;

    if (!mips)
        mips = 1;
    if (va == 0 || !tf || !agx_gen1_tex_inplace_tw(tf, w, h, mips, 1))
        return 0;
    ul_t0 = AGX_UL_T0();                              /* NATIVE-PERF S0: the CPU fallback of a texture write (calls / us / texels) */
    dst = mem_find(f, va, agx_gen1_tex_tw_alloc(tf, w, h, mips));
    if (!dst) {
        flog(f, "copy: the twiddled storage of the %ux%u destination is not inside its allocation", w, h);
        return -1;
    }
    if (!(dcpu = dst->cpu)) {
        if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "copy: lock of the destination failed"); return -1; }
        lock = 1;
    }
    rc = agx_gen1_tex_tw_level(tf, w, h, mips, 0, (const uint8_t *)dcpu + (va - dst->gpu_va), (uint8_t *)dcpu + (va - dst->gpu_va) + agx_gen1_tex_tw_offset(tf, w, h, mips));
    if (lock)
        (void)agx_kmt_unlock(f->kmt, dst);
    AGX_UL_END(AGX_ULE_RETWIDDLE, ul_t0, (uint64_t)w * h);
    return rc;
}

/* RETWBOX: level 0 swizzled again for the box (x0, y0)-(x1, y1) only, from the box's rows in the texture's own linear chain (agx_gen1_tex_tw_box).  0 = done or nothing to do, 1 = the whole level has to be done
 * (a block format, the storage was never swizzled as a whole), -1 = error */
static int retwiddle_box_level0(agx_front *f, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, uint32_t mips, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    const agx_gen1_texfmt *tf = agx_gen1_tex_format(dxgi);
    agx_kmt_alloc *dst;
    void *dcpu;
    int lock = 0, rc;

    if (!mips)
        mips = 1;
    if (va == 0 || !tf || !agx_gen1_tex_inplace_tw(tf, w, h, mips, 1))
        return 0;
    dst = mem_find(f, va, agx_gen1_tex_tw_alloc(tf, w, h, mips));
    if (!dst) {
        flog(f, "copy: the twiddled storage of the %ux%u destination is not inside its allocation", w, h);
        return -1;
    }
    if (!(dcpu = dst->cpu)) {
        if (agx_kmt_lock(f->kmt, dst, &dcpu) != AGX_KMT_OK) { flog(f, "copy: lock of the destination failed"); return -1; }
        lock = 1;
    }
    {
        const uint8_t *lin = (const uint8_t *)dcpu + (va - dst->gpu_va);
        const uint32_t pitch = agx_gen1_mip_pitch(tf, w, 0);

        rc = agx_gen1_tex_tw_box(tf, w, h, mips, 0, x0, y0, x1, y1, lin + (uint64_t)y0 * pitch + (uint64_t)x0 * tf->bpp, pitch, (uint8_t *)dcpu + (va - dst->gpu_va) + agx_gen1_tex_tw_offset(tf, w, h, mips));
    }
    if (lock)
        (void)agx_kmt_unlock(f->kmt, dst);
    return rc;
}

/* COPYFMT: the re-twiddle of level 0 after a CPU write into the linear rows of a sampled texture (the copy path's own step, for the CPU-side copies of the resource layer) */
/* D16COPY: CPU rows <-> a compressed D16 plane (2-byte rows, pitch w * 2).  store 0: decode the plane into rows; 1: encode the rows into the plane.  0 = ok */
int agx_front_d16_rows(agx_front *f, uint32_t rid, uint64_t va, uint32_t w, uint32_t h, uint8_t *rows, int store)
{
    struct agx_fbc_surf s;
    agx_kmt_alloc *a;
    void *cpu = NULL;
    uint8_t *base;
    int lock = 0, rc = -1;

    if (rt_layout_id(f, rid, &s, w, h, AGX_FBC_R16U) != AGX_OK || !(a = mem_find(f, va, (uint64_t)s.data_bytes + s.tag_bytes)))
        return -1;
    (void)agx_kmt_defer_settle(f->kmt, a->gpu_va, a->size);
    if (!(cpu = a->cpu)) {
        if (agx_kmt_lock(f->kmt, a, &cpu) != AGX_KMT_OK)
            return -1;
        lock = 1;
    }
    base = (uint8_t *)cpu + (va - a->gpu_va);
    if (store)
        rc = rt_put(&s, rows, (size_t)w * h * 2u, base) == AGX_OK ? 0 : -1;
    else
        rc = agx_fbc_decode(&s, base, s.data_bytes, base + s.data_bytes, s.tag_bytes, rows, (size_t)w * h * 2u, NULL) == AGX_OK ? 0 : -1;
    if (lock)
        (void)agx_kmt_unlock(f->kmt, a);
    return rc;
}

int agx_front_retwiddle_level0(agx_front *f, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, uint32_t mips)
{
    return f ? retwiddle_level0(f, va, w, h, dxgi, mips) : 0;
}

static int run_uav_clear(agx_front *f, const agx_uav_clear *c)
{
    agx_kmt_alloc *a = NULL;
    uint8_t *base = NULL;
    int locked = 0, rc = -1;
    agx_rect r[AGX_UCLR_MAX_RECTS];
    uint32_t nr, i, y;

    if (c->va == 0)
        return 0;                                   /* a recorder that names no memory (host tests of the recording side) */
    if (c->elem_bytes == 0 || c->elem_bytes > 16) {
        flog(f, "ClearUnorderedAccessView: element of %u bytes", c->elem_bytes);
        return -1;
    }
    if (c->is_buffer) {
        if (c->bytes == 0)
            return 0;
        if (vid_view(f, c->va, c->bytes, &a, &base, &locked) != 0) {
            flog(f, "ClearUnorderedAccessView: the buffer (va 0x%llx, %llu bytes) is not a registered allocation or does not lock", (unsigned long long)c->va, (unsigned long long)c->bytes);
            return -1;
        }
        fill_pattern(base, c->bytes, c->pattern, c->elem_bytes);
        agx_kmt_note_written(f->kmt, c->va, c->bytes);
        rc = 0;
        goto out;
    }
    nr = uclr_rects(c, r);
    if (c->layout == AGX_LAYOUT_COMPRESSED) {       /* decode, fill, encode with raw records (the record type of the driver's pre-fill, as the video processor's output) */
        struct agx_fbc_surf s;
        unsigned fmt;
        uint8_t *img = NULL;
        size_t n;

        if (rb_fmt(c->dxgi_format, &fmt) != 0 || rt_layout_id(f, c->resource_id, &s, c->width, c->height, fmt) != AGX_OK || agx_fbc_bpp(fmt) != c->elem_bytes) {
            flog(f, "ClearUnorderedAccessView: the compressed %ux%u target (format %u) has no codec layout of %u-byte texels", c->width, c->height, c->dxgi_format, c->elem_bytes);
            return -1;
        }
        if (vid_view(f, c->va, (uint64_t)s.data_bytes + s.tag_bytes, &a, &base, &locked) != 0) {
            flog(f, "ClearUnorderedAccessView: the compressed target (va 0x%llx) is not a registered allocation or does not lock", (unsigned long long)c->va);
            return -1;
        }
        n = (size_t)c->width * c->height * c->elem_bytes;
        img = (uint8_t *)malloc(n);
        if (!img || agx_fbc_decode(&s, base, s.data_bytes, base + s.data_bytes, s.tag_bytes, img, n, NULL) != AGX_OK) {
            flog(f, "ClearUnorderedAccessView: the compressed target does not decode");
            free(img);
            goto out;
        }
        for (i = 0; i < nr; i++)
            for (y = (uint32_t)r[i].top; y < (uint32_t)r[i].bottom; y++)
                fill_pattern(img + ((size_t)y * c->width + (uint32_t)r[i].left) * c->elem_bytes, (uint64_t)(r[i].right - r[i].left) * c->elem_bytes, c->pattern, c->elem_bytes);
        if (rt_put(&s, img, n, base) != AGX_OK) {
            flog(f, "ClearUnorderedAccessView: the compressed target does not encode");
            free(img);
            goto out;
        }
        free(img);
        agx_kmt_note_written(f->kmt, c->va, (uint64_t)s.data_bytes + s.tag_bytes);
        rc = 0;
        goto out;
    }
    if (c->pitch < c->width * c->elem_bytes) {
        flog(f, "ClearUnorderedAccessView: pitch %u below the row bytes", c->pitch);
        return -1;
    }
    {
        const uint64_t span = (uint64_t)c->pitch * (c->height - 1) + (uint64_t)c->width * c->elem_bytes;

        if (vid_view(f, c->va, span, &a, &base, &locked) != 0) {
            flog(f, "ClearUnorderedAccessView: the texture (va 0x%llx) is not a registered allocation or does not lock", (unsigned long long)c->va);
            return -1;
        }
        for (i = 0; i < nr; i++)
            for (y = (uint32_t)r[i].top; y < (uint32_t)r[i].bottom; y++)
                fill_pattern(base + (uint64_t)y * c->pitch + (uint64_t)(uint32_t)r[i].left * c->elem_bytes, (uint64_t)(r[i].right - r[i].left) * c->elem_bytes, c->pattern, c->elem_bytes);
        agx_kmt_note_written(f->kmt, c->va, span);
    }
    rc = 0;
out:
    if (locked)
        (void)agx_kmt_unlock(f->kmt, a);
    if (rc == 0 && !c->is_buffer && c->layout != AGX_LAYOUT_COMPRESSED && !c->linrt)
        rc = retwiddle_level0(f, c->va, c->width, c->height, c->dxgi_format, c->mips);
    return rc;
}

static int run_write_imm(agx_front *f, const agx_write_imm *w)
{
    for (uint32_t i = 0; i < w->n && i < AGX_WIMM_MAX; i++) {
        agx_kmt_alloc *a = NULL;
        uint8_t *base = NULL;
        int locked = 0;

        if (w->va[i] & 3u) {
            flog(f, "WriteBufferImmediate: address 0x%llx is not 4-byte aligned", (unsigned long long)w->va[i]);
            return -1;
        }
        if (vid_view(f, w->va[i], 4, &a, &base, &locked) != 0) {
            flog(f, "WriteBufferImmediate: va 0x%llx is not in a registered allocation or does not lock", (unsigned long long)w->va[i]);
            return -1;
        }
        memcpy(base, &w->value[i], 4);
        agx_kmt_note_written(f->kmt, w->va[i], 4);
        if (locked)
            (void)agx_kmt_unlock(f->kmt, a);
    }
    return 0;
}

static int is_cpu_op(uint32_t k)
{
    return k == AGX_OP_UAV_CLEAR || k == AGX_OP_WRITE_IMM;
}

static int run_cpu_op(agx_front *f, const agx_op *o)
{
    int rc = o->kind == AGX_OP_UAV_CLEAR ? run_uav_clear(f, &o->u.uclr) : run_write_imm(f, &o->u.wimm);

    if (rc == 0)
        f->cpu_ops_done++;
    return rc;
}

/* a CPU op behind a render pass or a dispatch of its list runs when that GPU work is complete */
static int after_gpu_work(const agx_flist *l, uint32_t op)
{
    for (uint32_t i = 0; i < op; i++)
        if (l->cl.ops[i].kind == AGX_OP_BEGIN_PASS || l->cl.ops[i].kind == AGX_OP_DISPATCH)
            return 1;
    return 0;
}

/* the CPU ops in [from, to) that have not run yet, in list order */
static void run_cpu_range(agx_front *f, agx_flist *l, uint32_t from, uint32_t to)
{
    if (from < l->cpu_done_upto)
        from = l->cpu_done_upto;
    for (uint32_t i = from; i < to && i < l->cl.count; i++)
        if (is_cpu_op(l->cl.ops[i].kind) && run_cpu_op(f, &l->cl.ops[i]) != 0)
            lerror(l, AGX_FRONT_ERR_FAIL);
    if (to > l->cpu_done_upto)
        l->cpu_done_upto = to < l->cl.count ? to : l->cl.count;
}

static int list_has_indirect(const agx_flist *l)
{
    for (uint32_t i = 0; i < l->cl.count; i++) {
        const agx_op *o = &l->cl.ops[i];

        if (((o->kind == AGX_OP_DRAW || o->kind == AGX_OP_DRAW_INDEXED || o->kind == AGX_OP_NOP) && o->u.draw.ind_va) || (o->kind == AGX_OP_DISPATCH && o->u.disp.ind_va))
            return 1;
    }
    return 0;
}

/* n 32-bit words at va (the argument and count buffers of ExecuteIndirect: CPU-visible memory the earlier work of the device has completed) */
static int read_words(agx_front *f, uint64_t va, uint32_t n, uint32_t *out)
{
    agx_kmt_alloc *a = NULL;
    uint8_t *base = NULL;
    int locked = 0;

    if (va & 3u || vid_view(f, va, (uint64_t)n * 4u, &a, &base, &locked) != 0)
        return -1;
    memcpy(out, base, (size_t)n * 4u);
    if (locked)
        (void)agx_kmt_unlock(f->kmt, a);
    return 0;
}

static int ind_count(agx_front *f, uint64_t count_va, uint32_t max, uint32_t *n)
{
    uint32_t c = max;

    if (count_va) {
        if (read_words(f, count_va, 1, &c) != 0) {
            flog(f, "ExecuteIndirect: the count buffer (va 0x%llx) is not readable on the CPU", (unsigned long long)count_va);
            return -1;
        }
        if (c > max)
            c = max;
    }
    *n = c;
    return 0;
}

/* ExecuteIndirect draws: every command op of the list gets its counts from its argument record; a command the count excludes or with a zero count is a NOP this time.  A pass left with no draw gets the
 * null draw (the clear-only pass rule) in the triple reserved in front of its first indirect call.  0, or -1 (logged) */
static int resolve_indirect_draws(agx_front *f, agx_flist *l)
{
    agx_cl *cl = &l->cl;
    uint32_t i, k, passes, p, any = 0;

    for (i = 0; i < cl->count; i++) {               /* reset: the reserved triples are NOPs again, the commands their draw kind */
        agx_op *o = &cl->ops[i];

        if ((o->kind == AGX_OP_DRAW || o->kind == AGX_OP_DRAW_INDEXED || o->kind == AGX_OP_NOP) && o->u.draw.ind_va && o->u.draw.ind_kind) {
            any = 1;
            o->kind = (agx_op_kind)o->u.draw.ind_kind;
            if (o->u.draw.ind_index == 0 && i >= 3)
                for (k = i - 3; k < i; k++) {
                    memset(&cl->ops[k], 0, sizeof cl->ops[k]);
                    cl->ops[k].kind = AGX_OP_NOP;
                }
        }
    }
    if (!any)
        return 0;
    for (i = 0; i < cl->count; i++) {
        agx_op *o = &cl->ops[i];
        uint32_t w[5] = { 0, 0, 0, 0, 0 }, n = 0;
        const int indexed = o->kind == AGX_OP_DRAW_INDEXED;

        if (!(o->kind == AGX_OP_DRAW || o->kind == AGX_OP_DRAW_INDEXED) || !o->u.draw.ind_va)
            continue;
        if (ind_count(f, o->u.draw.ind_count_va, o->u.draw.ind_max, &n) != 0)
            return -1;
        if (o->u.draw.ind_index < n && read_words(f, o->u.draw.ind_va, indexed ? 5u : 4u, w) != 0) {
            flog(f, "ExecuteIndirect: the argument buffer (va 0x%llx) is not readable on the CPU", (unsigned long long)o->u.draw.ind_va);
            return -1;
        }
        o->u.draw.vertex_count = w[0];
        o->u.draw.instance_count = w[1];
        o->u.draw.first_vertex = w[2];
        o->u.draw.base_vertex = indexed ? (int32_t)w[3] : 0;
        o->u.draw.first_instance = indexed ? w[4] : w[3];
        if (o->u.draw.ind_index >= n || w[0] == 0 || w[1] == 0)
            o->kind = AGX_OP_NOP;
        else
            f->indirect_done++;
    }
    passes = agx_cl_pass_count(cl);
    for (p = 0; p < passes; p++) {
        agx_ir_pass ip;
        uint32_t first_ind = 0, has_ind = 0, pso;

        if (agx_cl_get_pass(cl, p, &ip) != 0 || ip.draw_count != 0)
            continue;
        for (i = ip.first_op; i < ip.first_op + ip.op_count && !has_ind; i++)
            if (cl->ops[i].kind == AGX_OP_NOP && cl->ops[i].u.draw.ind_va && cl->ops[i].u.draw.ind_index == 0 && i >= 3) {
                has_ind = 1;
                first_ind = i;
            }
        if (!has_ind || ip.ex.num_rt == 0)
            continue;
        pso = null_pso(f, &ip);
        if (!pso) {
            flog(f, "ExecuteIndirect: pass %u has no command with a non-zero count and the null pipeline could not be made", p);
            return -1;
        }
        k = first_ind - 3;
        cl->ops[k].kind = AGX_OP_SET_PIPELINE;
        cl->ops[k].u.pipeline.pso_id = pso;
        cl->ops[k + 1].kind = AGX_OP_SET_VIEWPORT;
        cl->ops[k + 1].u.viewport.w = (float)ip.ex.rt[0].width;
        cl->ops[k + 1].u.viewport.h = (float)ip.ex.rt[0].height;
        cl->ops[k + 1].u.viewport.zmax = 1.0f;
        cl->ops[k + 2].kind = AGX_OP_DRAW;
        cl->ops[k + 2].u.draw.vertex_count = 3;
        cl->ops[k + 2].u.draw.instance_count = 1;
        cl->ops[k + 2].u.draw.topology = AGX_TOPO_TRIANGLELIST;
        flog(f, "ExecuteIndirect: every command of pass %u has a zero count: the pass is built with the null draw (pipeline %u)", p, pso);
    }
    return 0;
}

/* ExecuteIndirect dispatch op k: the group counts from its argument record (right before it runs: an earlier dispatch of the list may have written them); skip = no work */
static int resolve_indirect_dispatch(agx_front *f, agx_flist *l, uint32_t k)
{
    agx_op *o = &l->cl.ops[k];
    agx_dispatch *d;
    uint32_t w[3] = { 0, 0, 0 }, n = 0;
    const agx_rtc_prog *p;

    if (o->kind != AGX_OP_DISPATCH || !o->u.disp.ind_va)
        return 0;
    d = &l->cl.disp[o->u.disp.index];
    o->u.disp.skip = 1;
    if (ind_count(f, o->u.disp.ind_count_va, 0xffffffffu, &n) != 0)
        return -1;
    if (o->u.disp.ind_index >= n)
        return 0;
    if (read_words(f, o->u.disp.ind_va, 3, w) != 0) {
        flog(f, "ExecuteIndirect: the dispatch arguments (va 0x%llx) are not readable on the CPU", (unsigned long long)o->u.disp.ind_va);
        return -1;
    }
    if (w[0] == 0 || w[1] == 0 || w[2] == 0)
        return 0;
    p = f->cf ? agx_cfront_pso_find(f->cf, d->pso_id) : NULL;
    if (w[0] > 65535u || w[1] > 65535u || w[2] > 65535u || !p) {
        flog(f, "ExecuteIndirect: Dispatch(%u, %u, %u) from the argument buffer is not served (more than 65535 groups: COMPUTE.md section 4)", w[0], w[1], w[2]);
        drop_why(f, "indirect %ux%ux%u", w[0], w[1], w[2]);
        return -1;
    }
    d->groups[0] = w[0];
    d->groups[1] = w[1];
    d->groups[2] = w[2];
    o->u.disp.skip = 0;
    f->indirect_done++;
    return 0;
}

/* the list's dispatches need to run one by one in list order with the CPU work between them (UAV clears / immediate writes between two dispatches, or indirect dispatches: the CPU reads arguments an
 * earlier dispatch may have written), so the compute batching and the cache hints are off for it */
static int dispatch_ordered(const agx_flist *l)
{
    int seen = 0;

    for (uint32_t i = 0; i < l->cl.count; i++) {
        const agx_op *o = &l->cl.ops[i];

        if (o->kind == AGX_OP_DISPATCH) {
            if (o->u.disp.ind_va)
                return 1;
            seen = 1;
        } else if (seen && is_cpu_op(o->kind)) {
            for (uint32_t j = i + 1; j < l->cl.count; j++)
                if (l->cl.ops[j].kind == AGX_OP_DISPATCH)
                    return 1;
        }
    }
    return 0;
}

/* a copy recorded after a dispatch of the list reads what the dispatch wrote (a UAV buffer to a readback buffer): it runs after the submissions */
static int after_dispatch(const agx_flist *l, uint32_t op)
{
    for (uint32_t i = 0; i < op; i++)
        if (l->cl.ops[i].kind == AGX_OP_DISPATCH)
            return 1;
    return 0;
}

static void run_pre_copies(agx_front *f, agx_flist *l)
{
    for (uint32_t i = 0; i < l->cl.count; i++) {
        if (l->cl.ops[i].kind == AGX_OP_COPY_RESOURCE && !copy_is_post(&l->cl.ops[i].u.copy_res) && !after_dispatch(l, i) && run_copy_resource(f, &l->cl.ops[i].u.copy_res) != 0)
            lerror(l, AGX_FRONT_ERR_FAIL);
        else if (is_cpu_op(l->cl.ops[i].kind) && !after_gpu_work(l, i) && run_cpu_op(f, &l->cl.ops[i]) != 0)   /* INTEGRATION.md 102: no GPU work in front of it */
            lerror(l, AGX_FRONT_ERR_FAIL);
    }
}

static void run_readbacks(agx_front *f, agx_flist *l)
{
    for (uint32_t i = 0; i < l->cl.count; i++) {
        const agx_op *o = &l->cl.ops[i];

        if (o->kind == AGX_OP_COPY_READBACK && run_readback(f, &o->u.copy_rb) != 0)
            lerror(l, AGX_FRONT_ERR_FAIL);
        else if (o->kind == AGX_OP_COPY_RESOURCE && (copy_is_post(&o->u.copy_res) || after_dispatch(l, i)) && run_copy_resource(f, &o->u.copy_res) != 0)
            lerror(l, AGX_FRONT_ERR_FAIL);
        else if (o->kind == AGX_OP_QUERY_RESOLVE && run_query_resolve(f, &o->u.qres) != 0)
            lerror(l, AGX_FRONT_ERR_FAIL);
        else if (is_cpu_op(o->kind) && i >= l->cpu_done_upto && after_gpu_work(l, i) && run_cpu_op(f, o) != 0)    /* INTEGRATION.md 102: behind GPU work, which is complete now */
            lerror(l, AGX_FRONT_ERR_FAIL);
    }
}

/* ------------------------------------------------------------------------------------------------ */
/* ExecuteCommandLists                                                                                */
/* ------------------------------------------------------------------------------------------------ */

/* EndQuery(TIMESTAMP) of a list: the GPU time is only known at the boundaries of the list's submissions (per-command stamps have no hardware source: the firmware's job stamps are ordinal counters, not
 * times).  A stamp recorded before any render pass / dispatch of the list is the start of the list (the clock just before its first submission), a stamp behind work is the end (the clock when the
 * last submission is complete: agx_kmt_submit returns after the completion wait).  The two are made strictly increasing. */
void agx_front_fill_stamps(const agx_flist *l, uint64_t t0, uint64_t t1)
{
    int work = 0;

    if (t1 <= t0)
        t1 = t0 + 1;
    for (uint32_t i = 0; i < l->cl.count; i++) {
        const agx_op *o = &l->cl.ops[i];

        if (o->kind == AGX_OP_BEGIN_PASS || o->kind == AGX_OP_DISPATCH)
            work = 1;
        else if (o->kind == AGX_OP_QUERY_STAMP && o->u.qstamp.slot)
            *o->u.qstamp.slot = work ? t1 : t0;
    }
}

/* A pass that only clears (a ClearRenderTargetView / ClearDepthStencilView and no draw) has no program pack and no TA clear kernels in this generator (the fast-clear stream of tools/agxgen/buildclear.py is
 * not ported: its two driver kernels are blob-store items of the Python builder only).  The pass is built by the generator's draw class instead: one internal draw of a zero-area triangle (the pair
 * of nullpass.hlsl: three vertices at one point, nothing is rasterised), so loadAction = Clear and the store do the whole work.  The internal pipeline is made once per (target formats, depth format). */
static uint32_t null_pso(agx_front *f, const agx_ir_pass *ip)
{
    agx_front_pso_desc d;
    agx_front_shader vs, ps;
    agx_pso_state st;
    uint32_t i, k, id;
    const int zo = ip->ex.num_rt == 0;      /* GG2SPEC A.2 item 5: a depth-only pass: the internal pipeline has no pixel shader (the caller checked the ZONLY bit and the DSV) */

    /* MSFOLD: the zero-draw Load / Resolve pass of a late ResolveSubresource (agx_cl_msaa_load_resolve) renders through a pipeline of the target's sample count, so the multisample classes (4x Load / Resolve) are derived for it */
    const uint32_t msn = ip->ex.num_rt == 1 && ip->ex.rt[0].ms.samples > 1 && ip->ex.rt_load[0] == AGX_LOAD_LOAD && ip->ex.rt[0].ms.res_on && (agx_gg_bits() & AGX_GG_MSAA) ? ip->ex.rt[0].ms.samples : 1;

    for (k = 0; k < f->nnullp; k++) {
        if (f->nullp[k].num_rt != ip->ex.num_rt || f->nullp[k].dsv != (ip->ex.has_dsv ? ip->ex.dsv.dxgi_format : 0) || f->nullp[k].samples != msn)
            continue;
        for (i = 0; i < ip->ex.num_rt && f->nullp[k].rtv[i] == ip->ex.rt[i].dxgi_format; i++)
            ;
        if (i == ip->ex.num_rt)
            return f->nullp[k].id;
    }
    if (f->nnullp == sizeof f->nullp / sizeof f->nullp[0] || (!f->gen1 && !f->rtc))
        return 0;
    memset(&d, 0, sizeof d);
    id = f->next_variant++;
    d.id = id;
    d.num_rt = ip->ex.num_rt;
    d.rtv_format = ip->ex.rt[0].dxgi_format;
    for (i = 0; i < ip->ex.num_rt; i++)
        d.rtv_formats[i] = ip->ex.rt[i].dxgi_format;
    d.topology_type = 3;
    d.topology_is_triangle = 1;
    d.dsv_format = ip->ex.has_dsv ? ip->ex.dsv.dxgi_format : 0;
    d.sample_mask = 0xffffffffu;
    d.sample_count = msn;
    if (zo) {   /* depth test ALWAYS, write off, stencil off: the zero-area triangle changes nothing even if it were rasterised; the ZLS clear-on-load does the clear */
        agx_front_default_state(&st);
        st.have_depth = 1;
        st.depth_enable = 1;
        st.depth_write = 0;
        st.depth_func = 8;
        d.state = &st;
    }
    /* msaadec202: the 4x Load / Resolve classes (g3_ms4_ls / lr) have no CF table item: the pair of a multisample pass has no varyings (the 1x pair's TEXCOORD0..2 made "the pixel program has varyings, the pack has no CF table item") */
    const int nvq = msn > 1 && (agx_gg_bits() & AGX_GG_MSLATE);
    const unsigned char *nvs = nvq ? agx_nullpass_vs_nv : agx_nullpass_vs, *nps = nvq ? agx_nullpass_ps_nv : agx_nullpass_ps;
    const size_t nvs_n = nvq ? sizeof agx_nullpass_vs_nv : sizeof agx_nullpass_vs, nps_n = nvq ? sizeof agx_nullpass_ps_nv : sizeof agx_nullpass_ps;

    if (agx_front_shader_create(f, AGX_STAGE_VERTEX, nvs, nvs_n, &vs) != AGX_FRONT_OK)
        return 0;
    if (!zo && agx_front_shader_create(f, AGX_STAGE_PIXEL, nps, nps_n, &ps) != AGX_FRONT_OK) {
        agx_front_shader_free(&vs);
        return 0;
    }
    k = agx_front_pso_create(f, &d, &vs, zo ? NULL : &ps);
    agx_front_shader_free(&vs);
    if (!zo)
        agx_front_shader_free(&ps);
    if (k != AGX_FRONT_OK) {
        flog(f, "clear-only pass: the internal pipeline could not be made (%u)", k);
        return 0;
    }
    k = f->nnullp++;
    f->nullp[k].num_rt = ip->ex.num_rt;
    f->nullp[k].dsv = d.dsv_format;
    for (i = 0; i < ip->ex.num_rt; i++)
        f->nullp[k].rtv[i] = ip->ex.rt[i].dxgi_format;
    f->nullp[k].id = id;
    f->nullp[k].samples = msn;
    return id;
}

static void null_draw_passes(agx_front *f, agx_flist *l)
{
    uint32_t n = agx_cl_pass_count(&l->cl), p;

    for (p = 0; p < n; p++) {
        agx_ir_pass ip;
        uint32_t pso;

        if (agx_cl_get_pass(&l->cl, p, &ip) != 0 || ip.draw_count != 0)
            continue;
        if (ip.ex.num_rt == 0 && ip.ex.has_dsv) {
            /* GG2SPEC A.2 item 5: a depth / stencil-only clear is one zero-area draw of the internal pipeline with no pixel shader, built by the zonly class (GG1's drop is the fallback) */
            pso = null_pso(f, &ip);
            if (pso && agx_cl_inject_null_draw(&l->cl, p, pso, (float)ip.ex.dsv.width, (float)ip.ex.dsv.height) == 0) {
                flog(f, "clear-only pass %u (%ux%u, depth only): built as a no-colour pass with one zero-area triangle of the internal pipeline %u", p, (unsigned)ip.ex.dsv.width, (unsigned)ip.ex.dsv.height, pso);
                continue;
            }
        }
        if (ip.ex.num_rt == 0) {
            /* GG1 item 8 (GLOBALGEN 4): a clear-only pass with no colour target (a depth / stencil-only clear) has no generator class: the pass is dropped, the rest of the list builds as usual */
            if (agx_cl_drop_pass(&l->cl, p) == 0) {
                if (!(f->skip_logged & 1u)) {
                    f->skip_logged |= 1u;
                    flog(f, "clear-only pass %u has no colour target (a depth / stencil-only clear): dropped from the list, the rest of the list is built (logged once per device)", p);
                }
                agx_skip_note(AGX_SK_CLEAR_PASS_NOCOLOUR);
                f->skipped_depth_only++;
                p--;
                n--;
            } else {
                flog(f, "clear-only pass %u has no colour target (a depth-only clear): not served, the generator needs a colour target", p);
            }
            continue;
        }
        pso = null_pso(f, &ip);
        if (!pso)
            continue;                         /* the generator refuses the pass with its own reason */
        if (agx_cl_inject_null_draw(&l->cl, p, pso, (float)ip.ex.rt[0].width, (float)ip.ex.rt[0].height) != 0)
            flog(f, "clear-only pass %u: the internal draw could not be added", p);
        else
            flog(f, "clear-only pass %u (%ux%u): built as a draw class pass with one zero-area triangle of the internal pipeline %u", p, (unsigned)ip.ex.rt[0].width, (unsigned)ip.ex.rt[0].height, pso);
    }
}

/* PERF.md section 6 (AsyncSubmit): a list whose execution has CPU work after the GPU finished (readbacks, copies the CPU does, query resolves, timestamps of the list's end) is waited for as before */
static int list_has_cpu_after(const agx_flist *l)
{
    for (uint32_t i = 0; i < l->cl.count; i++) {
        const uint32_t k = l->cl.ops[i].kind;

        if (k == AGX_OP_COPY_READBACK || k == AGX_OP_COPY_RESOURCE || k == AGX_OP_COPY_TEXTURE || k == AGX_OP_COPY_BUFFER || k == AGX_OP_QUERY_RESOLVE || k == AGX_OP_QUERY_STAMP || is_cpu_op(k))
            return 1;
    }
    return list_has_indirect(l);         /* INTEGRATION.md 102: the CPU reads the arguments before the list is built */
}

/* PERF.md section 6: the submission left in flight is complete before the CPU writes pass memory, uploads or reads anything back (one submission in flight at a time) */
static void async_settle(agx_front *f)
{
    if (!f || !f->async_pending)
        return;
    const uint64_t p9t = AGX_LAT3_ON() ? agx_query_now_ticks() : 0;   /* PERF9 LAT3 */
    if (agx_kmt_wait_fence(f->kmt, f->async_fence) != AGX_KMT_OK)
        flog(f, "AsyncSubmit: the wait for fence %llu failed", (unsigned long long)f->async_fence);
    f->async_pending = 0;
    f->async_waits++;
    if (p9t) {
        g_agx_lat3.p9_settle += agx_query_now_ticks() - p9t;
        g_agx_lat3.p9_settle_n++;
    }
}

/* the index of the first dispatch op at or after k, or l->cl.count */
static uint32_t next_dispatch(const agx_flist *l, uint32_t k)
{
    while (k < l->cl.count && l->cl.ops[k].kind != AGX_OP_DISPATCH)
        k++;
    return k;
}

/* PERF.md section 7: adds [va, va + size) to the range set r (n of cap), dropping duplicates; -1 when it is full */
static int range_put(agx_va_range *r, uint32_t *n, uint32_t cap, uint64_t va, uint64_t size)
{
    for (uint32_t i = 0; i < *n; i++)
        if (r[i].va == va && r[i].size == size)
            return 0;
    if (*n == cap || size == 0 || size > 0xffffffffull)
        return -1;
    r[*n].va = va;
    r[*n].size = (uint32_t)size;
    r[*n].mbz = 0;
    (*n)++;
    return 0;
}

/* PERF.md section 7: the UAV allocations of n dispatches added to r (whole registered allocations: a root view carries no size); -1 when one is not known (not resolved by agx_cd_resolve, not a
 * registered allocation, a texture shadow) or the set is full */
static int cscope_uavs(agx_front *f, const agx_dispatch *const *d, uint32_t n, agx_va_range *r, uint32_t *nr, uint32_t cap)
{
    for (uint32_t j = 0; j < n; j++) {
        if (!d[j]->uav_known || (d[j]->tex_src_mask | d[j]->img_src_mask))
            return -1;
        for (uint32_t i = 0; i < d[j]->ndata && i < AGX_CS_MAX_DATA; i++) {
            const agx_kmt_alloc *a;

            if (!(d[j]->uav_mask >> i & 1u))
                continue;
            a = mem_find(f, d[j]->data[i].va, 1);
            if (!a || range_put(r, nr, cap, a->gpu_va, a->size) != 0)
                return -1;
        }
    }
    return 0;
}

/* PERF.md section 7: before a compute submission of n dispatches with the cache hints `hints`: with the switch on, the range table for agx_cfront (clean = the kmt's dirty take, nothing when
 * CPU_CLEAN_EXCEPT_CS holds; inval = the pending skipped writes and the UAV allocations of these dispatches). Nothing is set when a part is not known: the KMD then does the full phases. */
static void cscope_before(agx_front *f, const agx_dispatch *const *d, uint32_t n, uint32_t hints)
{
    uint32_t ni = 0, k;
    int nd = 0;
    agx_va_range clean[AGX_SUBMIT_MAX_RANGES];

    f->tk_n = 0;
    f->tk_table = 0;
    f->tk_ni = 0;
    if (!f->cf)
        return;
    if (!f->cscope_read) {
        f->cscope_mode = agx_kmt_knob("AGXUMD_COMPUTESCOPE", "ComputeScope", AGXUMD_DEF_COMPUTESCOPE);
        f->cscope_read = 1;
        if (f->cscope_mode)
            flog(f, "compute cache scope on (ComputeScope %d): compute jobs clean the CPU-written ranges and invalidate their UAV allocations only", f->cscope_mode);
    }
    agx_cfront_clear_ranges(f->cf);
    if (!f->cscope_mode)
        return;
    if (f->cs_pend_all)
        goto full;
    for (k = 0; k < f->cs_pend_n; k++)
        f->tk_inval[ni++] = f->cs_pend[k];
    if (cscope_uavs(f, d, n, f->tk_inval, &ni, AGX_SUBMIT_MAX_RANGES) != 0)
        goto full;
    if (!(hints & AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS)) {   /* the KMD cleans the CS buffers only under the hint: the dirty ranges stay for the next take */
        nd = agx_kmt_dirty_take(f->kmt, f->tk_va, f->tk_sz, AGX_SUBMIT_MAX_RANGES - ni);
        if (nd < 0)
            goto full;                                       /* the record overflowed: nothing was taken */
        f->tk_n = nd;
        if ((uint32_t)nd > AGX_SUBMIT_MAX_RANGES - ni)
            goto full;                                       /* taken but too many: the full clean covers them (re-added if the run fails) */
        for (k = 0; k < (uint32_t)nd; k++) {
            clean[k].va = f->tk_va[k];
            clean[k].size = (uint32_t)f->tk_sz[k];
            clean[k].mbz = 0;
        }
    }
    agx_cfront_set_ranges(f->cf, clean, (uint32_t)nd, f->tk_inval, ni);
    f->tk_ni = ni;
    f->tk_table = 1;
    f->cscope_tables++;
    return;
full:
    f->cscope_full++;
}

/* PERF.md section 7: after the compute submission of cscope_before. Failed before the kernel: the taken ranges are dirty again. Done: a skipped invalidate (NO_CPU_READ) keeps what it wrote pending
 * for the next one; an invalidate that ran (table or full) covered everything pending. */
static void cscope_after(agx_front *f, const agx_dispatch *const *d, uint32_t n, uint32_t hints, int failed)
{
    if (!f->cscope_mode)
        return;
    agx_cfront_clear_ranges(f->cf);
    if (failed) {
        for (int k = 0; k < f->tk_n; k++)
            agx_kmt_dirty_readd(f->kmt, f->tk_va[k], f->tk_sz[k]);
        f->cs_pend_all = 1;                                  /* what ran of it is not known */
        return;
    }
    if (!(hints & AGX_SUBMIT_FLAGS_NO_CPU_READ)) {
        f->cs_pend_n = 0;
        f->cs_pend_all = 0;
        return;
    }
    if (f->tk_table) {
        memcpy(f->cs_pend, f->tk_inval, f->tk_ni * sizeof f->cs_pend[0]);
        f->cs_pend_n = f->tk_ni;
    } else if (!f->cs_pend_all && cscope_uavs(f, d, n, f->cs_pend, &f->cs_pend_n, AGX_SUBMIT_MAX_RANGES) != 0)
        f->cs_pend_all = 1;
}

/* INTEGRATION.md 029: appends the range table to the render blob (agx_submit_add_ranges); nothing when the ranges do not fit or the kmt lost track (the KMD then does the full phases) */
static void render_scope_table(agx_front *f, const agx_gen_result *res, uint8_t *blob, size_t cap, size_t *size)
{
    static uint64_t va[AGX_DIRTY_MAX], sz[AGX_DIRTY_MAX];   /* ExecuteCommandLists of one device is serialised by the runtime (one queue) */
    agx_va_range clean[AGX_SUBMIT_MAX_RANGES], inval[8];
    uint32_t ni = 0, k, nrt;
    int nd, had_cs = f->cs_pend_all || f->cs_pend_n;
    size_t nl = 0;

    for (k = 0; res && k < res->nseg && ni < 8; k++)
        if (res->seg[k].kind == AGX_RPL_SEG_RT && res->seg[k].size) {
            inval[ni].va = res->seg[k].va;
            inval[ni].size = res->seg[k].size;
            inval[ni].mbz = 0;
            ni++;
        }
    nrt = ni;
    if (f->cs_pend_all || f->cs_pend_n) {   /* PERF.md section 7: compute writes whose invalidate was skipped (a list that stopped early): the render job's invalidate covers them, or the full one */
        for (k = 0; !f->cs_pend_all && k < f->cs_pend_n; k++)
            if (range_put(inval, &ni, 8, f->cs_pend[k].va, f->cs_pend[k].size) != 0)
                f->cs_pend_all = 1;
        f->cs_pend_n = 0;
        if (f->cs_pend_all) {
            f->cs_pend_all = 0;
            flog(f, "render scope: no range table for this submission (compute writes pending): the full clean");
            return;
        }
    }
    nd = agx_kmt_dirty_take(f->kmt, va, sz, AGX_SUBMIT_MAX_RANGES - ni);
    if (nd < 0 || (uint32_t)nd > AGX_SUBMIT_MAX_RANGES - ni) {
        flog(f, "render scope: no range table for this submission (%s): the full clean", nd < 0 ? "the CPU-write record overflowed" : "too many ranges");
        return;
    }
    for (k = 0; k < (uint32_t)nd; k++) {
        clean[k].va = va[k];
        clean[k].size = (uint32_t)sz[k];
        clean[k].mbz = 0;
    }
    if (agx_submit_add_ranges(blob, cap, *size, clean, (uint32_t)nd, inval, ni, &nl) != 0) {
        flog(f, "render scope: the range table could not be added (%u clean, %u inval): the full clean", (unsigned)nd, (unsigned)ni);
        return;
    }
    *size = nl;
    {   /* PERF.md section 8 (switch AGXUMD_RENDERDEFER / HKLM\SOFTWARE\AgxUmd\RenderDefer, default 0; needs the 045 KMD with CacheScope bit 2): the targets' invalidate waits for the settle escape that
         * the kmt sends before any CPU view of them. Not when compute writes are pending in inval[] (they are not targets), when the CPU holds a target locked (a persistent Map reads it without a
         * new lock), or when the kmt cannot keep the ranges. */
        uint32_t q;
        int ok;

        if (!f->rdefer_on || had_cs || nrt == 0 || !agx_kmt_defer_ready(f->kmt))
            return;
        for (q = 0, ok = 1; q < nrt && ok; q++)   /* a swapchain back buffer (the swap window) is read by the present path outside the UMD: never deferred */
            ok = !agx_kmt_defer_locked(f->kmt, inval[q].va, inval[q].size) &&
                 (f->rdefer_swap || (!agx_gen1_rt_in_swap_window(inval[q].va, inval[q].size) &&
                                     (q != 0 || !agx_gen1_rt_at_own_va(inval[q].va, inval[q].size))));   /* F6FIX Q2: a VidMm-placed target 0 may be a back buffer too. NP-S1 (RenderDefer bit 1): the present path
                                                                                                          * (KMD blt, DM3 copy thread, scan-out capture) invalidates its source itself (check_nps1_readers.sh), so these may be deferred / owed too */
        for (q = 0; q < nrt && ok; q++)
            ok = agx_kmt_defer_add(f->kmt, inval[q].va, inval[q].size) == 0;
        if (ok && agx_submit_set_render_flags(blob, *size, AGX_SUBMIT_FLAGS_INVAL_DEFER) == 0)
            f->defer_jobs++;
    }
}

/* DWMHANG.md Q4 / F6V3.md Q3: what the KMD's hang report cannot name, one record per pass (only when a log listens: flog is a no-op otherwise), printed BEFORE the pass goes to the kernel:
 * the target and ranges of the blob, the pipelines (shader keys), every draw's vertex / index buffers and constant-buffer VAs, every sampled texture of every register set (VA, size, extent,
 * layout). The lines carry "pre list L pass k of n"; after a successful submit one line "DWMH fence F list L pass k of n submitted" names the KMD fence of that pass. A pass whose submit
 * fails or hangs (agx-int-113 p113a: fence 6 = list 0 pass 3, never logged before) therefore has its record too: the last "pre" record without a "submitted" line. */
/* DWMCOPY.md: what memory a VA lies in: the allocation the front knows (its kind and flags: cpu = CPU-visible, gpu-only, primary) and whether it is an application resource, or "unreg" */
static const char *mem_desc(agx_front *f, uint64_t va, char *buf, size_t cap)
{
    const agx_kmt_alloc *a = va ? mem_find(f, va, 1) : NULL;

    if (!a)
        snprintf(buf, cap, "unreg%s", va && agx_kmt_va_resource(f->kmt, va, 1) ? "/res" : "");
    else
        snprintf(buf, cap, "k%u/%s%s%s@0x%llx+0x%llx", a->kind, (a->flags & AGX_KMT_ALLOC_GPU_ONLY) ? "gpu-only" : (a->flags & AGX_KMT_ALLOC_CPU_VISIBLE) ? "cpu" : "gpu",
                 (a->flags & AGX_KMT_ALLOC_PRIMARY) ? "/primary" : "", agx_kmt_va_resource(f->kmt, va, 1) ? "/res" : "", (unsigned long long)a->gpu_va, (unsigned long long)a->size);
    return buf;
}

static void tex_records(agx_front *f, const char *tag, uint32_t set, uint64_t mask, const agx_scene_texture *tex)
{
    for (uint32_t r = 0; r < AGX_SCENE_MAX_TEX && r < 64; r++) {
        const agx_scene_texture *t = &tex[r];
        char md[96], up[160];

        if (!(mask & (1ull << r)))
            continue;
        up[0] = 0;
        if (t->mip_up[0].present) {           /* DWMCOPY.md: level 0 is read from the copy's footprint (an upload heap) at pass build, not from the texture */
            char um[96];

            snprintf(up, sizeof up, " up0 0x%llx pitch %u %ux%u fmt %u in %s", (unsigned long long)t->mip_up[0].va, t->mip_up[0].row_pitch, t->mip_up[0].width, t->mip_up[0].height,
                     t->mip_up[0].format, mem_desc(f, t->mip_up[0].va, um, sizeof um));
        }
        flog(f, "DWMH %s set %u t%u va 0x%llx+0x%llx %ux%u pitch %u dxgi %u view %u layout %u linrt %u mips %u mip0 %u layers %u null %u upload %u in %s%s",
             tag, set, r, (unsigned long long)t->gpu_va, (unsigned long long)t->size_bytes, t->width, t->height, t->pitch_bytes, t->dxgi_format, t->view_format, t->layout, t->linrt,
             t->mip_levels, t->most_detailed_mip, t->layers, t->null_view, t->upload, mem_desc(f, t->gpu_va, md, sizeof md), up);
    }
}

/* DWMCOPY.md: one record per copy of a list before it runs: kind, route, source / destination (va, resource, extent, format, layout, the memory they lie in), box and destination offset */
static void copy_records(agx_front *f, uint32_t li, const agx_flist *l)
{
    if (!f || !f->log)
        return;
    for (uint32_t i = 0; i < l->cl.count; i++) {
        const agx_op *o = &l->cl.ops[i];
        char sm[96], dm[96], bx[64];

        bx[0] = 0;
        if (o->kind == AGX_OP_COPY_TEXTURE) {
            const agx_copy_texture *c = &o->u.copy_tex;

            if (c->has_box)
                snprintf(bx, sizeof bx, " box %d,%d,%d-%d,%d,%d", c->box[0], c->box[1], c->box[2], c->box[3], c->box[4], c->box[5]);
            flog(f, "DWMH copy list %u op %u footprint->texture src 0x%llx res %u %ux%ux%u pitch %u fmt %u in %s%s -> dst 0x%llx res %u sub %u at %u,%u,%u %ux%u fmt %u layout %u pitch %u mips %u in %s",
                 li, i, (unsigned long long)c->src_va, c->src_resource_id, c->src_width, c->src_height, c->src_depth, c->src_row_pitch, c->src_format, mem_desc(f, c->src_va, sm, sizeof sm), bx,
                 (unsigned long long)c->dst_va, c->dst_resource_id, c->dst_subresource, c->dst_x, c->dst_y, c->dst_z, c->dst_width, c->dst_height, c->dst_format, c->dst_layout, c->dst_pitch,
                 c->dst_mips, mem_desc(f, c->dst_va, dm, sizeof dm));
        } else if (o->kind == AGX_OP_COPY_RESOURCE) {
            const agx_copy_resource *c = &o->u.copy_res;

            if (c->is_buffer) {
                flog(f, "DWMH copy list %u op %u buffer src 0x%llx res %u in %s -> dst 0x%llx res %u in %s bytes 0x%llx", li, i, (unsigned long long)c->src_va, c->src_resource_id,
                     mem_desc(f, c->src_va, sm, sizeof sm), (unsigned long long)c->dst_va, c->dst_resource_id, mem_desc(f, c->dst_va, dm, sizeof dm), (unsigned long long)c->bytes);
                continue;
            }
            if (c->has_box)
                snprintf(bx, sizeof bx, " box %d,%d,%d-%d,%d,%d", c->box[0], c->box[1], c->box[2], c->box[3], c->box[4], c->box[5]);
            flog(f, "DWMH copy list %u op %u texture(cpu %s) src 0x%llx res %u %ux%u fmt %u layout %u linrt %u pitch %u in %s%s -> dst 0x%llx res %u at %u,%u %ux%u fmt %u layout %u pitch %u in %s",
                 li, i, copy_is_post(c) ? "post" : "pre", (unsigned long long)c->src_va, c->src_resource_id, c->width, c->height, c->format, c->src_layout, c->src_linrt, c->src_pitch,
                 mem_desc(f, c->src_va, sm, sizeof sm), bx, (unsigned long long)c->dst_va, c->dst_resource_id, c->dst_x, c->dst_y, c->dst_width, c->dst_height, c->dst_format, c->dst_layout,
                 c->dst_pitch, mem_desc(f, c->dst_va, dm, sizeof dm));
        } else if (o->kind == AGX_OP_COPY_READBACK) {
            const agx_copy_readback *c = &o->u.copy_rb;

            if (c->has_box)
                snprintf(bx, sizeof bx, " box %d,%d,%d-%d,%d,%d", c->box[0], c->box[1], c->box[2], c->box[3], c->box[4], c->box[5]);
            flog(f, "DWMH copy list %u op %u readback src 0x%llx res %u %ux%u fmt %u layout %u sub %u in %s%s -> footprint 0x%llx res %u pitch %u fmt %u in %s", li, i,
                 (unsigned long long)c->src_va, c->src_resource_id, c->src_width, c->src_height, c->src_format, c->src_layout, c->src_subresource, mem_desc(f, c->src_va, sm, sizeof sm), bx,
                 (unsigned long long)c->dst_va, c->dst_resource_id, c->dst_row_pitch, c->dst_format, mem_desc(f, c->dst_va, dm, sizeof dm));
        } else if (o->kind == AGX_OP_COPY_BUFFER) {
            const agx_copy_buffer *c = &o->u.copy_buf;

            flog(f, "DWMH copy list %u op %u buffer2 src 0x%llx in %s -> dst 0x%llx in %s bytes 0x%llx", li, i, (unsigned long long)c->src_va, mem_desc(f, c->src_va, sm, sizeof sm),
                 (unsigned long long)c->dst_va, mem_desc(f, c->dst_va, dm, sizeof dm), (unsigned long long)c->bytes);
        }
    }
}

static uint64_t uni_pair(const uint32_t *w, uint32_t i) { return (uint64_t)w[i] | (uint64_t)w[i + 1] << 32; }

/* F6V3.md Q3: the buffers a draw binds by GPU address (since D.27 a buffer of 64 KiB or more is read in place, not copied into the constants pool) */
static void draw_records(agx_front *f, const char *tag, const agx_scene *sc)
{
    for (uint32_t d = 0; d < sc->ndraws; d++) {
        const agx_scene_draw *dr = &sc->draws[d];
        char vb[160], ib[80], cb[200];
        size_t n = 0;

        vb[0] = 0;
        for (uint32_t i = 0; i < AGX_SCENE_MAX_VB && n < sizeof vb; i++)
            if (dr->vb_mask & (1u << i)) {
                int w = snprintf(vb + n, sizeof vb - n, " vb%u 0x%llx+0x%x/%u", i, (unsigned long long)dr->vb[i].gpu_va, dr->vb[i].size_bytes, dr->vb[i].stride_bytes);

                if (w < 0)
                    break;
                n += (size_t)w;
            }
        if (dr->indexed)
            snprintf(ib, sizeof ib, " ib 0x%llx+0x%x u%u", (unsigned long long)dr->ib.gpu_va, dr->ib.size_bytes, dr->ib.format == AGX_INDEX_U16 ? 16u : 32u);
        else
            ib[0] = 0;
        snprintf(cb, sizeof cb, " vs_cbv 0x%llx 0x%llx 0x%llx ps_cbv 0x%llx 0x%llx", (unsigned long long)uni_pair(dr->vs_uni, AGX_BIND_UNI_CBV(0)),
                 (unsigned long long)uni_pair(dr->vs_uni, AGX_BIND_UNI_CBV(1)), (unsigned long long)uni_pair(dr->vs_uni, AGX_BIND_UNI_CBV(2)),
                 (unsigned long long)uni_pair(dr->fs_uni, AGX_BIND_PS_UNI_CBV(0)), (unsigned long long)uni_pair(dr->fs_uni, AGX_BIND_PS_UNI_CBV(1)));
        flog(f, "DWMH %s draw %u pipe %u set %u indexed %u count %u inst %u first %u base %d%s%s%s", tag, d, dr->pipeline, dr->ps_set, dr->indexed, dr->count, dr->instance_count, dr->first,
             dr->indexed ? dr->base_vertex : 0, vb, ib, cb);
        flog(f, "DWMH %s draw %u vp %s%.1f,%.1f %.1fx%.1f z %.2f-%.2f sc %s%d,%d-%d,%d topo %u", tag, d, dr->has_viewport ? "" : "(none) ", (double)dr->viewport.x, (double)dr->viewport.y,
             (double)dr->viewport.w, (double)dr->viewport.h, (double)dr->viewport.zmin, (double)dr->viewport.zmax, dr->has_scissor ? "" : "(none) ", dr->scissor.left, dr->scissor.top,
             dr->scissor.right, dr->scissor.bottom, dr->topology);   /* DWMCOPY.md: the 127 icon offset needs the draw's viewport and scissor */
        for (uint32_t st = 0; st < 2; st++) {      /* DWMCOPY.md: the first 12 words of b0 of each stage as the GPU will read them (a transform / texcoord constant read wrong shifts a whole picture) */
            const uint64_t va = st == 0 ? uni_pair(dr->vs_uni, AGX_BIND_UNI_CBV(0)) : uni_pair(dr->fs_uni, AGX_BIND_PS_UNI_CBV(0));
            uint32_t w[12];
            float x[12];

            if (!va || read_words(f, va, 12, w) != 0)
                continue;
            memcpy(x, w, sizeof x);
            flog(f, "DWMH %s draw %u %s_cb0 %g %g %g %g | %g %g %g %g | %g %g %g %g", tag, d, st ? "ps" : "vs", (double)x[0], (double)x[1], (double)x[2], (double)x[3], (double)x[4], (double)x[5],
                 (double)x[6], (double)x[7], (double)x[8], (double)x[9], (double)x[10], (double)x[11]);
        }
    }
}

static void pass_record_pre(agx_front *f, uint32_t li, uint32_t k, uint32_t n, const void *blob, size_t size)
{
    char rec[320], tag[64];
    const agx_scene *sc;

    if (!f || !f->log)
        return;
    snprintf(tag, sizeof tag, "pre list %u pass %u of %u", li, k, n);
    (void)agx_pass_record_fmt(rec, sizeof rec, blob, size, 0);
    flog(f, "DWMH %s %s", tag, rec);
    sc = f->gen1 ? agx_gen1_last_scene(f->gen1) : NULL;
    if (!sc)
        return;
    flog(f, "DWMH %s rts %u draws %u pipes %u sets %u%s depth_va 0x%llx", tag, sc->num_rt, sc->ndraws, sc->npipes, sc->ps_nsets ? sc->ps_nsets : 1u,
         sc->ps_sets_over ? " (sets over)" : "", (unsigned long long)sc->depth.gpu_va);
    for (uint32_t r = 0; r < sc->num_rt && r < AGX_SCENE_MAX_RT; r++)
        flog(f, "DWMH %s rt%u va 0x%llx+0x%llx %ux%u pitch %u dxgi %u layout %u load %u", tag, r, (unsigned long long)sc->rt[r].gpu_va,
             (unsigned long long)sc->rt[r].size_bytes, sc->rt[r].width, sc->rt[r].height, sc->rt[r].pitch_bytes, sc->rt[r].dxgi_format, sc->rt[r].layout, sc->rt[r].load_action);
    for (uint32_t p = 0; p < sc->npipes && p < AGX_SCENE_MAX_PIPES; p++)
        flog(f, "DWMH %s pipe %u pso %u vs 0x%016llx ps 0x%016llx", tag, p, sc->pipes[p].pso_id, (unsigned long long)sc->pipes[p].vs_key,
             (unsigned long long)sc->pipes[p].ps_key);
    draw_records(f, tag, sc);
    {   /* F6FIX.md: every placed segment of the pass (the GPU reads its state there); "ON A RESOURCE" = inside a live application allocation (agx-int-118 fence 6: D5 / D3 / D4 / D10 inside dwm's
         * 3456x2234 surface; POOLFIX keeps that from happening, this line shows it on hardware) */
        const agx_gen_result *res = agx_gen1_last(f->gen1);
        char line[400];
        size_t ln = 0;
        uint32_t on = 0;

        for (uint32_t i = 0; res && i < res->nseg; i++) {
            const int hit = res->seg[i].kind != AGX_RPL_SEG_RT && agx_kmt_va_resource(f->kmt, res->seg[i].va, res->seg[i].size);
            int w = snprintf(line + ln, sizeof line - ln, " %u:0x%llx+0x%x%s", (unsigned)res->seg[i].kind, (unsigned long long)res->seg[i].va, (unsigned)res->seg[i].size, hit ? "!" : "");

            on += (uint32_t)hit;
            if (w < 0 || (size_t)w >= sizeof line - ln) {
                flog(f, "DWMH %s segs%s", tag, line);
                ln = 0;
                line[0] = 0;
                if (w >= 0 && (size_t)w < sizeof line)
                    ln = (size_t)snprintf(line, sizeof line, " %u:0x%llx+0x%x%s", (unsigned)res->seg[i].kind, (unsigned long long)res->seg[i].va, (unsigned)res->seg[i].size, hit ? "!" : "");
                continue;
            }
            ln += (size_t)w;
        }
        if (ln)
            flog(f, "DWMH %s segs%s", tag, line);
        flog(f, "DWMH %s pools on a live resource: %u%s", tag, on, on ? " (ON A RESOURCE: marked '!')" : "");
    }
    tex_records(f, tag, 0, sc->ps_tex_mask, sc->ps_tex);
    for (uint32_t x = 1; x < sc->ps_nsets && x < AGX_SCENE_MAX_PSSETS; x++)
        tex_records(f, tag, x, sc->ps_xsets[x - 1].tex_mask, sc->ps_xsets[x - 1].tex);
}

static void pass_record_post(const agx_front *f, uint32_t li, uint32_t k, uint32_t n, uint64_t fence)
{
    if (f && f->log)
        flog(f, "DWMH fence %llu list %u pass %u of %u submitted", (unsigned long long)fence, li, k, n);
}

/* the blob of one generated submission goes to the kernel (the DMA buffer is nominal, the render scope table, the timestamps around the call); records what has to be released when the GPU is done.
 * 0 ok, -1 the kernel refused (the placed memory is released) */
static int submit_placed(agx_front *f, agx_kmt_ctx *ctx, const agx_gen_result *res, uint8_t *blob, size_t cap, size_t size, int used1, uint64_t *fence, uint64_t *ts0, uint64_t *ts1, int allow_async)
{
    agx_kmt_submit_args sa;

    sa.dma_va = res->seg[AGX_GEN_TPL_STREAM_SEG].va;                 /* the stream is segment 1 in both layouts */
    /* the DMA buffer is nominal (the KMD reads the stream through the private data: vdm_stream.va / size).  A stream pool grown for a long pass (grow_pools) is bigger than the context's DmaBufferSize
     * (AGX_WDDM_DMA_BUFFER_BYTES 0x10000), so the length handed to dxgkrnl stays within it; the proven 0x8000 is unchanged. */
    sa.dma_length = res->seg[AGX_GEN_TPL_STREAM_SEG].size > AGX_GEN_DMA_NOMINAL_MAX ? AGX_GEN_DMA_NOMINAL_MAX : AGX_GEN_TPL_STREAM_BYTES;
    {   /* INTEGRATION.md 029 (PERF.md item 3; switch AGXUMD_RENDERSCOPE / HKLM\\SOFTWARE\\AgxUmd\\RenderScope, default 0, needs a KMD with CacheScope bit 1): the range table, clean = what the CPU
         * may have written since the last render submission (agxumd_dirty.h), inval = the application-memory segments of the pass (colour and depth targets: the CPU reads them back). An old
         * KMD refuses the flag (E_FLAGS): only together with the 029 KMD */
        if (!f->rscope_read) {   /* read once per front (device) */
            f->rscope_on = agx_kmt_knob("AGXUMD_RENDERSCOPE", "RenderScope", AGXUMD_DEF_RENDERSCOPE) != 0;
            {
                const unsigned rd = (unsigned)agx_kmt_knob("AGXUMD_RENDERDEFER", "RenderDefer", AGXUMD_DEF_RENDERDEFER);

                f->rdefer_on = rd & 1;
                f->rdefer_swap = (rd & 2) != 0;   /* NP-S1: opt-in, default 0 (the default knob value is 1) */
            }
            f->rscope_read = 1;
        }
        if (f->rscope_on)
            render_scope_table(f, res, blob, cap, &size);
    }
    {   /* PERF.md section 8 (switch AGXUMD_CODESAME / HKLM\SOFTWARE\AgxUmd\CodeSame, default 0; needs PoolMap 3 and the 045 KMD, which skips the icache invalidate with IcacheSkip 1): the program
         * pools hold what the previous pass left there (generator v1 compared them in their kept views) */
        if (res && res->code_same && agx_submit_set_render_flags(blob, size, AGX_SUBMIT_FLAGS_CODE_SAME) == 0)
            f->code_same_jobs++;
    }
    sa.priv = blob;
    sa.priv_size = (uint32_t)size;
    *ts0 = agx_query_now_ticks();
    if (!f->async_read) {   /* PERF.md section 6 (switch AGXUMD_ASYNC / HKLM\\SOFTWARE\\AgxUmd\\AsyncSubmit, default 0) */
        f->async_mode = agx_kmt_knob("AGXUMD_ASYNC", "AsyncSubmit", AGXUMD_DEF_ASYNC);
        f->async_read = 1;
        if (f->async_mode)
            flog(f, "AsyncSubmit on: a render list without readbacks, copies or queries is not waited for in ExecuteCommandLists (one submission in flight)");
    }
    if (allow_async && f->async_mode) {
        if (agx_kmt_submit_nowait(f->kmt, ctx, &sa, fence) == AGX_KMT_OK) {
            f->pending = 1;
            f->pending_gen1 = used1;
            f->pending_fence = *fence;
            f->async_pending = 1;
            f->async_fence = *fence;
            f->cb_async_chain = 0;
            f->async_n++;
            *ts1 = 0;
            return 0;
        }
    } else if (agx_kmt_submit(f->kmt, ctx, &sa, fence) == AGX_KMT_OK) {
        goto done;
    }
    {
        if (used1)
            agx_gen1_release(f->gen1);
        else
            agx_gen_release(f->gen);
        return -1;
    }
done:
    *ts1 = agx_query_now_ticks();
    f->pending = 1;
    f->pending_gen1 = used1;
    f->pending_fence = *fence;
    return 0;
}

/* texture uploads and buffer / linear copies recorded in ops [from, to): the CPU work that has to be done before the pass behind them is generated (the generator reads the memory when it places the pass) */
static void run_pre_range(agx_front *f, agx_flist *l, uint32_t from, uint32_t to)
{
    for (uint32_t i = from; i < to && i < l->cl.count; i++) {
        const agx_op *o = &l->cl.ops[i];

        if (o->kind == AGX_OP_COPY_TEXTURE && run_upload(f, &o->u.copy_tex) != 0)
            lerror(l, AGX_FRONT_ERR_FAIL);
        else if (o->kind == AGX_OP_COPY_RESOURCE && !copy_is_post(&o->u.copy_res) && !after_dispatch(l, i) && run_copy_resource(f, &o->u.copy_res) != 0)
            lerror(l, AGX_FRONT_ERR_FAIL);
    }
    run_cpu_range(f, l, from, to);       /* INTEGRATION.md 102: the pass before is complete (AGX_KMT_SUBMIT_SYNC) */
}


/* GG3SPEC L.3 (AGX_GG_LISTDRAW): a generator refusal costs the draw / the pass it names, not the list */
#define AGX_FRONT_MAX_DROPS_RS 2048u      /* REGIONSPLIT: one split a distinct slot table */
enum { LD_GIVEUP = 0, LD_RETRY = 1, LD_PASS = 2 };

static void ld_log(agx_front *f, const char *what, uint32_t pass, int draw, const char *reason)
{
    uint32_t h = 2166136261u, i;
    const char *c;

    for (c = reason; *c; c++)
        h = (h ^ (uint8_t)*c) * 16777619u;
    for (i = 0; i < f->ld_nseen; i++)
        if (f->ld_seen[i] == h)
            break;
    if (i < f->ld_nseen)
        return;                                     /* this reason was logged in full already: only the counters move */
    if (f->ld_nseen < 16u)
        f->ld_seen[f->ld_nseen++] = h;
    if (draw >= 0)
        flog(f, "LISTDRAW: %s draw %d of pass %u: %s (logged once per reason; the counters follow each ExecuteCommandLists)", what, draw, pass, reason[0] ? reason : "(no reason given)");
    else
        flog(f, "LISTDRAW: %s pass %u: %s (logged once per reason; the counters follow each ExecuteCommandLists)", what, pass, reason[0] ? reason : "(no reason given)");
}

/* pass `k` of the list was refused by generator v1: drop the draw it names, split the pass at a count limit, or drop the pass.  LD_RETRY = build pass k again, LD_PASS = pass k is gone, LD_GIVEUP = not possible */
static int listdraw_recover(agx_front *f, agx_flist *l, uint32_t k, uint32_t *drops, int gst)
{
    int kind = AGX_G1F_PASS, d = agx_gen1_fail_draw(f->gen1, &kind);
    const char *why = agx_gen1_reason(f->gen1);

    if (!f->gen1 || (gst != AGX_GEN_E_UNSUPPORTED && gst != AGX_GEN_E_PSO))
        return LD_GIVEUP;                           /* only a refusal of the pass's content: a busy generator, no memory or a bad argument is not cured by dropping work */
    if (d >= 0 && *drops < AGX_FRONT_MAX_DROPS_RS) {   /* REGIONSPLIT: a glyph pass splits at every new slot table */
        if (kind == AGX_G1F_DRAW && agx_cl_drop_draw(&l->cl, k, (uint32_t)d) == 0) {
            (*drops)++;
            f->ld_draws++;
            agx_skip_note_why(AGX_SK_LIST_DRAW_DROPPED, why);
            ld_log(f, "dropped", k, d, why);
            return LD_RETRY;
        }
        if (kind == AGX_G1F_SPLIT && d > 0 && agx_cl_split_pass(&l->cl, k, (uint32_t)d) == 0) {
            (*drops)++;
            f->ld_splits++;
            agx_skip_note_why(AGX_SK_LIST_PASS_SPLIT, why);
            ld_log(f, "split at", k, d, why);
            return LD_RETRY;
        }
    }
    if ((agx_gg_bits() & AGX_GG_DROPKEEP) && kind == AGX_G1F_DRAW && f->ld_keep_pass != k + 1u && f->gen1) {   /* only a refusal that names draws (no pack of the class, over the draw budget): a pass-level refusal drops the pass as before (test_texture: an unsupported sampled texture) */
        /* BBDSV DROPKEEP: the draws of the pass cannot be built (no pack of the class / over the budget): keep the pass as the clear-only pass (null_draw_passes: one zero-area triangle of the internal
         * pipeline) instead of dropping it with its clear: the target keeps the clear colour, a corpus diff then shows the real missing pixels */
        uint32_t nd = 0;

        while (agx_cl_drop_draw(&l->cl, k, 0) == 0)
            nd++;
        if (nd) {
            f->ld_keep_pass = k + 1u;
            f->ld_draws += nd;
            agx_skip_note_why(AGX_SK_LIST_DRAW_DROPPED, why);
            ld_log(f, "kept as a clear-only pass, dropped all draws of", k, (int)nd, why);
            return LD_RETRY;
        }
    }
    if (agx_cl_drop_pass(&l->cl, k) != 0)
        return LD_GIVEUP;
    f->ld_keep_pass = 0;
    f->ld_passes++;
    agx_skip_note_why(AGX_SK_LIST_PASS_DROPPED, why);
    ld_log(f, "dropped", k, -1, why);
    return LD_PASS;
}

static void ld_flush_log(agx_front *f)
{
    if (f->ld_draws == f->ld_printed[0] && f->ld_splits == f->ld_printed[1] && f->ld_passes == f->ld_printed[2] && f->ld_refused == f->ld_printed[3])
        return;
    f->ld_printed[0] = f->ld_draws;
    f->ld_printed[1] = f->ld_splits;
    f->ld_printed[2] = f->ld_passes;
    f->ld_printed[3] = f->ld_refused;
    flog(f, "LISTDRAW: dropped draws %u, split passes %u, dropped passes %u, refused lists %u (this device so far)", f->ld_draws, f->ld_splits, f->ld_passes, f->ld_refused);
}

void agx_front_listdraw_counts(const agx_front *f, uint32_t *draws, uint32_t *splits, uint32_t *passes)
{
    if (draws) *draws = f ? f->ld_draws : 0u;
    if (splits) *splits = f ? f->ld_splits : 0u;
    if (passes) *passes = f ? f->ld_passes : 0u;
}

/* PERFPIPE 1a (AGX_GG_PIPEPASS): may pass k of a multi-pass list stay in flight while pass k + 1 is built?  Only when nothing the CPU does sits between the two passes (an upload, a copy, a CPU op: they need
 * the GPU idle, INTEGRATION.md 102), pass k writes no RW texture and no occlusion slot, and pass k + 1 exists.  Pass k + 1 is built (command list + application memory only) while pass k runs; its pools are
 * placed after the wait (front_pre_place), so the GPU never runs two passes at once and a pass that reads the target of the one before sees it complete.  The last pass of the list is always waited for. */
static int pipe_may_overlap(const agx_flist *l, uint32_t k, int *why)
{
    agx_ir_pass a, b;
    uint32_t i;

    if (agx_cl_get_pass(&l->cl, k, &a) != 0 || agx_cl_get_pass(&l->cl, k + 1u, &b) != 0)
        return 0;
    for (i = a.first_op; i < a.first_op + a.op_count && i < l->cl.count; i++) {
        const uint32_t kind = l->cl.ops[i].kind;

        if (kind == AGX_OP_SET_PSIMG || kind == AGX_OP_SET_OCCL || kind == AGX_OP_DISPATCH) {
            *why = 2;
            return 0;
        }
    }
    for (i = a.first_op + a.op_count; i < b.first_op && i < l->cl.count; i++) {
        const uint32_t kind = l->cl.ops[i].kind;

        if (kind == AGX_OP_COPY_TEXTURE || kind == AGX_OP_COPY_BUFFER || kind == AGX_OP_COPY_READBACK || kind == AGX_OP_COPY_RESOURCE || kind == AGX_OP_QUERY_RESOLVE || kind == AGX_OP_QUERY_STAMP ||
            kind == AGX_OP_DISPATCH || is_cpu_op(kind)) {
            *why = 1;
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
 * CHAINBLOB (UMD bit CHAINBLOB, RE-ANSWER-PERFPIPE.md stage 2).  A multi-pass list is sent as blobs of up to 8 consecutive LIGHT passes (AGX_SUBMIT_FLAGS_CHAINOK): the KMD (registry ChainPasses) kicks
 * them back to back and waits once for the last 3D stamp, or runs them one after the other as before (ChainPasses 0: the gain is then only the missing dxgkrnl round trip per pass).  Every pass of a blob
 * has a pool set of its own (agx_gen1_use_set: its own STREAM .. CTXSW, PIPE .. DEPTHBIAS, CONST / ETAB and USC_HEAP VAs), the next blob takes the other group of eight sets, so it is built and placed
 * while this one runs; the single kmt submission in flight is waited for right before the next submit.  Only VA0 is shared: a pass that needs another VA0 table than the one the blob's earlier passes
 * read closes the blob (AGX_GEN_E_BREAK), the next blob rewrites it after the submissions in flight completed.
 * Closing rules (the batch ends before pass j when): CPU work sits between pass j - 1 and j (upload, copy, readback, query, CPU op); pass j is not light (more than CB_MAX_DRAWS draws or a last draw of more
 * than CB_MAX_VERTS vertices), writes an RW texture / occlusion slot or dispatches; the blob has 8 passes; the VA0 table differs; the pass does not fit a pool set (AGX_GEN_E_NOSET: it then runs alone,
 * the old way, in set 0); the blob would name more than 8 distinct render-target ranges (the range table's limit).  An indirect draw anywhere in the list: no chain for the list.
 * Whatever goes wrong while a blob is built releases the sets of that blob and leaves the passes to the old one-pass-a-submission loop (listdraw_recover and all), so the refusal rules do not change.
 * ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ */
#define CB_MAX_DRAWS 16u
#define CB_MAX_VERTS 4096u
#define CB_MAX_RT    8u

static void front_release_done(agx_front *f);

/* the submission with this fence is complete (waits for it; the kmt has at most one nowait submission in flight, and it is the newest one) */
static void cb_wait_fence(agx_front *f, uint64_t fence)
{
    if (!fence || agx_kmt_completed_fence(f->kmt) >= fence)
        return;
    if (f->async_pending && fence <= f->async_fence)
        async_settle(f);
    else
        (void)agx_kmt_wait_fence(f->kmt, fence);
}

/* generator hook: set `set` is about to be placed; whatever used it is complete and it is released.  The state of the set is then "placed, not submitted" until the blob that holds it is submitted */
static void cb_pre_place(void *user, int set)
{
    agx_front *f = (agx_front *)user;

    if (!f || !f->gen1 || set < 0 || set >= (int)AGX_GEN1_NSETS)
        return;
    if (agx_gen1_set_is_placed(f->gen1, (uint32_t)set)) {
        if (f->cb_state[set] == 1 && f->cb_building)
            return;                              /* a pass of the blob under construction holds it: the generator refuses (BUSY) */
        if (f->cb_state[set] == 2)
            cb_wait_fence(f, f->cb_fence[set]);
        else if (f->cb_state[set] == 0) {        /* placed with no record of its submission (a path that does not note it): everything in flight completes */
            async_settle(f);
            if (f->pending)
                cb_wait_fence(f, f->pending_fence);
        }                                        /* state 1 with no blob under construction: placed and never submitted (an abandoned list): the GPU never saw it */
        agx_gen1_release_set(f->gen1, (uint32_t)set);
    }
    f->cb_state[set] = 1;
    f->cb_fence[set] = 0;
}

/* generator hook: the shared VA0 table would be rewritten.  0 = nothing that may read it runs any more; -1 = a pass of the unsubmitted blob reads it */
static int cb_shared_rewrite(void *user)
{
    agx_front *f = (agx_front *)user;

    if (!f)
        return -1;
    if (f->cb_building)
        return -1;
    async_settle(f);
    if (f->pending)
        cb_wait_fence(f, f->pending_fence);
    return 0;
}

/* the sets placed since the last submission belong to the submission with this fence */
static void cb_mark_submitted(agx_front *f, uint64_t fence)
{
    for (uint32_t s = 0; s < AGX_GEN1_NSETS; s++)
        if (f->cb_state[s] == 1) {
            f->cb_state[s] = 2;
            f->cb_fence[s] = fence;
        }
    f->cb_building = 0;
}

/* a blob under construction is given up (a refusal, a kernel error): its sets are released, nothing of it was submitted */
static void cb_abort(agx_front *f)
{
    for (uint32_t s = 0; s < AGX_GEN1_NSETS; s++)
        if (f->cb_state[s] == 1) {
            agx_gen1_release_set(f->gen1, s);
            f->cb_state[s] = 0;
        }
    f->cb_building = 0;
}

static void cb_log(agx_front *f)
{
    agx_gen1_set_stats st;
    char h[128];
    size_t w = 0;
    uint32_t i;

    agx_gen1_set_stats_get(f->gen1, &st);
    for (i = 1; i <= AGX_SUBMIT_MAX_PASSES && w + 16 < sizeof h; i++)
        w += (size_t)snprintf(h + w, sizeof h - w, " %u=%u", i, f->cb_len_hist[i]);
    h[w] = 0;
    if (st.nosets != 0)   /* DWMCHAIN: why passes could not take a set (dwm: Load / region-regime packs); absent while none was refused */
        flog(f, "CHAINBLOB: %u passes refused a pool set: %u Load pack, %u region-regime pack, %u CodeVaRotate, %u set / window range, %u grown code pool, %u pool on a live resource%s", st.nosets, st.nosets_load, st.nosets_region,
             st.nosets_hibase, st.nosets_range, st.nosets_usc, st.nosets_live, f->cb_load ? "" : " (ChainLoad 0: Load / region passes never try a set)");
    flog(f, "CHAINBLOB: %u lists, %u blobs (%u passes; blob length:%s), %u passes alone, blobs stopped by: %u VA0 table, %u no set (layout), %u render-target ranges; %u blobs failed; VA0 table same %u / rewritten %u / waited for %u, set passes %u / %u / %u .. (this device so far)",
         f->cb_lists, f->cb_blobs, f->cb_passes, h, f->cb_single, f->cb_stop_vao, f->cb_stop_nosets, f->cb_stop_rt, f->cb_fail, st.shared_same, st.shared_written, st.shared_waits, st.set_passes[0], st.set_passes[1], st.set_passes[2]);
}

/* the sets, the hooks and the knobs of this device; nothing placed (the device's last pass is complete and released) */
static void cb_enable(agx_front *f, int on)
{
    agx_gen1_set_hooks h;

    if (!f || !f->gen1 || (on != 0) == (f->cb_on != 0))
        return;
    async_settle(f);
    front_release_done(f);
    agx_gen1_release(f->gen1);                   /* the pass memory of an earlier list: complete (async_settle), released before the generator changes the way it places */
    f->pending = 0;
    memset(f->cb_state, 0, sizeof f->cb_state);
    f->cb_building = 0;
    memset(&h, 0, sizeof h);
    h.pre_place_set = cb_pre_place;
    h.shared_rewrite = cb_shared_rewrite;
    h.user = f;
    agx_gen1_set_sets(f->gen1, on, on ? &h : NULL);
    f->cb_on = on != 0;
    if (on && !agx_gen1_sets_on(f->gen1)) {      /* CodeVaRotate puts the pools behind the targets at slots of its own: the two do not combine */
        f->cb_on = 0;
        f->cb_chainok = -1;                      /* "not available": do not ask again */
        flog(f, "CHAINBLOB: not available (AGXUMD_CODEVA_ROTATE is on): the lists go one pass a submission");
        return;
    }
    if (on) {
        f->cb_chainok = agx_kmt_knob("AGXUMD_CHAINOK", "ChainOk", 1) != 0;
        f->cb_load = agx_kmt_knob("AGXUMD_CHAINLOAD", "ChainLoad", 0) != 0;   /* DWMCHAIN */
        agx_gen1_set_load_sets(f->gen1, f->cb_load);
        {
            const int cl = agx_kmt_knob("AGXUMD_CHAINLEN", "ChainLen", (int)AGX_SUBMIT_MAX_PASSES);

            f->cb_maxlen = cl >= 2 && cl <= (int)AGX_SUBMIT_MAX_PASSES ? (uint32_t)cl : AGX_SUBMIT_MAX_PASSES;
        }
        flog(f, "CHAINBLOB on: rotating pool sets (%u), blobs of up to %u light passes (ChainLen; <= %u draws, <= %u vertices in the last draw), AGX_SUBMIT_FLAGS_CHAINOK %s", AGX_GEN1_NSETS - 1u, f->cb_maxlen,
             CB_MAX_DRAWS, CB_MAX_VERTS, f->cb_chainok ? "set (the KMD must know it: ChainOk 0 sends blobs without it)" : "NOT set (ChainOk 0)");
    } else {
        flog(f, "CHAINBLOB off");
    }
}

/* pass k may be part of a chained blob: light, and nothing in it that a chain cannot carry */
static int cb_pass_ok(const agx_flist *l, uint32_t k)
{
    agx_ir_pass p;
    uint32_t i;

    if (agx_cl_get_pass(&l->cl, k, &p) != 0 || p.draw_count == 0 || p.draw_count > CB_MAX_DRAWS)
        return 0;
    if ((uint64_t)p.draw.vertex_count * (p.draw.instance_count ? p.draw.instance_count : 1u) > CB_MAX_VERTS)
        return 0;
    for (i = p.first_op; i < p.first_op + p.op_count && i < l->cl.count; i++) {
        const uint32_t kind = l->cl.ops[i].kind;

        if (kind == AGX_OP_SET_PSIMG || kind == AGX_OP_SET_OCCL || kind == AGX_OP_DISPATCH)
            return 0;
    }
    return 1;
}

/* how many passes from k can go into one blob (0 / 1 = not worth a chain) */
static uint32_t cb_len(const agx_flist *l, uint32_t k, uint32_t n, uint32_t maxlen)
{
    uint32_t m = 0, j;

    for (j = k; j < n && m < maxlen; j++) {
        int why = 0;

        if (!cb_pass_ok(l, j))
            break;
        m++;
        if (j + 1 < n && !pipe_may_overlap(l, j, &why))
            break;                               /* CPU work between the two passes, or pass j writes an RW texture / an occlusion slot */
    }
    return m;
}

/* what the passes of the blob under construction leave behind for submit_placed (a synthetic generator result: the first pass's stream, every distinct render-target range, CodeSame of all) */
typedef struct cb_gen {
    agx_front *f;
    uint32_t base, idx, nrt;
    int code_same;
    agx_gen_result agg;
} cb_gen;

static int cb_gen_fn(void *user, const agx_ir_pass *p, agx_pass_gpu *out)
{
    cb_gen *cg = (cb_gen *)user;
    agx_front *f = cg->f;
    const uint32_t set = cg->base + cg->idx;
    const agx_gen_result *r;
    uint32_t k, nnew = 0, add[AGX_GEN_MAX_SEGS];
    int rc;

    agx_gen1_use_set(f->gen1, set);
    rc = agx_gen1_pass(f->gen1, p, out);
    agx_gen1_use_set(f->gen1, 0);
    if (rc != 0)
        return rc;
    r = agx_gen1_last(f->gen1);
    for (k = 0; r && k < r->nseg; k++) {
        uint32_t q;

        if (r->seg[k].kind != AGX_RPL_SEG_RT || !r->seg[k].size)
            continue;
        for (q = 0; q < cg->agg.nseg; q++)
            if (cg->agg.seg[q].kind == AGX_RPL_SEG_RT && cg->agg.seg[q].va == r->seg[k].va && cg->agg.seg[q].size == r->seg[k].size)
                break;
        if (q == cg->agg.nseg) {
            uint32_t d;

            for (d = 0; d < nnew; d++)
                if (r->seg[add[d]].va == r->seg[k].va && r->seg[add[d]].size == r->seg[k].size)
                    break;
            if (d == nnew)
                add[nnew++] = k;
        }
    }
    if (cg->idx > 0 && cg->nrt + nnew > CB_MAX_RT) {   /* the range table holds 8 inval entries: this pass goes into the next blob */
        agx_gen1_release_set(f->gen1, set);
        f->cb_state[set] = 0;
        f->cb_stop_rt++;
        return AGX_GEN_E_BREAK;
    }
    if (cg->idx == 0) {
        cg->agg.nseg = 2;
        cg->agg.seg[0] = r->seg[0];
        cg->agg.seg[1] = r->seg[AGX_GEN_TPL_STREAM_SEG];
        cg->agg.vs_key = r->vs_key;
        cg->agg.ps_key = r->ps_key;
    }
    for (k = 0; k < nnew && cg->agg.nseg < AGX_GEN_MAX_SEGS; k++)
        cg->agg.seg[cg->agg.nseg++] = r->seg[add[k]];
    cg->nrt += nnew;
    cg->code_same &= r->code_same != 0;
    cg->idx++;
    f->cb_building++;
    return 0;
}

/* One blob of the passes [k, k + m) of the list (fewer when a rule closes it earlier).  Returns the passes it carried (>= 1: submitted, *last_fence / *t0 / *t1 set), or 0 when it was given up before anything
 * was submitted (the sets are released: the caller runs pass k the old way); *fatal = the kernel refused the submission. */
static uint32_t cb_run_blob(agx_front *f, agx_kmt_ctx *ctx, agx_flist *l, uint32_t li, uint32_t k, uint32_t m, uint32_t n, uint64_t *last_fence, uint64_t *t0, uint64_t *t1, int *fatal)
{
    uint8_t blob[AGX_SUBMIT_PRIV_MAX];
    size_t size = 0;
    cb_gen *cg = (cb_gen *)calloc(1, sizeof *cg);   /* the synthetic result is 5 KB: not on the (big-stack worker's) stack twice */
    uint32_t consumed = 0, failed = 0;
    uint64_t fence = 0, a = 0, b = 0;
    int rc, gst = 0, why = 0, ovl;

    if (!cg)
        return 0;
    if (f->async_pending && !f->cb_async_chain)  /* an old-path pass in flight (set 0, POOLFIX pools anywhere below the swapchain window): the sets are placed after it completed */
        async_settle(f);
    cg->f = f;
    cg->base = 1u + f->cb_grp * AGX_SUBMIT_MAX_PASSES;
    cg->code_same = 1;
    f->cb_building = 0;
    rc = agx_submit_from_cl_chain(&l->cl, k, m, cb_gen_fn, cg, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst, AGX_GEN_E_BREAK, AGX_GEN_E_NOSET, &consumed, &failed);
    if (rc != 0 || consumed == 0) {
        if (gst == AGX_GEN_E_NOSET)
            f->cb_stop_nosets++;
        else if (gst != AGX_GEN_E_BREAK)
            f->cb_fail++;
        flog(f, "CHAINBLOB: list %u passes %u..%u: not chained (submit builder %d, generator v1 %d: %s)", li, k, k + m - 1u, rc, gst, agx_gen1_reason(f->gen1)[0] ? agx_gen1_reason(f->gen1) : "no reason");
        cb_abort(f);
        free(cg);
        return 0;
    }
    if (consumed < m) {                          /* a rule closed the blob in front of pass k + consumed (the render-target ranges are counted where they stop it) */
        if (gst == AGX_GEN_E_NOSET)
            f->cb_stop_nosets++;
        else if (gst == AGX_GEN_E_BREAK && strstr(agx_gen1_reason(f->gen1), "VA0"))
            f->cb_stop_vao++;
    }
    if (consumed >= 2 && f->cb_chainok && agx_submit_set_render_flags(blob, size, AGX_SUBMIT_FLAGS_CHAINOK) != 0) {
        flog(f, "CHAINBLOB: list %u passes %u..%u: the blob could not take the CHAINOK flag", li, k, k + consumed - 1u);
        cb_abort(f);
        free(cg);
        f->cb_fail++;
        return 0;
    }
    cg->agg.code_same = cg->code_same;
    async_settle(f);                             /* the blob in flight (the kmt keeps one) completes before this one is submitted: the next blob was built while it ran */
    ovl = k + consumed < n && pipe_may_overlap(l, k + consumed - 1u, &why);
    if (submit_placed(f, ctx, &cg->agg, blob, sizeof blob, size, 1, &fence, &a, &b, ovl) != 0) {
        cb_abort(f);                             /* submit_placed released the generator's sets (nothing else is in flight) */
        *fatal = 1;
        free(cg);
        return 0;
    }
    cb_mark_submitted(f, fence);
    f->cb_async_chain = f->async_pending;
    f->cb_grp ^= 1u;
    if (*t0 == 0)
        *t0 = a;
    *t1 = b;
    if (last_fence)
        *last_fence = fence;
    f->cb_blobs++;
    f->cb_passes += consumed;
    f->cb_len_hist[consumed]++;
    if (consumed == 1)
        f->cb_single++;
    flog(f, "ExecuteCommandLists: list %u passes %u..%u of %u in one blob%s (fence %llu, sets %u..%u)", li, k, k + consumed - 1u, n, consumed >= 2 && f->cb_chainok ? " CHAINOK" : "", (unsigned long long)fence, cg->base,
         cg->base + consumed - 1u);
    if (f->cb_blobs % 256u == 0)
        cb_log(f);
    free(cg);
    (void)failed;
    return consumed;
}

/* INTEGRATION.md 034: a list with more than one render pass (D3D11On12: a draw, then UpdateSubresource of a constant buffer = a copy that ends the pass, then the next draw).  Generator v1 places one pass
 * at a time (the pool addresses follow the target), so every pass is generated, submitted (AGX_KMT_SUBMIT_SYNC: the call returns when the GPU is done) and released in list order, and the uploads / copies
 * recorded between two passes are done on the CPU right before the later pass is generated: the later draw sees the new constants, the earlier one the old.  0 = done, 1 = the list was not executed completely. */
static uint32_t execute_multipass(agx_front *f, agx_kmt_ctx *ctx, agx_flist *l, uint32_t li, uint64_t *last_fence, int resumed)
{
    uint32_t n, k, op = 0, drops = 0;
    uint64_t t0 = 0, t1 = 0, fence = 0;

    const int pipe = f && f->gen1 && (agx_gg_bits() & AGX_GG_PIPEPASS) && !list_has_indirect(l);
    int chain = 0;
    uint32_t chain_from = 0;

    f->ld_keep_pass = 0;
    if (f && f->gen1) {   /* CHAINBLOB: the pool sets are switched on / off between lists, never under a placed pass */
        const int want = (agx_gg_bits() & AGX_GG_CHAINBLOB) != 0;

        if (want != (f->cb_on != 0) && f->cb_chainok >= 0)
            cb_enable(f, want);
        chain = want && f->cb_on && !list_has_indirect(l) && agx_kmt_knob("AGXUMD_CHAINTRY", "ChainTry", 1) != 0;   /* CBFAULT bisect: ChainTry 0 = pool sets on, no blob is tried */
        if (chain)
            f->cb_lists++;
    }
    if (pipe)
        agx_gen1_set_pre_place(f->gen1, front_pre_place, f);   /* PERFPIPE 1a: the previous pass may still run while the next is built; the hook waits for it before the pools are placed */

    {   /* INTEGRATION.md 102: the CPU work in front of the first pass, then the indirect arguments (a pass they leave empty gets its null draw before null_draw_passes looks) */
        agx_ir_pass ip0;

        if (agx_cl_get_pass(&l->cl, 0, &ip0) == 0) {
            if (!resumed)                    /* GG3L: a single-pass list that was split has done its CPU work in front of the pass */
                run_pre_range(f, l, 0, ip0.first_op);
            op = ip0.first_op;
        }
    }
    if (!resumed && resolve_indirect_draws(f, l) != 0) {
        lerror(l, AGX_FRONT_ERR_FAIL);
        return 1;
    }
    null_draw_passes(f, l);
    n = agx_cl_pass_count(&l->cl);
    for (k = 0; k < n; k++) {
        uint8_t blob[AGX_SUBMIT_PRIV_MAX];
        size_t size = 0;
        agx_ir_pass ip;
        int gst = 0, rc;
        uint64_t a = 0, b = 0;

        if ((agx_gg_bits() & AGX_GG_DROPKEEP) && f->ld_keep_pass != k + 1u)
            drops = 0;                                   /* BBDSV DROPKEEP: the drop budget is per pass, not per list (CascadedShadowMaps11 lost 10 passes at 64 drops of the list) */
        if (agx_cl_get_pass(&l->cl, k, &ip) != 0) {
            lerror(l, AGX_FRONT_ERR_FAIL);
            return 1;
        }
        if (!resumed)
            run_pre_range(f, l, op, ip.first_op);
        op = ip.first_op + ip.op_count;
        if (f->pending && agx_kmt_completed_fence(f->kmt) >= f->pending_fence) {      /* the GPU is done with the placed pass memory of the pass before */
            if (f->pending_gen1)
                agx_gen1_release(f->gen1);
            else if (f->gen)
                agx_gen_release(f->gen);
            f->pending = 0;
        }
        if (chain && k >= chain_from) {      /* CHAINBLOB: the passes from k on that a blob can carry go as one */
            const uint32_t m = cb_len(l, k, n, f->cb_maxlen);

            if (m >= 2) {
                int fatal = 0;
                const uint32_t done = cb_run_blob(f, ctx, l, li, k, m, n, last_fence, &t0, &t1, &fatal);

                if (fatal) {
                    agx_skip_note(AGX_SK_EXEC_KERNEL_REFUSED);
                    flog(f, "ExecuteCommandLists: list %u: the kernel refused the chained submission of passes %u.. of %u", li, k, n);
                    lerror(l, AGX_FRONT_ERR_FAIL);
                    return 1;
                }
                if (done) {
                    agx_ir_pass lp;

                    if (agx_cl_get_pass(&l->cl, k + done - 1u, &lp) == 0)
                        op = lp.first_op + lp.op_count;
                    k += done - 1u;
                    continue;
                }
                chain_from = k + m;          /* given up: these passes run one by one (a refusal there is the old recovery's), then chaining starts again */
            }
        }
        if (chain && f->async_pending && f->cb_async_chain)   /* CHAINBLOB: a pass of the old path (set 0) is placed after the chained blob in flight completed: its POOLFIX pools may lie inside the sets' windows */
            async_settle(f);
        for (;;) {
            rc = agx_submit_from_cl_passes(&l->cl, k, 1, agx_gen1_pass, f->gen1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
            if (rc == 0)
                break;
            const int act = listdraw_recover(f, l, k, &drops, gst);

            if (act == LD_RETRY) {                       /* the draw is gone / the pass split: the same pass again (its first half after a split) */
                const uint32_t before = agx_cl_pass_count(&l->cl);

                null_draw_passes(f, l);                  /* a pass the drop left without a draw */
                n = agx_cl_pass_count(&l->cl);
                if (n >= before && agx_cl_get_pass(&l->cl, k, &ip) == 0) {
                    op = ip.first_op + ip.op_count;
                    continue;
                }
            }
            if (act != LD_GIVEUP) {                      /* pass k is gone: its barriers stay, the next pass takes its place */
                n = agx_cl_pass_count(&l->cl);
                op = ip.first_op;
                rc = -100;
            }
            break;
        }
        if (rc == -100) {
            k--;                                         /* unsigned: k = 0 wraps and the loop's k++ brings it back to 0 */
            continue;
        }
        if (rc != 0) {
            agx_skip_note(AGX_SK_LIST_V1_REFUSED);
            f->ld_refused++;
            flog(f, "command list refused: generator v1: %s (pass %u of %u)", agx_gen1_reason(f->gen1)[0] ? agx_gen1_reason(f->gen1) : "(no reason given)", k, n);
            flog(f, "ExecuteCommandLists: list %u not submitted completely (pass %u of %u: submit builder %d, generator v1 %d)", li, k, n, rc, gst);
            l->refusals++;
            lerror(l, AGX_FRONT_ERR_NOTIMPL);
            if (pipe)
                async_settle(f);
            return 1;
        }
        pass_record_pre(f, li, k, n, blob, size);
        int pwhy = 0;
        const int ovl = pipe && k + 1u < n && pipe_may_overlap(l, k, &pwhy);

        if (pipe && k + 1u < n) {
            f->pp_ovl += ovl;
            f->pp_blk_cpu += pwhy == 1;
            f->pp_blk_img += pwhy == 2;
        }
        if (submit_placed(f, ctx, agx_gen1_last(f->gen1), blob, sizeof blob, size, 1, &fence, &a, &b, ovl) != 0) {
            if (pipe)
                async_settle(f);
            agx_skip_note(AGX_SK_EXEC_KERNEL_REFUSED);
            flog(f, "ExecuteCommandLists: list %u: the kernel refused the submission of pass %u of %u", li, k, n);
            lerror(l, AGX_FRONT_ERR_FAIL);
            return 1;
        }
        if (k == 0)
            t0 = a;
        t1 = b;
        if (last_fence)
            *last_fence = fence;
        flog(f, "ExecuteCommandLists: list %u pass %u of %u submitted (fence %llu)", li, k, n, (unsigned long long)fence);
        pass_record_post(f, li, k, n, fence);
    }
    if (pipe && ++f->pp_lists % 1024u == 0)
        flog(f, "PIPEPASS: %u multi-pass lists, %u pass boundaries in flight, %u blocked by CPU work between the passes, %u by a RW texture / dispatch / occlusion slot", f->pp_lists, f->pp_ovl, f->pp_blk_cpu, f->pp_blk_img);
    if (pipe && f->pp_lists % 1024u == 0) {   /* PERFPIPE 2: what ends the passes (agxumd_cmd.c source line: count), top 8 so far in this process */
        char t[200];
        size_t w = 0;
        uint32_t r, line = 0, c;

        for (r = 0; r < 8 && (c = agx_cl_endpass_top(r, &line)) != 0 && w + 24 < sizeof t; r++)
            w += (size_t)snprintf(t + w, sizeof t - w, " cmd.c:%u=%u", line, c);
        t[w] = 0;
        flog(f, "PIPEPASS: passes ended at (agxumd_cmd.c line = count):%s", t);
    }
    if (!resumed)
        run_pre_range(f, l, op, l->cl.count);
    agx_front_fill_stamps(l, t0, t1);
    run_readbacks(f, l);
    return 0;
}

/* the generator's placed pass memory goes back once the GPU is done with it */
static void front_release_done(agx_front *f)
{
    const uint64_t p9t = AGX_LAT3_ON() ? agx_query_now_ticks() : 0;   /* PERF9 LAT3 */
    if (f && f->pending && agx_kmt_completed_fence(f->kmt) >= f->pending_fence) {
        if (f->pending_gen1)
            agx_gen1_release(f->gen1);
        else if (f->gen)
            agx_gen_release(f->gen);
        f->pending = 0;
    }
    if (p9t)
        g_agx_lat3.p9_reldone += agx_query_now_ticks() - p9t;
}

/* PERF.md section 13 (Busy bit 1): generator v1's pre-place hook: the submission in flight completes and its pass is released, then the new pass is placed */
static void front_pre_place(void *user)
{
    agx_front *f = (agx_front *)user;

    async_settle(f);
    front_release_done(f);
    if (f && f->gen1 && (agx_gg_bits() & AGX_GG_LOGREG) && agx_gen1_placed(f->gen1))   /* PVASALIAS: the release hook left the pass memory placed (the owner state of the refusal) */
        flog(f, "PVASALIAS: release hook: pass memory still placed: pending %d (gen1 %d) fence %llu completed %llu async_pending %d async_fence %llu", f->pending, f->pending_gen1,
             (unsigned long long)f->pending_fence, (unsigned long long)agx_kmt_completed_fence(f->kmt), f->async_pending, (unsigned long long)f->async_fence);
}

/* PERF.md section 13 (Busy bit 1, AsyncDeep): a single-pass render list with no CPU work (no upload, copy, readback or query) may be built while the previous submission runs: the wait moves from
 * the start of the list to the placement (front_pre_place). Everything before the placement reads the command list and application memory only. */
static int front_deep(agx_front *f, const agx_flist *l)
{
    return f && (f->busy_bits & 2) && f->gen1 && f->async_pending && !l->refused && agx_cl_dispatch_count(&l->cl) == 0 && agx_cl_pass_count(&l->cl) == 1 && !list_has_cpu_after(l);
}

static uint32_t front_execute_body(agx_front *f, agx_kmt_ctx *ctx, agx_flist *const *lists, uint32_t count, uint64_t *last_fence);

uint32_t agx_front_exec_refusals(const agx_front *f) { return f ? f->exec_refusals : 0u; }
const char *agx_front_drop_why(const agx_front *f) { return f && f->drop_why[0] ? f->drop_why : "unnamed"; }
uint32_t agx_front_skipped_depth_only(const agx_front *f) { return f ? f->skipped_depth_only : 0u; }

typedef struct exec_job { agx_front *f; agx_kmt_ctx *ctx; agx_flist *const *lists; uint32_t count; uint64_t *last_fence; uint32_t r; } exec_job;
static void exec_job_fn(void *p)
{
    exec_job *j = (exec_job *)p;

    agx_kmt_proc_lock();   /* P9HANG round 19: one device of the process at a time places and submits passes (their pools share the process's fixed VAs, agxumd_pvas.h) */
    j->r = front_execute_body(j->f, j->ctx, j->lists, j->count, j->last_fence);
    agx_kmt_proc_unlock();
}

/* PASSMERGE statistics (this process): logged every 128 ExecuteCommandLists calls when they changed */
static void passmerge_log(agx_front *f)
{
    static uint32_t last[4], calls;
    uint32_t s[4];

    if (!(agx_gg_bits() & AGX_GG_PASSMERGE) || ++calls % 128u != 0)
        return;
    agx_cl_passmerge_stats(&s[0], &s[1], &s[2], &s[3]);
    if (memcmp(s, last, sizeof s) == 0)
        return;
    memcpy(last, s, sizeof last);
    flog(f, "PASSMERGE: %u clear-only passes moved into a later pass (%u passes skipped over), %u clear-only passes left in closed lists, %u viewport / scissor changes kept in the pass (this process so far)", s[0], s[1], s[2], s[3]);
}

uint32_t agx_front_execute(agx_front *f, agx_kmt_ctx *ctx, agx_flist *const *lists, uint32_t count, uint64_t *last_fence)
{
    passmerge_log(f);
    exec_job j;

    if (f)
        f->executing = 1;
    /* the execution builds a pass with frames of 14 + 23 + 56 KB in series (agx_scene_build, front_execute_body, agx_g1_build_multi): on a host thread with little stack left it runs on the big-stack worker (INTEGRATION.md 152) */
    j.f = f; j.ctx = ctx; j.lists = lists; j.count = count; j.last_fence = last_fence; j.r = 0;
    (void)agx_bigstack_run_if_low(exec_job_fn, &j, 512u << 10);
    if (f)
        f->executing = 0;
    return j.r;
}

static uint32_t front_execute_body(agx_front *f, agx_kmt_ctx *ctx, agx_flist *const *lists, uint32_t count, uint64_t *last_fence)
{
    if (f && !f->busy_read) {   /* PERF.md section 13 */
        f->busy_bits = agx_kmt_knob("AGXUMD_BUSY", "Busy", AGXUMD_DEF_BUSY);
        f->busy_read = 1;
        if ((f->busy_bits & 2) && f->gen1)
            agx_gen1_set_pre_place(f->gen1, front_pre_place, f);
        if (f->busy_bits)
            flog(f, "Busy %d: bit 0 escape handle ladder (RenderDefer probe), bit 1 AsyncDeep (build while the previous submission runs)", f->busy_bits);
    }
    uint32_t dropped = 0;

    if (f)
        f->drop_why[0] = 0;
    for (uint32_t i = 0; i < count; i++) {
        agx_flist *l = lists[i];
        uint8_t blob[AGX_SUBMIT_PRIV_MAX];   /* the user block is inline (ABI v2) */
        size_t size = 0;
        int gst = 0, rc, used1 = 0, multi;
        uint64_t ts0 = 0, ts1 = 0;               /* the clock just before the list's first submission / when its last one is complete (EndQuery(TIMESTAMP)) */
        uint64_t fence = 0;
        const agx_gen_result *res = NULL;
        char v1why[400];

        v1why[0] = 0;
        if (!l || !l->cl.closed || l->cl.error)
            continue;
        l->cpu_done_upto = 0;                /* INTEGRATION.md 102 */
        AGX_LAT3_MARK(3);
        if (front_deep(f, l))
            f->deep_jobs++;                  /* PERF.md section 13: waited at the placement instead */
        else
            async_settle(f);                 /* PERF.md section 6: the submission an earlier list left in flight is complete before the CPU touches pass memory */
        AGX_LAT3_MARK(4);
        multi = f && f->gen1 && agx_cl_dispatch_count(&l->cl) == 0 && agx_cl_pass_count(&l->cl) > 1;   /* INTEGRATION.md 034: one submission per pass, the copies between the passes are done in order */
        copy_records(f, i, l);               /* DWMCOPY.md */
        if (f && !multi) {
            run_uploads(f, l);
            run_pre_copies(f, l);
        }
        AGX_LAT3_MARK(5);               /* texture uploads first, in list order: the passes of the list (and of later lists) sample what they wrote */
        if (l->refused) {
            agx_skip_note(AGX_SK_EXEC_NOT_SUBMITTED);
            flog(f, "ExecuteCommandLists: list %u not submitted (refused while recording)", i);
            drop_why(f, "refused while recording");
            dropped++;
            continue;
        }
        if (f && !multi && resolve_indirect_draws(f, l) != 0) {    /* INTEGRATION.md 102: ExecuteIndirect draws read their arguments now (after the CPU work in front of the passes) */
            drop_why(f, "indirect draw arguments");
            lerror(l, AGX_FRONT_ERR_FAIL);
            dropped++;
            continue;
        }
        if (agx_cl_dispatch_count(&l->cl) != 0) {   /* COMPUTE.md: a list of dispatches (and copies); a list that also renders is not split yet */
            char cwhy[300];
            uint32_t k, cache_first, cache_last, first_disp = next_dispatch(l, 0);
            const int ordered = dispatch_ordered(l);     /* INTEGRATION.md 102: CPU work between the dispatches or indirect dispatches: one by one, in order, no hints, no batching */

            if (agx_cl_pass_count(&l->cl) != 0) {
                flog(f, "ExecuteCommandLists: list %u not submitted: it mixes render passes and compute dispatches (AGX UNRESOLVED(compute-split): the list is not split at the dispatch yet)", i);
                l->refusals++;
                drop_why(f, "passes and dispatches mixed");
                lerror(l, AGX_FRONT_ERR_NOTIMPL);
                dropped++;
                continue;
            }
            ts0 = agx_query_now_ticks();
            {   /* PERF.md item 2 (switch AGXUMD_CACHEHINT / HKLM\\SOFTWARE\\AgxUmd\\CacheHint, default 0): between the dispatches of this loop the CPU touches no GPU memory of the process (copies run before
                 * the loop and readbacks after it), so a dispatch after the first needs no clean but its CS buffer, and one before the last no invalidate. The KMD honours this only with CacheScope 1. */
                static int hint_on = -1;
                uint32_t first = l->cl.count, last = l->cl.count;

                if (hint_on < 0)
                    hint_on = agx_kmt_knob("AGXUMD_CACHEHINT", "CacheHint", 1) != 0; /* INTEGRATION.md 029: default on (M2-PREP 71 (d)); 0 = off */
                for (k = 0; hint_on && k < l->cl.count; k++)
                    if (l->cl.ops[k].kind == AGX_OP_DISPATCH) {
                        if (first == l->cl.count)
                            first = k;
                        last = k;
                    }
                cache_first = hint_on && !ordered ? first : l->cl.count;
                cache_last = last;
            }
            {   /* PERF.md section 6 (switch AGXUMD_COMPUTEBATCH / HKLM\\SOFTWARE\\AgxUmd\\ComputeBatch, default 0; needs a KMD that knows AGX_SUBMIT_FLAGS_CHAIN): the dispatches of the list without
                 * textures, up to AGX_CS_CHAIN_MAX in a row, go out as ONE chain submission (one CDM stream, one job). 1 = Mesa's full barrier between the launches, 2 = the macOS single-launch barrier.
                 * A dispatch with a texture or RW texture runs alone as before (its shadow is CPU-written, a RW texture is written back after its fence). */
                int batch_mode = 0;

                if (f && !f->batch_read) {
                    f->batch_mode = agx_kmt_knob("AGXUMD_COMPUTEBATCH", "ComputeBatch", AGXUMD_DEF_COMPUTEBATCH);
                    f->batch_read = 1;
                    if (f->batch_mode > 0)
                        flog(f, "compute batching on (ComputeBatch %d): up to %u dispatches per submission, %s barrier between launches", f->batch_mode, AGX_CS_CHAIN_MAX,
                             f->batch_mode == 2 ? "the single-launch 0x60000160" : "the full 0x600fffff");
                }
                if (f)
                    batch_mode = f->batch_mode;
                if (batch_mode > 0 && f && f->cf && !ordered) {
                    const agx_dispatch *cd[AGX_CS_CHAIN_MAX];
                    uint32_t nc, kf, kl, q, hints;
                    int failed = 0;

                    for (k = next_dispatch(l, 0); k < l->cl.count && !failed; k = next_dispatch(l, kl + 1)) {
                        kf = kl = k;
                        cd[0] = &l->cl.disp[l->cl.ops[k].u.disp.index];
                        nc = 1;
                        if (!(cd[0]->tex_src_mask | cd[0]->img_src_mask))   /* barriers and state between the dispatches: the chain's CDM barriers order the launches */
                            for (q = next_dispatch(l, k + 1); q < l->cl.count && nc < AGX_CS_CHAIN_MAX; q = next_dispatch(l, q + 1)) {
                                const agx_dispatch *dd = &l->cl.disp[l->cl.ops[q].u.disp.index];

                                if (dd->tex_src_mask | dd->img_src_mask)
                                    break;
                                cd[nc++] = dd;
                                kl = q;
                            }
                        hints = cache_first != l->cl.count ? (kf != cache_first ? AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS : 0u) | (kl != cache_last ? AGX_SUBMIT_FLAGS_NO_CPU_READ : 0u) : 0u;
                        if (cache_first != l->cl.count)
                            agx_cfront_set_hints(f->cf, hints);
                        cscope_before(f, cd, nc, hints);
                        if (nc == 1)
                            failed = agx_cfront_run(f->cf, ctx, cd[0], &fence, cwhy, sizeof cwhy) != 0;
                        else
                            failed = agx_cfront_run_chain(f->cf, ctx, cd, nc, batch_mode == 2 ? AGX_CS_BARRIER_SINGLE : AGX_CS_BARRIER_FULL, &fence, cwhy, sizeof cwhy) != 0;
                        cscope_after(f, cd, nc, hints, failed);
                        if (failed) {
                            flog(f, "ExecuteCommandLists: list %u: %u dispatch(es) from op %u failed: %s", i, nc, kf, cwhy);
                            drop_why_cs(f, cwhy);
                        }
                        else if (last_fence)
                            *last_fence = fence;
                    }
                    if (failed) {
                        lerror(l, AGX_FRONT_ERR_FAIL);
                        dropped++;
                        continue;
                    }
                    agx_front_fill_stamps(l, ts0, agx_query_now_ticks());
                    run_readbacks(f, l);
                    continue;
                }
            }
            for (k = 0; k < l->cl.count; k++) {
                if (l->cl.ops[k].kind != AGX_OP_DISPATCH)
                    continue;
                if (ordered && f) {
                    run_cpu_range(f, l, first_disp, k);
                    if (resolve_indirect_dispatch(f, l, k) != 0) {
                        drop_why(f, "indirect dispatch arguments");
                        lerror(l, AGX_FRONT_ERR_FAIL);
                        dropped++;
                        break;
                    }
                    if (l->cl.ops[k].u.disp.skip)
                        continue;
                }
                const agx_dispatch *one = &l->cl.disp[l->cl.ops[k].u.disp.index];
                const uint32_t hints = cache_first != l->cl.count ? (k != cache_first ? AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS : 0u) | (k != cache_last ? AGX_SUBMIT_FLAGS_NO_CPU_READ : 0u) : 0u;
                int bad;

                if (f && f->cf && cache_first != l->cl.count)
                    agx_cfront_set_hints(f->cf, hints);
                if (f && f->cf)
                    cscope_before(f, &one, 1, hints);
                bad = !f || !f->cf || agx_cfront_run(f->cf, ctx, one, &fence, cwhy, sizeof cwhy) != 0;
                if (f && f->cf)
                    cscope_after(f, &one, 1, hints, bad);
                if (bad) {
                    flog(f, "ExecuteCommandLists: list %u: dispatch %u failed: %s", i, l->cl.ops[k].u.disp.index, f && f->cf ? cwhy : "no compute side");
                    if (f && f->cf)
                        drop_why_cs(f, cwhy);
                    else
                        drop_why(f, "no compute side");
                    lerror(l, AGX_FRONT_ERR_FAIL);
                    dropped++;
                    break;
                }
                if (last_fence)
                    *last_fence = fence;
            }
            if (f && k == l->cl.count) {
                agx_front_fill_stamps(l, ts0, agx_query_now_ticks());
                run_readbacks(f, l);
            }
            continue;
        }
        if (agx_cl_pass_count(&l->cl) == 0) {
            ts0 = agx_query_now_ticks();
            agx_front_fill_stamps(l, ts0, ts0);
            if (f)
                run_readbacks(f, l);         /* a list of copies only (the data came from an earlier submission; AGX_KMT_SUBMIT_SYNC) */
            continue;                        /* nothing to draw: barriers and state only */
        }
        if (multi) {
            if (execute_multipass(f, ctx, l, i, last_fence, 0)) {
                drop_why(f, "multipass list");
                dropped++;
            }
            continue;
        }
        front_release_done(f);               /* the GPU is done with the placed pass memory */
        /* ---- generator v1: the scene classes of agxumd_gen1.h from the program pack of the pair ---- */
        if (f && f->gen1) {
            null_draw_passes(f, l);
            if (agx_cl_pass_count(&l->cl) == 0) {         /* GG1 item 8: every pass was a depth-only clear and was dropped: nothing to build, the list completes like a list of copies */
                ts0 = agx_query_now_ticks();
                agx_front_fill_stamps(l, ts0, ts0);
                run_readbacks(f, l);
                continue;
            }
            AGX_LAT3_MARK(0);
            rc = agx_submit_from_cl(&l->cl, agx_gen1_pass, f->gen1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
            AGX_LAT3_MARK(1);
            if (rc != 0) {   /* GG3SPEC L.3: the refusal costs the draw / pass it names, not the list */
                uint32_t drops = 0, pc = 1;

                f->ld_keep_pass = 0;
                while (listdraw_recover(f, l, 0, &drops, gst) != LD_GIVEUP) {
                    null_draw_passes(f, l);
                    pc = agx_cl_pass_count(&l->cl);
                    if (pc != 1)
                        break;
                    rc = agx_submit_from_cl(&l->cl, agx_gen1_pass, f->gen1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
                    if (rc == 0)
                        break;
                }
                if (rc != 0 && pc > 1) {                  /* the pass was split: the list goes the multi-pass way (its CPU work is done) */
                    if (execute_multipass(f, ctx, l, i, last_fence, 1)) {
                        drop_why(f, "multipass list");
                        dropped++;
                    }
                    continue;
                }
                if (rc != 0 && pc == 0) {                 /* the only pass was dropped: the list completes like a list of copies (GG1 item 8) */
                    ts0 = agx_query_now_ticks();
                    agx_front_fill_stamps(l, ts0, ts0);
                    run_readbacks(f, l);
                    continue;
                }
            }
            if (rc == 0) {
                used1 = 1;
                res = agx_gen1_last(f->gen1);
            } else {
                snprintf(v1why, sizeof v1why, "%s", agx_gen1_reason(f->gen1));
                if (!f->gen || (gst != AGX_GEN_E_PSO && gst != AGX_GEN_E_UNSUPPORTED)) {   /* nothing to fall back to, or a failure no other generator would cure */
                    agx_skip_note(AGX_SK_LIST_V1_REFUSED);
                    flog(f, "command list refused: generator v1: %s", v1why[0] ? v1why : "(no reason given)");
                    flog(f, "ExecuteCommandLists: list %u not submitted (submit builder %d, generator v1 %d)", i, rc, gst);
                    drop_why(f, "v1 %s", v1why[0] ? v1why : "no reason");
                    l->refusals++;
                    lerror(l, AGX_FRONT_ERR_NOTIMPL);
                    dropped++;
                    continue;
                }
                flog(f, "ExecuteCommandLists: list %u: generator v1 does not take it (%s), trying generator v0", i, v1why);
            }
        }
        if (!used1) {
            front_pre_place(f);              /* PERF.md section 13: a deep list that generator v1 did not take: the old order before generator v0 */
            if (f) {
                v0_reasons *rs = (v0_reasons *)calloc(1, sizeof *rs);

                if (!rs) {
                    drop_why(f, "out of memory");
                    lerror(l, AGX_FRONT_ERR_FAIL);
                    dropped++;
                    continue;
                }
                v0_check_list(f, l, rs);
                if (rs->n) {
                    for (uint32_t k = 0; k < rs->n; k++) {
                        agx_skip_note_why(AGX_SK_LIST_REFUSED, rs->text[k]);
                        flog(f, "command list refused: %s", rs->text[k]);
                    }
                    flog(f, "ExecuteCommandLists: list %u not submitted (%u reason%s: what generator v0 cannot draw)", i, rs->n, rs->n == 1 ? "" : "s");
                    drop_why(f, "v0 %s", rs->text[0]);
                    l->refusals += rs->n;
                    free(rs);
                    lerror(l, AGX_FRONT_ERR_NOTIMPL);
                    dropped++;
                    continue;
                }
                free(rs);
            }
            if (!f || !f->gen) {
                flog(f, "ExecuteCommandLists: list %u not submitted: no generator (template / shader cache / program pack not loaded)", i);
                drop_why(f, "no generator");
                lerror(l, AGX_FRONT_ERR_NOTIMPL);
                dropped++;
                continue;
            }
            rc = agx_submit_from_cl(&l->cl, agx_gen_pass, f->gen, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
            if (rc != 0) {
                flog(f, "ExecuteCommandLists: list %u not submitted (submit builder %d, generator %d): %s", i, rc, gst, agx_gen_reason(f->gen));
                drop_why(f, "v0 %s", agx_gen_reason(f->gen));
                lerror(l, AGX_FRONT_ERR_NOTIMPL);
                dropped++;
                continue;
            }
            res = agx_gen_last(f->gen);
        }
        if (used1)
            pass_record_pre(f, i, 0, 1, blob, size);   /* F6V3.md Q3: the single-pass path too */
        AGX_LAT3_MARK(2);
        /* PERF.md section 6 (AsyncSubmit): only the last list of the call, with no CPU work after it, may stay in flight */
        if (submit_placed(f, ctx, res, blob, sizeof blob, size, used1, &fence, &ts0, &ts1, i + 1 == count && !list_has_cpu_after(l)) != 0) {
            agx_skip_note(AGX_SK_EXEC_KERNEL_REFUSED);
            flog(f, "ExecuteCommandLists: list %u: the kernel refused the submission", i);
            drop_why(f, "kernel refused the submission");
            lerror(l, AGX_FRONT_ERR_FAIL);
            dropped++;
            continue;
        }
        if (used1)
            pass_record_post(f, i, 0, 1, fence);
        if (f->async_pending && f->async_fence == fence) {      /* left in flight: the next list (or the device's end) waits for it */
            if (last_fence)
                *last_fence = fence;
            continue;
        }
        agx_front_fill_stamps(l, ts0, ts1);
        /* AGX_KMT_SUBMIT_SYNC: the m1b KMD blocks in SubmitCommandVirtual until the stamps are in, so the target is final here.  With an asynchronous KMD this must wait for `fence`
         * first (M2-PREP.md, KMD work list item "completion"). */
        run_readbacks(f, l);
        if (last_fence)
            *last_fence = fence;
    }
    if (f)
        ld_flush_log(f);
    return dropped;
}

/* ------------------------------------------------------------------------------------------------ */
/* VIDEO.md step 2: the video processor's blit, on the CPU                                           */
/* ------------------------------------------------------------------------------------------------ */

/* the allocation that holds [va, va + span) and its CPU view (locked when the allocation keeps none) */
static int vid_view(agx_front *f, uint64_t va, uint64_t span, agx_kmt_alloc **a, uint8_t **base, int *locked)
{
    void *cpu = NULL;

    *locked = 0;
    *a = mem_find(f, va, span);
    if (!*a)
        return -1;
    (void)agx_kmt_defer_settle(f->kmt, (*a)->gpu_va, (*a)->size);   /* PERF.md section 13: deferred target invalidates first */
    if (!(cpu = (*a)->cpu)) {
        if (agx_kmt_lock(f->kmt, *a, &cpu) != AGX_KMT_OK)
            return -1;
        *locked = 1;
    }
    *base = (uint8_t *)cpu + (va - (*a)->gpu_va);
    return 0;
}

static int vid_fbc(const agx_vid_surf *s, struct agx_fbc_surf *fs)
{
    unsigned fmt;

    return rb_fmt(s->format, &fmt) != 0 || rt_layout(fs, s->width, s->height, fmt) != AGX_OK ? -1 : 0;
}

#define VWHY(...) do { if (why && cap) snprintf(why, cap, __VA_ARGS__); } while (0)

int agx_front_video_blit(agx_front *f, const agx_video_blit *b, char *why, size_t cap)
{
    const char *cw = "";
    agx_kmt_alloc *sa = NULL, *da = NULL;
    uint8_t *sbase = NULL, *dbase = NULL, *simg = NULL, *dimg = NULL;
    const uint8_t *src0, *uv = NULL;
    uint32_t spitch, uvpitch = 0;
    int slock = 0, dlock = 0, rc = -1;
    struct agx_fbc_surf ss, ds;
    uint64_t sspan, dspan;

    memset(&ss, 0, sizeof ss);
    memset(&ds, 0, sizeof ds);
    if (why && cap)
        why[0] = 0;
    if (!f || !b) {
        VWHY("no front or no blit");
        return -1;
    }
    if (agx_vid_blit_check(b, &cw) != 0) {
        VWHY("%s", cw);
        return -1;
    }
    async_settle(f);                     /* the device's submission in flight (it may have rendered or uploaded the input) is complete before the CPU reads */
    if (b->src.format == AGX_VID_DXGI_NV12) {
        sspan = b->src.uv_offset + (uint64_t)b->src.pitch * (b->src.height / 2);
    } else if (b->src.layout == AGX_LAYOUT_COMPRESSED) {
        if (vid_fbc(&b->src, &ss) != 0) { VWHY("no compressed layout for the %ux%u input (format %u)", b->src.width, b->src.height, b->src.format); return -1; }
        sspan = (uint64_t)ss.data_bytes + ss.tag_bytes;
    } else {
        sspan = (uint64_t)b->src.pitch * (b->src.height - 1) + (uint64_t)b->src.width * 4;
    }
    if (b->dst.layout == AGX_LAYOUT_COMPRESSED) {
        if (vid_fbc(&b->dst, &ds) != 0) { VWHY("no compressed layout for the %ux%u output (format %u)", b->dst.width, b->dst.height, b->dst.format); return -1; }
        dspan = (uint64_t)ds.data_bytes + ds.tag_bytes;
    } else {
        if (b->dst.pitch < b->dst.width * 4u) { VWHY("output pitch %u below the row bytes", b->dst.pitch); return -1; }
        dspan = (uint64_t)b->dst.pitch * (b->dst.height - 1) + (uint64_t)b->dst.width * 4;
    }
    if (vid_view(f, b->src.va, sspan, &sa, &sbase, &slock) != 0) { VWHY("the input (va 0x%llx, %llu bytes) is not a registered allocation or does not lock", (unsigned long long)b->src.va, (unsigned long long)sspan); goto out; }
    if (vid_view(f, b->dst.va, dspan, &da, &dbase, &dlock) != 0) { VWHY("the output (va 0x%llx, %llu bytes) is not a registered allocation or does not lock", (unsigned long long)b->dst.va, (unsigned long long)dspan); goto out; }
    src0 = sbase;
    spitch = b->src.pitch;
    if (b->src.format == AGX_VID_DXGI_NV12) {
        uv = sbase + b->src.uv_offset;
        uvpitch = b->src.pitch;
    } else if (b->src.layout == AGX_LAYOUT_COMPRESSED) {
        simg = (uint8_t *)malloc((size_t)b->src.width * b->src.height * 4);
        if (!simg || agx_fbc_decode(&ss, sbase, ss.data_bytes, sbase + ss.data_bytes, ss.tag_bytes, simg, (size_t)b->src.width * b->src.height * 4, NULL) != AGX_OK) {
            VWHY("the compressed input does not decode");
            goto out;
        }
        src0 = simg;
        spitch = b->src.width * 4;
    }
    if (b->dst.layout == AGX_LAYOUT_COMPRESSED) {     /* decode, change the target rectangle, encode with raw records (the record type of the driver's pre-fill) */
        const size_t n = (size_t)b->dst.width * b->dst.height * 4;

        dimg = (uint8_t *)malloc(n);
        if (!dimg || agx_fbc_decode(&ds, dbase, ds.data_bytes, dbase + ds.data_bytes, ds.tag_bytes, dimg, n, NULL) != AGX_OK) {
            VWHY("the compressed output does not decode");
            goto out;
        }
        if (agx_vid_convert(b, src0, spitch, uv, uvpitch, dimg, b->dst.width * 4, &cw) != 0) { VWHY("%s", cw); goto out; }
        if (rt_put(&ds, dimg, n, dbase) != AGX_OK) { VWHY("the output does not encode"); goto out; }
    } else if (agx_vid_convert(b, src0, spitch, uv, uvpitch, dbase, b->dst.pitch, &cw) != 0) {
        VWHY("%s", cw);
        goto out;
    }
    agx_kmt_note_written(f->kmt, b->dst.va, dspan);
    f->video_blits++;
    rc = 0;
out:
    free(simg);
    free(dimg);
    if (dlock)
        (void)agx_kmt_unlock(f->kmt, da);
    if (slock)
        (void)agx_kmt_unlock(f->kmt, sa);
    return rc;
}

uint32_t agx_front_video_blits(const agx_front *f) { return f ? f->video_blits : 0; }
