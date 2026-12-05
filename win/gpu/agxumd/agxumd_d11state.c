// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d11state.c - see agxumd_d11state.h.  Portable C (no Windows header); host-tested by tests/agxumd_host/test_d3d11state.c. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_skip.h"
#include "agxumd_d11state.h"
#include "agxumd_gen1.h"
#include "agxumd_rtc.h"
#include "agxumd_cdisp.h"
#include "agxumd_cfront.h"
#include "agxumd_bind.h"
#include "agxumd_gg.h"
#include "agxumd_fmt_hw.h"
#include "agxumd_texdesc.h"

#define CPSO_BASE 0x40000000u   /* compute pipeline ids live apart from the graphics ids */
#define SWZ_IDENTITY 0x1688u    /* D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING */
#define AGX_TEXBUF_W 4096u      /* = AGX3_TEXBUF_WIDTH of third_party/agx3c/agx3_binding.h (round 21a; agxumd_rtc.c checks it) */
#define CD_SIG_ID 1u
#define GM_SIG_ID 2u
#define NLOGGED 16u

typedef struct pso_key {
    uint16_t vs, ps, il, bs, rs, dss;
    uint8_t topo, nrt, pad0[2];
    uint32_t mask;
    uint8_t rtf[8];
    uint8_t dsf, pad1[3];
    uint8_t uavf[8];                         /* PSTBUF: DXGI format of the typed buffer view bound to pixel UAV u<i> (0 = none / not typed; DXGI values of the lowered set are < 256) */
} pso_key;                                   /* 40 bytes, zeroed before filling: compared with memcmp */
typedef char pso_key_size_check[sizeof(pso_key) == 40 ? 1 : -1];

static uint32_t view_typed_fmt(const agx_d11_view *v);   /* PSTBUF, below */

typedef struct pso_ent { pso_key key; uint32_t pso_id; uint8_t used, pad[3]; } pso_ent;   /* used: 0 empty, 1 live, 2 removed (tombstone: keeps the probe chain, never matches) */

typedef struct sid_pool { uint32_t next; uint16_t *freel; uint32_t nfree, capfree; } sid_pool;

typedef struct agx_d11_defer {
    uint32_t kind, sid;
    int has_fs;  agx_front_shader fs;
    uint32_t *psos;  uint32_t npsos;
    uint32_t cpso;
    agx_d11_cvars *cv;                       /* GG5SPEC T.1 variants */
} agx_d11_defer;

struct agx_d11_sdev {
    agx_front *front;  agx_d11_dev *d11;  agx_d3d11_log_fn log;
    sid_pool pool[AGX_D11_OK_COUNT];
    pso_ent *tab;  uint32_t tabcap, tabused;
    uint32_t next_pso, next_cpso;
    uint32_t list_seen;                      /* the list id the front's list state was last made known for */
    uint32_t cur_pso, cur_valid, emitted_pso;
    int zdraw;                               /* LEDGER1: the targets last sent were the depth-only form of a NULL pixel shader draw (the colour targets left out) */
    uint32_t bl_pso;                   /* BINDLIM: the pipeline whose dense texture / sampler map the pixel arrays hold (0 = the arrays hold register order) */
    int fresh;                               /* this predraw starts a list: unbound (NULL) slots need no op */
    uint32_t cb_logged[AGX_D11_NSTAGE];      /* bit per slot: the beyond-the-IR-limit line was printed */
    struct { uint32_t id, slot; } h5_logged[NLOGGED];  uint32_t nh5;
    uint32_t misc_logged;                    /* one bit per once-only line */
#define AGX_D11_SKIPLOG_MAX 16u
    const char *skip_why[AGX_D11_SKIPLOG_MAX];  uint32_t nskip_why;   /* GG1: the memory-only reasons a skipped draw already logged (once per device and reason) */
    agx_cd_sig cd_sig;  int cd_sig_ok;
    uint32_t gm_pso;  int gm_state;           /* GENMIPS: the box-filter pipeline (0 = not made yet, 1 = ok, -1 = the compiler refused it) */
    agx_d11_ident *ctr_pool;  uint32_t ctr_used[AGX_D11_NCTR / 32u];   /* GG5SPEC K.2 */
    agx_d11_sstats st;
    uint32_t pending;                        /* deferred destroys not yet run */
};

enum { LG_NOVS = 1u, LG_NOPS = 2u, LG_UAV = 4u, LG_HOLE = 8u, LG_VSSRV = 16u, LG_SRVHI = 32u, LG_CSSMP = 64u, LG_NOCS = 128u, LG_SRVBAD = 256u, LG_TILE_CS = 512u, LG_TILE_CUBE = 1024u, LG_TILE_VS = 2048u, LG_ADJ = 4096u, LG_PSUAV = 8192u };

static void slog(agx_d11_sdev *s, const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    if (!s || !s->log)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    s->log("%s", buf);
}

static int once(agx_d11_sdev *s, uint32_t bit)
{
    if (s->misc_logged & bit)
        return 0;
    s->misc_logged |= bit;
    return 1;
}

/* ---------------- device-level state ---------------- */

static agx_d3d11_log_fn g_shlog;   /* SHAREDFLUSH T1 */

agx_d11_sdev *agx_d11_sdev_create(agx_front *front, agx_d11_dev *d11, agx_d3d11_log_fn log)
{
    agx_d11_sdev *s = (agx_d11_sdev *)calloc(1, sizeof *s);
    uint32_t k;

    if (!s)
        return NULL;
    s->front = front;
    s->d11 = d11;
    s->log = log;
    if (log)
        g_shlog = log;                              /* SHAREDFLUSH T1: the LOGREG shared-state line has no sdev at the view cache */
    s->tabcap = AGX_D11_PSO_TABLE0;
    s->tab = (pso_ent *)calloc(s->tabcap, sizeof *s->tab);
    if (!s->tab) {
        free(s);
        return NULL;
    }
    for (k = 0; k < AGX_D11_OK_COUNT; k++)
        s->pool[k].next = 1;
    s->next_pso = 1;
    s->next_cpso = CPSO_BASE;
    return s;
}

void agx_d11_sdev_destroy(agx_d11_sdev *s)
{
    uint32_t k;

    if (!s)
        return;
    if (s->ctr_pool && s->d11)
        agx_d11_dev_retire(s->d11, s->ctr_pool);
    for (k = 0; k < AGX_D11_OK_COUNT; k++)
        free(s->pool[k].freel);
    free(s->tab);
    free(s);
}

int agx_d11_ctr_alloc(agx_d11_sdev *s, uint32_t *cell1)
{
    uint32_t i;

    if (!s || !cell1)
        return -1;
    if (!s->ctr_pool && (agx_d11_sub_alloc(s->d11, 16u * AGX_D11_NCTR, &s->ctr_pool) != 0 || !s->ctr_pool)) {
        s->ctr_pool = NULL;
        slog(s, "d3d11 UAV counter: the counter pool (4 KiB) could not be allocated");
        return -1;
    }
    for (i = 0; i < AGX_D11_NCTR; i++)
        if (!(s->ctr_used[i / 32u] & (1u << (i % 32u)))) {
            s->ctr_used[i / 32u] |= 1u << (i % 32u);
            *cell1 = i + 1u;
            return 0;
        }
    slog(s, "d3d11 UAV counter: %u counter views are live, the next one is refused (E_OUTOFMEMORY)", (unsigned)AGX_D11_NCTR);
    return -1;
}

void agx_d11_ctr_free(agx_d11_sdev *s, uint32_t cell1)
{
    if (s && cell1 && cell1 <= AGX_D11_NCTR)
        s->ctr_used[(cell1 - 1u) / 32u] &= ~(1u << ((cell1 - 1u) % 32u));
}

uint64_t agx_d11_ctr_va(const agx_d11_sdev *s, uint32_t cell1)
{
    return s && s->ctr_pool && cell1 && cell1 <= AGX_D11_NCTR ? s->ctr_pool->va + 16u * (cell1 - 1u) : 0;
}

agx_d11_ident *agx_d11_ctr_ident(const agx_d11_sdev *s) { return s ? s->ctr_pool : NULL; }

void agx_d11_set_uav_counts(agx_d11_ctx *ctx, uint32_t n, agx_d11_view *const *views, const uint32_t *counts)
{
    uint32_t i;

    if (!ctx || !ctx->sdev || !counts)
        return;
    for (i = 0; i < n; i++) {
        uint64_t va;

        if (!views[i] || counts[i] == AGX_D11_CTR_KEEP || !(va = agx_d11_ctr_va(ctx->sdev, views[i]->d.ctr_cell)))
            continue;
        agx_d11_write_imm(ctx, ctx->sdev->ctr_pool, va, counts[i]);
    }
}

int agx_d11_copy_structure_count(agx_d11_ctx *ctx, agx_d11_ident *dst, uint32_t dst_off, const agx_d11_view *uav)
{
    agx_d11_copy_desc d;
    uint64_t va;

    if (!ctx || !ctx->sdev || !dst || !uav)
        return -1;
    va = agx_d11_ctr_va(ctx->sdev, uav->d.ctr_cell);
    if (!va) {
        uint32_t zero = 0;

        slog(ctx->sdev, "d3d11 CopyStructureCount: the view has no counter: 0 is written");
        agx_d11_write_imm(ctx, dst, dst->va + dst_off, zero);
        return 0;
    }
    memset(&d, 0, sizeof d);
    d.is_buffer = 1;
    d.src_off = va - ctx->sdev->ctr_pool->va;
    d.dst_off = dst_off;
    d.bytes = 4;
    return agx_d11_copy(ctx, dst, ctx->sdev->ctr_pool, &d);
}

void agx_d11_sdev_stats(const agx_d11_sdev *s, agx_d11_sstats *out)
{
    memset(out, 0, sizeof *out);
    if (!s)
        return;
    *out = s->st;
    out->pso_entries = 0;                                      /* live entries (tombstones are not counted) */
    for (uint32_t i = 0; i < s->tabcap; i++)
        out->pso_entries += s->tab[i].used == 1;
    out->deferred_pending = s->pending;
}

static uint32_t sid_alloc(agx_d11_sdev *s, uint32_t kind)
{
    sid_pool *p = &s->pool[kind];

    if (p->nfree)
        return p->freel[--p->nfree];
    if (p->next > 0xffffu)
        return 0;
    return p->next++;
}

static void sid_free(agx_d11_sdev *s, uint32_t kind, uint32_t sid)
{
    sid_pool *p = &s->pool[kind];

    if (!sid)
        return;
    if (p->nfree == p->capfree) {
        uint32_t nc = p->capfree ? p->capfree * 2u : 64u;
        uint16_t *n = (uint16_t *)realloc(p->freel, nc * sizeof *n);

        if (!n)
            return;                        /* the id is lost, never reused: safe */
        p->freel = n;
        p->capfree = nc;
        s->st.allocs++;
    }
    p->freel[p->nfree++] = (uint16_t)sid;
}

/* ---------------- state objects ---------------- */

static int obj_begin(agx_d11_sdev *s, agx_d11_sobj *o, uint32_t kind)
{
    uint32_t sid = sid_alloc(s, kind);

    memset(o, 0, sizeof *o);
    if (!sid) {
        slog(s, "d3d11 state: out of small ids for object kind %u", (unsigned)kind);
        return -1;
    }
    o->h.sid = (uint16_t)sid;
    o->magic = AGX_D11_OBJ_MAGIC;
    o->kind = kind;
    s->st.objs_live++;
    return 0;
}

int agx_d11_blend_create(agx_d11_sdev *s, const agx_d11_blend_desc *d, agx_d11_sobj *o)
{
    uint32_t i;

    if (!s || !d || !o || obj_begin(s, o, AGX_D11_OK_BLEND))
        return -1;
    agx_front_default_state(&o->u.ps);
    o->u.ps.have_blend = 1;
    o->u.ps.alpha_to_coverage = d->alpha_to_coverage;
    o->u.ps.independent_blend = d->independent;
    for (i = 0; i < AGX_SCENE_MAX_RT; i++)
        o->u.ps.blend[i] = d->rt[i];
    return 0;
}

int agx_d11_dss_create(agx_d11_sdev *s, const agx_d11_dss_desc *d, agx_d11_sobj *o)
{
    if (!s || !d || !o || obj_begin(s, o, AGX_D11_OK_DSS))
        return -1;
    agx_front_default_state(&o->u.ps);
    o->u.ps.have_depth = 1;
    o->u.ps.depth_enable = d->depth_enable;
    o->u.ps.depth_write = d->depth_write;
    o->u.ps.depth_func = d->depth_func;
    o->u.ps.stencil_enable = d->stencil_enable;
    o->u.ps.stencil_read_mask = d->stencil_read_mask;
    o->u.ps.stencil_write_mask = d->stencil_write_mask;
    o->u.ps.stencil_front = d->front;
    o->u.ps.stencil_back = d->back;
    return 0;
}

int agx_d11_rs_create(agx_d11_sdev *s, const agx_d11_rs_desc *d, agx_d11_sobj *o)
{
    if (!s || !d || !o || obj_begin(s, o, AGX_D11_OK_RS))
        return -1;
    agx_front_default_state(&o->u.ps);
    o->u.ps.have_raster = 1;
    o->u.ps.fill_mode = d->fill_mode;
    o->u.ps.cull_mode = d->cull_mode;
    o->u.ps.front_ccw = d->front_ccw;
    o->u.ps.depth_bias = d->depth_bias;
    o->u.ps.depth_bias_clamp = d->depth_bias_clamp;
    o->u.ps.slope_scaled_depth_bias = d->slope_scaled_depth_bias;
    o->u.ps.depth_clip_enable = d->depth_clip_enable;
    o->u.ps.scissor_enable = d->scissor_enable;
    o->u.ps.multisample_enable = d->multisample_enable;
    return 0;
}

int agx_d11_sampler_create(agx_d11_sdev *s, const agx_sampler_desc *d, agx_d11_sobj *o)
{
    if (!s || !d || !o || obj_begin(s, o, AGX_D11_OK_SAMPLER))
        return -1;
    o->u.smp = *d;
    return 0;
}

int agx_d11_il_create(agx_d11_sdev *s, const agx_front_elem *el, uint32_t n, agx_d11_sobj *o)
{
    uint32_t i, next[AGX_SCENE_MAX_VB];

    if (!s || !o || (n && !el) || n > AGX_D11_IL_MAX)
        return -1;
    if (obj_begin(s, o, AGX_D11_OK_IL))
        return -1;
    memset(next, 0, sizeof next);
    for (i = 0; i < n; i++) {
        uint32_t ncomp = 0, bytes = 0, slot = el[i].slot;

        o->u.il.el[i] = el[i];
        if (slot >= AGX_SCENE_MAX_VB)
            slot = 0;
        if (agx_rtc_vfmt(el[i].format, &ncomp, &bytes) != 0)
            bytes = agx_front_format_bytes(el[i].format);
        if (el[i].offset == AGX_D11_APPEND_ALIGNED)
            o->u.il.el[i].offset = next[slot];
        next[slot] = o->u.il.el[i].offset + bytes;
    }
    o->u.il.n = n;
    return 0;
}

/* WDK check (first compile, 144): D3D11_1DDIARG_SIGNATURE_ENTRY is ALSO 20 bytes (Mask BYTE + 3 pad, then the two enums); ENTRY2 only names the padding byte Stream.  The 12-byte layout below is
 * a synthetic one kept for the host test; the glue always passes 20. */
int agx_d11_sig_convert(const void *entries, uint32_t n, uint32_t entry_bytes, agx_dxbc_sig_entry *out, uint32_t cap)
{
    uint32_t i;
    const uint8_t *p = (const uint8_t *)entries;

    if (n > cap || (n && (!entries || !out)) || (entry_bytes != 12u && entry_bytes != 20u))
        return -1;
    for (i = 0; i < n; i++) {
        const uint8_t *e = p + (size_t)i * entry_bytes;
        agx_dxbc_sig_entry *d = &out[i];

        memset(d, 0, sizeof *d);
        memcpy(&d->system_value, e, 4);
        memcpy(&d->reg, e + 4, 4);
        d->mask = e[8];
        if (entry_bytes == 20u) {              /* ENTRY2 is the D3D12 entry byte for byte */
            d->stream = e[9];
            memcpy(&d->component_type, e + 12, 4);
            memcpy(&d->min_precision, e + 16, 4);
        }
    }
    return (int)n;
}

int agx_d11_shader_create(agx_d11_sdev *s, uint32_t kind, const void *bytes, const agx_dxbc_sigs *sigs, agx_d11_sobj *o)
{
    int rc;

    if (!s || !o || !bytes || (kind != AGX_D11_OK_VS && kind != AGX_D11_OK_PS && kind != AGX_D11_OK_CS))
        return AGX_FRONT_E_ARG;
    if (obj_begin(s, o, kind))
        return AGX_FRONT_E_NOMEM;
    o->u.sh.out_pos = 0xffu;
    if (kind == AGX_D11_OK_VS && sigs) {          /* GG6FIX: a stream-output object without code captures these registers */
        uint32_t i;

        for (i = 0; i < sigs->nout && sigs->out; i++) {
            if (sigs->out[i].reg < 32u && sigs->out[i].reg + 1u > o->u.sh.out_nreg)
                o->u.sh.out_nreg = sigs->out[i].reg + 1u;
            if (sigs->out[i].system_value == 1u)  /* D3D10_SB_NAME_POSITION */
                o->u.sh.out_pos = sigs->out[i].reg;
        }
    }
    if (kind == AGX_D11_OK_CS)
        rc = agx_front_cshader_create(s->front, bytes, 0, &o->u.sh.fs);
    else
        rc = agx_front_shader_create_sig(s->front, kind == AGX_D11_OK_VS ? AGX_STAGE_VERTEX : AGX_STAGE_PIXEL, bytes, 0, sigs, &o->u.sh.fs);
    if (rc != AGX_FRONT_OK) {
        sid_free(s, kind, o->h.sid);
        s->st.objs_live--;
        memset(o, 0, sizeof *o);
        return rc;
    }
    return 0;
}

int agx_d11_shader_adopt(agx_d11_sdev *s, uint32_t kind, const agx_front_shader *fs, agx_d11_sobj *o)
{
    if (!s || !fs || !o || (kind != AGX_D11_OK_VS && kind != AGX_D11_OK_PS && kind != AGX_D11_OK_CS))
        return AGX_FRONT_E_ARG;
    if (obj_begin(s, o, kind))
        return AGX_FRONT_E_NOMEM;
    o->u.sh.fs = *fs;
    return 0;
}

/* CRASH193: dxilconv's ConvertInDriver looks a hull shader's tess factors up in the patch-constant signature; without one (the runtime gave none, or it was not passed on) the lookup dereferences NULL
 * (c0000005 at CreateHullShader, P193 clear_state / device_context_state / quad_tessellation / clip_distance).  A hull shader without a patch-constant signature is not converted: the draw skips by name ("not converted") */
int agx_d11_stage_convertible(uint32_t kind, const agx_dxbc_sigs *sigs)
{
    return !(kind == AGX_D11_OK_HS && (!sigs || !sigs->pc || !sigs->npc));
}

int agx_d11_stage_create(agx_d11_sdev *s, uint32_t kind, const void *bytes, uint32_t nbytes, const agx_dxbc_sigs *sigs, const agx_d11_so_decl *so, agx_d11_sobj *o)
{
    agx_d11_stage *st;

    if (!s || !o || (kind != AGX_D11_OK_GS && kind != AGX_D11_OK_HS && kind != AGX_D11_OK_DS) || (!bytes && !so))
        return AGX_FRONT_E_ARG;
    st = (agx_d11_stage *)calloc(1, sizeof *st);
    if (!st)
        return AGX_FRONT_E_NOMEM;
    if (bytes && nbytes) {
        st->dxbc = malloc(nbytes);
        if (!st->dxbc) {
            free(st);
            return AGX_FRONT_E_NOMEM;
        }
        memcpy(st->dxbc, bytes, nbytes);
        st->dxbc_bytes = nbytes;
        st->code_vs = nbytes >= 8u && ((((const uint32_t *)bytes)[0] >> 16) & 0xffffu) == 1u;
    }
    if (sigs) {
        st->nin = sigs->nin < 32u ? sigs->nin : 32u;
        st->nout = sigs->nout < 32u ? sigs->nout : 32u;
        if (st->nin)
            memcpy(st->in, sigs->in, st->nin * sizeof st->in[0]);
        if (st->nout)
            memcpy(st->out, sigs->out, st->nout * sizeof st->out[0]);
    }
    if (so) {
        st->has_so = 1;
        st->so = *so;
    }
    if (kind == AGX_D11_OK_GS && st->dxbc && !st->code_vs && !st->nout) {   /* GG6FIX: CreateGeometryShaderWithStreamOutput comes without an output signature */
        int no = agx_dxbc_gs_out_sig((const uint32_t *)st->dxbc, st->dxbc_bytes / 4u, st->out, 32u);

        st->nout = no > 0 ? (uint32_t)no : 0u;
    }
    if (kind == AGX_D11_OK_GS && st->dxbc && !st->code_vs && s->front) {
        agx_dxbc_sigs gsig;

        memset(&gsig, 0, sizeof gsig);
        if (sigs)
            gsig = *sigs;
        gsig.out = st->out;                       /* the runtime's, or the one read from the declarations above (dxilconv needs it) */
        gsig.nout = st->nout;
        if (agx_front_gshader_create(s->front, bytes, nbytes, &gsig, &st->gfs) != AGX_FRONT_OK)     /* GG6G2: the draw then skips with "not converted" */
            memset(&st->gfs, 0, sizeof st->gfs);
    }
    if ((kind == AGX_D11_OK_HS || kind == AGX_D11_OK_DS) && st->dxbc && s->front && agx_d11_stage_convertible(kind, sigs)) {   /* GG6T: the HS / DS code for the compiler (the GS path) */
        if (agx_front_gshader_create(s->front, bytes, nbytes, sigs, &st->gfs) != AGX_FRONT_OK)
            memset(&st->gfs, 0, sizeof st->gfs);
    }
    if (obj_begin(s, o, kind)) {
        agx_front_shader_free(&st->gfs);
        free(st->dxbc);
        free(st);
        return AGX_FRONT_E_NOMEM;
    }
    o->u.stage = st;
    return 0;
}

/* ---- the PSO-key cache ---- */

static uint32_t key_hash(const pso_key *k)
{
    const uint8_t *b = (const uint8_t *)k;
    uint32_t h = 2166136261u, i;

    for (i = 0; i < sizeof *k; i++)
        h = (h ^ b[i]) * 16777619u;
    return h;
}

static void tab_insert(pso_ent *tab, uint32_t cap, const pso_key *k, uint32_t id)
{
    uint32_t i = key_hash(k) & (cap - 1u);

    while (tab[i].used)
        i = (i + 1u) & (cap - 1u);
    tab[i].key = *k;
    tab[i].pso_id = id;
    tab[i].used = 1;
}

static pso_ent *tab_find(agx_d11_sdev *s, const pso_key *k)
{
    uint32_t i = key_hash(k) & (s->tabcap - 1u);

    while (s->tab[i].used) {
        if (memcmp(&s->tab[i].key, k, sizeof *k) == 0)
            return &s->tab[i];
        i = (i + 1u) & (s->tabcap - 1u);
    }
    return NULL;
}

static int tab_add(agx_d11_sdev *s, const pso_key *k, uint32_t id)
{
    if ((s->tabused + 1u) * 10u > s->tabcap * 7u) {            /* grow at 70 % */
        uint32_t nc = s->tabcap * 2u, i;
        pso_ent *nt = (pso_ent *)calloc(nc, sizeof *nt);

        if (!nt)
            return -1;
        s->st.allocs++;
        s->tabused = 0;                                         /* tombstones do not survive the rebuild */
        for (i = 0; i < s->tabcap; i++)
            if (s->tab[i].used == 1) {
                tab_insert(nt, nc, &s->tab[i].key, s->tab[i].pso_id);
                s->tabused++;
            }
        free(s->tab);
        s->tab = nt;
        s->tabcap = nc;
    }
    tab_insert(s->tab, s->tabcap, k, id);
    s->tabused++;
    return 0;
}

/* removes every entry whose key names (kind, sid): in place, no allocation (the entry becomes a tombstone, so no stale key can match a recycled sid).  The core ids of the removed entries
 * (nonzero) are returned malloc'ed; when that allocation fails they are destroyed right here and *ids stays NULL (the list is refused if it still draws with them), never leaked. */
static void tab_remove(agx_d11_sdev *s, uint32_t kind, uint32_t sid, uint32_t **ids, uint32_t *nids)
{
    uint32_t i, n = 0;
    uint32_t *out = NULL;

    *ids = NULL;
    *nids = 0;
    if (kind == AGX_D11_OK_SAMPLER || kind == AGX_D11_OK_CS || !sid)
        return;
    for (int pass = 0; pass < 2; pass++) {                    /* pass 0 counts, pass 1 removes */
        uint32_t k = 0;

        for (i = 0; i < s->tabcap; i++) {
            uint32_t f = 0;

            if (s->tab[i].used != 1)
                continue;
            switch (kind) {
            case AGX_D11_OK_VS: f = s->tab[i].key.vs; break;
            case AGX_D11_OK_PS: f = s->tab[i].key.ps; break;
            case AGX_D11_OK_IL: f = s->tab[i].key.il; break;
            case AGX_D11_OK_BLEND: f = s->tab[i].key.bs; break;
            case AGX_D11_OK_RS: f = s->tab[i].key.rs; break;
            case AGX_D11_OK_DSS: f = s->tab[i].key.dss; break;
            default: break;
            }
            if (f != sid)
                continue;
            if (pass == 0) {
                n++;
                continue;
            }
            if (s->tab[i].pso_id) {
                if (out)
                    out[k++] = s->tab[i].pso_id;
                else
                    agx_front_pso_destroy(s->front, s->tab[i].pso_id);
            }
            memset(&s->tab[i].key, 0xff, sizeof s->tab[i].key);
            s->tab[i].pso_id = 0;
            s->tab[i].used = 2;
        }
        if (pass == 0) {
            if (!n)
                return;
            out = (uint32_t *)calloc(n, sizeof *out);
            if (out)
                s->st.allocs++;
        } else {
            *ids = out;
            *nids = out ? k : 0;
        }
    }
}

/* ---- deferred destroys (N2.4) ---- */

static void defer_run(agx_d11_sdev *s, agx_d11_defer *d)
{
    uint32_t i;

    for (i = 0; i < d->npsos; i++)
        agx_front_pso_destroy(s->front, d->psos[i]);
    if (d->cpso)
        agx_front_cpso_destroy(s->front, d->cpso);
    if (d->cv) {
        uint32_t q;

        for (q = 0; q < d->cv->n; q++)
            agx_front_cpso_destroy(s->front, d->cv->id[q]);
        free(d->cv);
        d->cv = NULL;
    }
    if (d->has_fs)
        agx_front_shader_free(&d->fs);
    sid_free(s, d->kind, d->sid);
    free(d->psos);
    free(d);
    s->pending--;
}

static void defer_run_stack(agx_d11_sdev *s, agx_d11_defer *d)       /* d lives on the caller's stack: same as defer_run without the free of d */
{
    uint32_t i;

    for (i = 0; i < d->npsos; i++)
        agx_front_pso_destroy(s->front, d->psos[i]);
    if (d->cpso)
        agx_front_cpso_destroy(s->front, d->cpso);
    if (d->cv) {
        uint32_t q;

        for (q = 0; q < d->cv->n; q++)
            agx_front_cpso_destroy(s->front, d->cv->id[q]);
        free(d->cv);
        d->cv = NULL;
    }
    if (d->has_fs)
        agx_front_shader_free(&d->fs);
    sid_free(s, d->kind, d->sid);
    free(d->psos);
    s->pending--;
}

void agx_d11_run_after_flush(agx_d11_ctx *c)
{
    uint32_t i;
    agx_d11_sdev *s = c ? c->sdev : NULL;

    if (!s)
        return;
    for (i = 0; i < c->nafter_flush; i++)
        defer_run(s, (agx_d11_defer *)c->after_flush[i]);
    c->nafter_flush = 0;
}

int agx_d11_obj_destroy(agx_d11_ctx *c, agx_d11_sobj *o)
{
    agx_d11_sdev *s = c ? c->sdev : NULL;
    agx_d11_defer *d;
    int degraded = 0;

    if (!s || !o || o->magic != AGX_D11_OBJ_MAGIC)
        return 0;
    if (o->kind == AGX_D11_OK_GS || o->kind == AGX_D11_OK_HS || o->kind == AGX_D11_OK_DS) {     /* GG6F: CPU only (the DXBC copy), no list references it */
        if (o->u.stage) {
            free(o->u.stage->dxbc);
            agx_front_shader_free(&o->u.stage->gfs);
        }
        free(o->u.stage);
        sid_free(s, o->kind, o->h.sid);
        s->st.objs_live--;
        memset(o, 0, sizeof *o);
        return 0;
    }
    d = (agx_d11_defer *)calloc(1, sizeof *d);
    if (!d) {                                          /* no memory for the deferral: destroy at once and say so (the caller reports a device error); nothing is left behind */
        agx_d11_defer dd;

        memset(&dd, 0, sizeof dd);
        d = &dd;
        degraded = 1;
        dd.kind = o->kind;
        dd.sid = o->h.sid;
        if (o->kind == AGX_D11_OK_VS || o->kind == AGX_D11_OK_PS || o->kind == AGX_D11_OK_CS) {
            dd.fs = o->u.sh.fs;
            dd.has_fs = 1;
            memset(&o->u.sh.fs, 0, sizeof o->u.sh.fs);
            if (o->kind == AGX_D11_OK_CS && o->u.sh.cpso_state == 1)
                dd.cpso = o->u.sh.cpso;
            if (o->kind == AGX_D11_OK_CS) {
                dd.cv = o->u.sh.cv;
                o->u.sh.cv = NULL;
            }
        }
        tab_remove(s, o->kind, o->h.sid, &dd.psos, &dd.npsos);
        s->cur_valid = 0;
        o->magic = 0;
        s->st.objs_live--;
        s->pending++;
        defer_run_stack(s, &dd);
        return -1;
    }
    s->st.allocs++;
    d->kind = o->kind;
    d->sid = o->h.sid;
    if (o->kind == AGX_D11_OK_VS || o->kind == AGX_D11_OK_PS || o->kind == AGX_D11_OK_CS) {
        d->fs = o->u.sh.fs;
        d->has_fs = 1;
        memset(&o->u.sh.fs, 0, sizeof o->u.sh.fs);
        if (o->kind == AGX_D11_OK_CS && o->u.sh.cpso_state == 1)
            d->cpso = o->u.sh.cpso;
        if (o->kind == AGX_D11_OK_CS) {
            d->cv = o->u.sh.cv;
            o->u.sh.cv = NULL;
        }
    }
    tab_remove(s, o->kind, o->h.sid, &d->psos, &d->npsos);
    s->cur_valid = 0;
    o->magic = 0;
    s->st.objs_live--;
    s->pending++;
    (void)degraded;
    if (c->ops_since_flush == 0) {                     /* the open list holds nothing: no op can reference the core objects */
        defer_run(s, d);
        return 0;
    }
    if (c->nafter_flush == c->capafter_flush) {
        uint32_t nc = c->capafter_flush ? c->capafter_flush * 2u : 64u;
        void **n = (void **)realloc(c->after_flush, nc * sizeof *n);

        if (!n) {
            defer_run(s, d);                           /* cannot defer: destroy now (the list is refused if it still draws with it) */
            return -1;
        }
        c->after_flush = n;
        c->capafter_flush = nc;
        s->st.allocs++;
    }
    c->after_flush[c->nafter_flush++] = d;
    return 0;
}

/* ---------------- views ---------------- */

void agx_d11_view_init(agx_d11_view *v, agx_d11_res *res, const agx_d11_view_desc *d)
{
    memset(v, 0, sizeof *v);
    v->magic = AGX_D11_VIEW_MAGIC;
    v->d = *d;
    v->res = res;
    agx_d11_res_opened_format(res, d->format);      /* round 22: an opened A8 surface decodes as R8 (the shared storage format) */
}

agx_d11_ident *agx_d11_view_ident(const agx_d11_view *v)
{
    return (v && v->res) ? v->res->cur : NULL;
}

static uint32_t view_dxgi(const agx_d11_view *v)
{
    return v->d.format ? v->d.format : (v->res ? v->res->dxgi_format : 0);
}

/* GG2C3 (AGX_GG_TEXGPU): the finished TexStateRead of an SRV over a GPU-tiled texture.  The view's format (a typed view of a typeless resource: C.4) must be of the resource's family; the shader component mapping
 * (Shader4ComponentMapping: 3 bits per channel, 0..3 = R G B A, 4 = zero, 5 = one, bit 12 set) is composed with the format's own swizzle.  0 = ok, -1 = no descriptor (the draw samples zeros, logged by the caller) */
static int tiled_srv_desc(const agx_d11_view *v, const agx_d11_ident *id, uint8_t out[32])
{
    const agx_d11_res *res = v->res;
    const uint32_t dxgi = view_dxgi(v);
    const agx_fmt *vf = agx_fmt_get(dxgi), *rf = agx_fmt_get(res->dxgi_format);
    const agx_fmt_hw *hw = agx_fmt_hw_get(dxgi);
    const agx_layout *L = &id->lay;
    agx_texview tv;
    uint32_t dim = v->d.vdim ? v->d.vdim : res->dim, first = v->d.mip, levels = v->d.nmips, i;
    uint64_t base = id->va;

    if (!vf || !rf || !hw || vf->family != rf->family || vf->bytes != rf->bytes || first >= L->levels)
        return -1;
    if (levels == 0 || levels > L->levels - first)
        levels = L->levels - first;                            /* -1 (all levels) and a count past the chain */
    memset(&tv, 0, sizeof tv);
    tv.fmt = vf;
    if (dxgi == 22u || dxgi == 47u) {   /* DSCOPYSRV: the packed depth-stencil texel the copy writes (agx_front run_copy_rows) is read by its colour twin: R32G32_UINT (.g = the stencil dword) / R8G8B8A8_UINT with .g = the top byte */
        const agx_fmt *tw = agx_fmt_get(dxgi == 22u ? 17u : 30u);

        if (!tw || !agx_fmt_hw_get(tw->dxgi))
            return -1;
        tv.fmt = tw;
        hw = agx_fmt_hw_get(tw->dxgi);
    }
    tv.dim = dim;
    tv.samples = 1;
    tv.res_w = res->width;
    tv.res_h = dim == AGX_D11_DIM_TEX1D || res->dim == AGX_D11_DIM_TEX1D ? 1u : res->height;
    tv.res_d = res->depth ? res->depth : 1u;
    tv.first_level = first;
    tv.levels = levels;
    tv.srgb = -1;
    if (dim == AGX_D11_DIM_CUBE) {
        tv.array = v->d.is_array;
        tv.first_layer = v->d.first_slice;
        tv.layers = v->d.nslices ? v->d.nslices : 6u;
    } else if (v->d.is_array && (dim == AGX_D11_DIM_TEX1D || dim == AGX_D11_DIM_TEX2D)) {
        tv.array = 1;
        tv.first_layer = v->d.first_slice;
        tv.layers = v->d.nslices ? v->d.nslices : 1u;
    } else if (dim == AGX_D11_DIM_TEX1D || dim == AGX_D11_DIM_TEX2D) {
        base += (uint64_t)v->d.first_slice * L->layer_stride;   /* one slice of an array resource seen as a plain texture: the slice offset folds into the base */
    }
    if (v->d.swizzle && v->d.swizzle != SWZ_IDENTITY) {
        for (i = 0; i < 4; i++) {
            const uint32_t sel = (v->d.swizzle >> (3u * i)) & 7u;

            if (sel > 5u)
                return -1;
            tv.swz[i] = sel <= 3u ? hw->swz[sel] : sel == 4u ? (uint8_t)AGX_SWZ_ZERO : (uint8_t)AGX_SWZ_ONE;
        }
        tv.swz_set = 1;
    }
    if (dxgi == 47u && !tv.swz_set) {
        tv.swz[0] = AGX_SWZ_ZERO; tv.swz[1] = AGX_SWZ_A; tv.swz[2] = AGX_SWZ_ZERO; tv.swz[3] = AGX_SWZ_ONE;
        tv.swz_set = 1;
    }
    if (tv.dim == AGX_D11_DIM_TEX1D)
        tv.dim = AGX_D11_DIM_TEX2D;                    /* SAMPDEC probe E2: a 1-D view is a 2-D state of height 1 (Mesa agx: VK 1D / 1D_ARRAY views are AGX_TEXTURE_DIMENSION_2D / _2D_ARRAY) */
    /* SAMPDEC (AGX_GG_ARRPAGES): ail's page_aligned_layers (levels != 1 and a chain over one 16 KiB page: the layer stride is the chain rounded up to the page) is the descriptor's w3 bit 30 (Mesa:
     * cfg.page_aligned_layers = layout->page_aligned_layers).  Without it the hardware computes its own stride (w202 test_cube_maps: a 64 x 64 R32F cube with 2 / 3 levels reads face f at about f * 0x5800, we wrote f * 0x8000) */
    if (L->layers > 1 && L->levels > 1 && L->level_off[L->levels] > 0x4000u && L->layer_stride % 0x4000u == 0)
        tv.array_pages = 1;
    return agx_texdesc_read(L, base, 0, &tv, out);
}

/* MSAAFIX4 (AGX_GG_MSAAFIX3): an SRV of a multisample texture (Texture2DMS, one slice) reads the private surface with the fields gen1's multisample write state (put_attach_tail_ms `sms`) stores it
 * with: Tex2DMS, the sample code, the logical size, base = the allocation, tag = base + agx_gen1_ms_size().data.  GetDimensions / GetSampleCount (agx3c texture_samples: words 0 and 1) read it;
 * a Load by sample through it is UNPROVEN on hardware.  0 = built, -1 = no state (the view stays unusable) */
static int msaa_srv_desc(const agx_d11_view *v, const agx_d11_ident *id, uint8_t out[32])
{
    const agx_d11_res *res = v->res;
    const uint32_t dxgi = view_dxgi(v);
    const agx_fmt *vf = agx_fmt_get(dxgi), *rf = agx_fmt_get(res->dxgi_format);
    const agx_gen1_rtfmt *gf = agx_gen1_rt_format(res->dxgi_format);
    agx_gen1_rtsize ms;
    agx_layout L;
    agx_texview tv;

    if (!(agx_gg_bits() & AGX_GG_MSAA) || !vf || !rf || !gf || vf->family != rf->family || vf->bytes != rf->bytes || v->d.is_buffer || v->d.is_array || v->d.first_slice ||
        agx_gen1_ms_size(gf, res->width, res->height, id->msaa, &ms) != 0)
        return -1;
    memset(&L, 0, sizeof L);
    L.levels = L.layers = 1;                           /* one level, one slice: the checks of agx_texdesc_read (no layer stride is read) */
    memset(&tv, 0, sizeof tv);
    tv.fmt = vf;
    tv.dim = AGX_D11_DIM_TEX2D;
    tv.samples = id->msaa;
    tv.res_w = res->width;
    tv.res_h = res->height;
    tv.res_d = 1;
    tv.levels = 1;
    tv.srgb = -1;
    return agx_texdesc_read(&L, id->va, id->va + ms.data, &tv, out);
}

/* DEPTHSRV.md 1: the SRV formats of a depth allocation, the plane each one reads and that plane's colour twin (same bytes per texel, same texture code in Apple's TextureFormatTable: D32 0x188 = R32F,
 * D16 0x102 = R16_UNORM; the stencil plane is R8_UINT 0x040 with the stencil in .g, as D3D's X24_TYPELESS_G8_UINT / X32_TYPELESS_G8X24_UINT).  D24 is stored as D32F (GG2SPEC C.4), so
 * R24_UNORM_X8_TYPELESS reads the f32 depth */
static const struct { uint32_t view, twin; uint8_t cls, stencil; } depth_views[] = {
    { 41u /* R32_FLOAT */, 41u, 1, 0 },
    { 46u /* R24_UNORM_X8_TYPELESS */, 41u, 2, 0 },
    { 21u /* R32_FLOAT_X8X24_TYPELESS */, 41u, 2, 0 },
    { 47u /* X24_TYPELESS_G8_UINT */, 62u /* R8_UINT */, 2, 1 },
    { 22u /* X32_TYPELESS_G8X24_UINT */, 62u, 2, 1 },
    { 56u /* R16_UNORM */, 56u, 3, 0 },
};

const char *agx_d11_depth_srv_desc(uint32_t res_dxgi, uint32_t view_dxgi, uint32_t w, uint32_t h, uint32_t mips, uint32_t layers, uint32_t first_mip, uint64_t va, uint8_t out[32])
{
    agx_d11_depth_srv_shape sh;

    memset(&sh, 0, sizeof sh);
    sh.mips = mips; sh.layers = layers; sh.first_mip = first_mip; sh.nmips = 1; sh.nslices = 1;
    return agx_d11_depth_srv_desc_ex(res_dxgi, view_dxgi, w, h, &sh, va, out);
}

/* G7IMPLA2 (G7DECA 4, DEPTHSRV.md; g7_dsrv_arrmip / _views, g4_dsrv_arr / _mip C): the read state of a depth plane of levels / layers.  The allocation is the zshape one (agx_zview_make: slice stride
 * 0x8000 and tag stride 0x180 per slice at 64x64 D32 x 4 levels, the tag plane behind all slices); a 2-D view of one slice takes the slice's data and tag offsets in its base / tag words, a whole-array view
 * the allocation base and the tag plane.  The level range is the w5 first / last level fields over the resource's level-0 size words, and w1 bit 28 (multi_level) is set on every view of a resource with
 * levels.  Captured: whole array 3 x 4 levels, slice 2 level 0, slice 2 level 1 of it (D32F 64x64); 4 layers x 1 level; 8 levels 128x128 (D32 only).  Everything else (stencil / D16 planes, a
 * sub-range array view, a cube / 3-D) keeps a reason */
/* the byte distance between slice 0 and slice 1 of the zshape allocation (agx_zview_make): 0 when the layout refuses */
static uint64_t shaped_slice_stride(int cls, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips)
{
    agx_zview a, b;

    if (agx_zview_make((uint32_t)cls, w, h, layers, mips, 0, 0, &a) != 0 || agx_zview_make((uint32_t)cls, w, h, layers, mips, 0, 1, &b) != 0)
        return 1;
    return b.depth_off - a.depth_off;
}

const char *agx_d11_depth_srv_desc_ex(uint32_t res_dxgi, uint32_t view_dxgi, uint32_t w, uint32_t h, const agx_d11_depth_srv_shape *sh, uint64_t va, uint8_t out[32])
{
    const uint32_t mips = sh->mips ? sh->mips : 1u, layers = sh->layers ? sh->layers : 1u;
    const int shaped = mips > 1 || layers > 1 || sh->first_mip != 0;
    const int cls = agx_gen1_zs_class(res_dxgi);
    agx_gen1_zls zl;
    agx_layout L;
    agx_texview tv;
    agx_zview zv;
    uint64_t base = va, tag;
    uint32_t n = sh->nmips, i;

    if (shaped && (!sh->zshape))
        return "a depth SRV of a texture with levels or layers (no captured state of a sampled depth chain / array: DEPTHSRV capture case D4)";
    for (i = 0; i < sizeof depth_views / sizeof depth_views[0]; i++)
        if (depth_views[i].view == view_dxgi && depth_views[i].cls == cls)
            break;
    if (!cls || i == sizeof depth_views / sizeof depth_views[0])
        return "the view format is not a depth or stencil plane view of the depth format";
    if (shaped && (cls != 1 || depth_views[i].stencil))
        return "a depth SRV of levels / layers other than the D32 depth plane (g7_dsrv_arrmip / _views capture D32F alone)";
    if (shaped && (w < 16 || h < 16))
        return "a depth SRV of levels / layers of a plane under 16 px a side";
    if (shaped && sh->array_view && (sh->first_slice != 0 || sh->nslices != layers))
        return "a depth SRV of a sub-range of an array (g7_dsrv_arrmip captures the whole array and one-slice 2-D views)";
    if (shaped && !sh->array_view && (sh->nslices != 1 || sh->first_slice >= layers))
        return "a 2-D depth SRV of several slices";
    if (shaped && (sh->first_mip >= mips || sh->first_mip + (n ? n : 1u) > mips))
        return "a depth SRV level range outside the resource";
    if ((w < 16 || h < 16) && ((cls != 1 && cls != 3)))
        return "a depth plane under 16 px a side (its ZLS store form is captured for D32 and D16 alone: g4_dsrv_small, g7_d16_copy)";
    if (agx_gen1_zls_size(res_dxgi, w, h, &zl) != 0)
        return "depth extent outside the generator's planes";
    if (shaped) {
        if (agx_zview_make((uint32_t)cls, w, h, layers, mips, 0, sh->array_view ? 0u : sh->first_slice, &zv) != 0)
            return "depth chain outside the layout";
        base = va + zv.depth_off;
        tag = va + zv.depth_tag_off;
    } else if (depth_views[i].stencil) {
        base = va + zl.stencil_off;
        tag = base + zl.stencil_data;
    } else if (w < 16 || h < 16)
        tag = 0;                                     /* G4A S1 (G4DEC 2, g4_dsrv_small C): the plane gen1 stores uncompressed (z_plain) is read with the uncompressed state: no tag, no compression bits */
    else
        tag = base + zl.depth_data;
    memset(&L, 0, sizeof L);
    L.levels = mips;
    L.layers = layers;
    memset(&tv, 0, sizeof tv);
    tv.fmt = agx_fmt_get(depth_views[i].twin);
    tv.dim = AGX_D11_DIM_TEX2D;
    tv.array = shaped && sh->array_view;
    tv.layers = tv.array ? layers : 1u;
    if (shaped && sh->array_view == 2u) {                        /* ZVALCUBE (g8_dcube_cmp C): the cube view of the depth allocation, 6 faces from the allocation base (state type cube, depth_m1 = cubes - 1) */
        tv.dim = AGX_D11_DIM_CUBE;
        tv.array = 0;
        tv.layers = layers;
    }
    tv.samples = 1;
    tv.res_w = w;
    tv.res_h = h;
    tv.res_d = 1;
    tv.first_level = shaped ? sh->first_mip : 0u;
    tv.levels = shaped ? (n ? n : 1u) : 1u;
    tv.res_multi = shaped && mips > 1;
    tv.array_pages = (tv.array || (shaped && sh->array_view == 2u)) && layers > 1 && shaped_slice_stride(cls, w, h, layers, mips) % 0x4000u == 0;
    tv.srgb = -1;
    if (depth_views[i].stencil) {
        tv.swz[0] = AGX_SWZ_ZERO; tv.swz[1] = AGX_SWZ_R; tv.swz[2] = AGX_SWZ_ZERO; tv.swz[3] = AGX_SWZ_ONE;
        tv.swz_set = 1;
    }
    if (agx_texdesc_read(&L, base, tag, &tv, out) != 0)
        return "no read state for the plane";
    return NULL;
}

/* DEPTHSRV: an SRV of a depth allocation (bit set, the resource of a depth class with a single-plane GPU allocation) */
static int depth_srv_view(const agx_d11_view *v)
{
    const agx_d11_ident *id = agx_d11_view_ident(v);

    return id && v->d.kind == AGX_D11_VK_SRV && !v->d.is_buffer && (v->res->bind & AGX_D11_BIND_DS) &&
           agx_gen1_zs_class(v->res->dxgi_format) && id->layout == AGX_LAYOUT_COMPRESSED && !id->msaa;
}

static const char *depth_srv_why(const agx_d11_view *v, uint8_t out[32])
{
    const agx_d11_res *r = v->res;
    const agx_d11_ident *id = r->cur;
    uint32_t mips = r->mips ? r->mips : 1u, layers = r->array ? r->array : 1u;
    agx_d11_depth_srv_shape sh;

    const int cube = v->d.vdim == AGX_D11_DIM_CUBE && r->dim == AGX_D11_DIM_CUBE && layers == 6u && id->zshape;   /* ZVALCUBE: the whole cube of a one-cube depth allocation */

    if (v->d.vdim && v->d.vdim != AGX_D11_DIM_TEX2D && !cube)
        return "a depth SRV that is not a 2-D view";
    memset(&sh, 0, sizeof sh);
    sh.mips = mips; sh.layers = layers; sh.first_mip = v->d.mip;
    sh.nmips = v->d.nmips == 0 || v->d.nmips > mips - (v->d.mip < mips ? v->d.mip : mips) ? (mips > v->d.mip ? mips - v->d.mip : 1u) : v->d.nmips;   /* -1 (all levels) and a count past the chain */
    sh.first_slice = v->d.first_slice;
    sh.nslices = v->d.nslices == 0 || v->d.first_slice >= layers ? 1u : (v->d.nslices > layers - v->d.first_slice ? layers - v->d.first_slice : v->d.nslices);
    sh.array_view = v->d.is_array;
    sh.zshape = id->zshape;
    if (cube) {
        sh.array_view = 2; sh.first_slice = 0; sh.nslices = layers;
    }
    return agx_d11_depth_srv_desc_ex(r->dxgi_format, view_dxgi(v), r->width, r->height, &sh, id->va, out);
}

/* G4B R4 (AGX_GG_RTVIEW): the read state of an SRV over an RTVIEW allocation (agx_gen1_rtview_whole_read: Apple's sampled chain of g5_rtv_chain_srv, the whole-array state of the slice captures).
 * The view must read the resource's own format with the identity mapping and every layer (a one-slice view of an array, a cube and a typed view of another format have no captured state).  0 = ok */
static int rtview_srv_desc(const agx_d11_view *v, uint8_t out[32])
{
    const agx_d11_res *r = v->res;
    const agx_d11_ident *id = r->cur;
    const uint32_t mips = r->mips ? r->mips : 1u, layers = r->dim == AGX_D11_DIM_TEX3D ? (r->depth ? r->depth : 1u) : (r->array ? r->array : 1u);
    uint32_t first = v->d.mip, n = v->d.nmips, words[8], i;
    agx_rtview rv;

    if (r->dim == AGX_D11_DIM_CUBE || (v->d.vdim && v->d.vdim != r->dim) || view_dxgi(v) != r->dxgi_format || (v->d.swizzle && v->d.swizzle != SWZ_IDENTITY) || first >= mips)
        return -1;
    if (r->dim != AGX_D11_DIM_TEX3D && layers > 1 && (v->d.first_slice != 0 || v->d.nslices != layers))
        return -1;
    if (n == 0 || n > mips - first)
        n = mips - first;                              /* -1 (all levels) and a count past the chain */
    if (agx_rtview_make(r->dim, r->width, r->height, layers, mips, agx_fmt_get(r->dxgi_format), 0, 0, &rv) != 0 ||
        agx_gen1_rtview_whole_read(r->dxgi_format, &rv, first, first + n - 1u, id->va, words) != 0)
        return -1;
    for (i = 0; i < 8; i++)
        memcpy(out + 4 * i, &words[i], 4);
    return 0;
}

/* SHAREDFLUSH T1 (RE-ANSWER-RIBBON): LOGREG only, no behaviour.  The words the generator emits for the READ (SRV) or WRITE (RTV) state of a shared compressed target, and the tag offset, for the creator's and the opener's identity */
static void shared_state_log(const char *what, const agx_d11_ident *id, const agx_d11_res *res, uint32_t dxgi, uint32_t w, uint32_t h, int write)
{
    uint32_t wd[8], tagoff = 0;
    uint64_t tag = 0;

    if (!g_shlog || !(agx_gg_bits() & AGX_GG_LOGREG) || !res || !res->shared || id->layout != AGX_LAYOUT_COMPRESSED || id->linrt || id->msaa || id->rtview || id->tiled)
        return;
    if (agx_gen1_shared_state_words(dxgi, w, h, id->nocomp, id->va, write, wd, &tag, &tagoff) != 0) {
        g_shlog("d3d11 shared %s state: ident %u va 0x%llx opened %u: no generator form (fmt %u %ux%u)", what, (unsigned)id->id, (unsigned long long)id->va, (unsigned)res->opened, (unsigned)dxgi, (unsigned)w, (unsigned)h);
        return;
    }
    g_shlog("d3d11 shared %s state: ident %u opened %u fmt %u %ux%u nocomp %u base 0x%llx tag 0x%llx tagoff 0x%x words %08x %08x %08x %08x %08x %08x %08x %08x", what, (unsigned)id->id, (unsigned)res->opened,
            (unsigned)dxgi, (unsigned)w, (unsigned)h, (unsigned)id->nocomp, (unsigned long long)id->va, (unsigned long long)tag, (unsigned)tagoff, wd[0], wd[1], wd[2], wd[3], wd[4], wd[5], wd[6], wd[7]);
}

static void view_recache(agx_d11_view *v)
{
    agx_d11_ident *id = agx_d11_view_ident(v);

    v->cache_ok = 0;
    v->cached_id = 0;
    if (!id)
        return;
    v->cached_id = id->id;
    if (v->d.kind == AGX_D11_VK_RTV || v->d.kind == AGX_D11_VK_DSV) {
        agx_target *t = &v->tgt;
        const agx_gen1_rtfmt *rf;
        uint32_t dxgi = view_dxgi(v), slice_bytes = 0;

        memset(t, 0, sizeof *t);
        if (id->rtview && v->d.kind == AGX_D11_VK_RTV && !v->d.is_buffer) {
            /* GG3SPEC R.1: an RTV of one subresource of a render-target allocation of its own (agx_rtview_make): the target is the allocation, the view names the level / slice / face / 3-D slice */
            const agx_d11_res *r = v->res;
            const uint32_t layers = r->dim == AGX_D11_DIM_TEX3D ? (r->depth ? r->depth : 1u) : (r->array ? r->array : 1u) * (r->dim == AGX_D11_DIM_CUBE && (r->array % 6u) != 0 ? 6u : 1u);

            if (agx_rtview_make(r->dim, r->width, r->height, layers, r->mips ? r->mips : 1u, agx_fmt_get(r->dxgi_format), v->d.mip, v->d.first_slice, &t->rtv) != 0) {   /* RTVLAYER1: a layered view draws into its first slice (the pipeline writes no SV_RenderTargetArrayIndex) */
                memset(t, 0, sizeof *t);
                v->cache_ok = -1;                      /* a layered view (SV_RenderTargetArrayIndex is phase 4), or a level / slice outside the resource */
                return;
            }
            if (r->dim == AGX_D11_DIM_TEX2D && v->d.first_slice == 0 && (layers == 4u || layers == 8u) && (v->d.nslices == 0xffffffffu || v->d.nslices == layers))
                t->rtv.layered_n = layers;           /* LAYERED4 LAYERPASS: the view is the whole array (g8_layer_vs_rgba32f / g9_layer_vs_level1: 8 slices; g8_layer_vs_rgba8: 4) */
            rf = agx_gen1_rt_format(dxgi);
            t->gpu_va = id->va;
            t->size_bytes = id->size;
            t->width = t->rtv.w;
            t->height = t->rtv.h;
            t->pitch_bytes = rf ? t->rtv.w * rf->bpp : 0;   /* RTVGEN: a compressed target's pitch is its row bytes (the non-view form, id->pitch); 0 was refused by the KMD validator (E_TARGET, vstatus 16) */
            t->format = rf ? agx_gen1_rt_abi(rf) : AGX_FMT_RGBA8_UNORM;
            t->dxgi_format = dxgi;
            t->resource_id = id->id;
            t->layout = id->layout;
            v->cache_ok = rf ? 1 : -1;
            return;
        }
        if (id->l3d && v->d.kind == AGX_D11_VK_RTV) {
            v->cache_ok = -1;                          /* LAYOUT3D without RTVIEW: the packed allocation is not a plain target (its clears are CPU fills, draws into it are skipped) */
            return;
        }
        if (id->zshape && v->d.kind == AGX_D11_VK_DSV && !v->d.is_buffer) {
            /* GG3B Z.2: a DSV of one level / slice of a depth allocation of its own (agx_zview_make): the target is the allocation, the view names the plane */
            const agx_d11_res *r = v->res;

            if (v->d.nslices > 1u || agx_zview_make((uint32_t)agx_gen1_zs_class(dxgi), r->width, r->height, r->array ? r->array : 1u, r->mips ? r->mips : 1u, v->d.mip, v->d.first_slice, &t->zv) != 0) {
                memset(t, 0, sizeof *t);
                v->cache_ok = -1;                      /* a layered DSV, or a level / slice outside the resource */
                return;
            }
            t->gpu_va = id->va;
            t->size_bytes = id->size;
            t->width = t->zv.w;
            t->height = t->zv.h;
            t->pitch_bytes = 0;
            t->format = AGX_FMT_D32_FLOAT;
            t->dxgi_format = dxgi;
            t->resource_id = id->id;
            t->layout = id->layout;
            v->cache_ok = 1;
            return;
        }
        if (v->d.mip != 0 || v->d.is_buffer) {
            v->cache_ok = -1;                          /* a render target is level 0 of a texture */
            return;
        }
        if (v->res->array > 1u && id->size)
            slice_bytes = (uint32_t)(id->size / v->res->array);
        t->gpu_va = id->va + (uint64_t)v->d.first_slice * slice_bytes;
        t->size_bytes = slice_bytes ? slice_bytes : id->size;
        t->width = id->width ? id->width : v->res->width;
        t->height = id->height ? id->height : v->res->height;
        t->pitch_bytes = id->pitch;
        if (v->d.kind == AGX_D11_VK_RTV && dxgi != v->res->dxgi_format && !agx_d11_typeless_view_ok(v->res->dxgi_format, dxgi)) {
            memset(t, 0, sizeof *t);
            v->cache_ok = -1;                          /* TYPELESS: a member outside the storage's layout class (no Apple row: XR_BIAS) */
            return;
        }
        rf = agx_gen1_rt_format(dxgi);
        t->format = rf ? agx_gen1_rt_abi(rf) : agx_gen1_zs_class(dxgi) ? AGX_FMT_D32_FLOAT : AGX_FMT_RGBA8_UNORM;
        t->dxgi_format = dxgi;
        t->resource_id = id->id;
        t->layout = id->layout;
        t->linrt = id->linrt;
        t->nocomp = id->nocomp;                        /* TYPELESS2 */
        if (v->d.kind == AGX_D11_VK_DSV && (v->d.ro & 1u) && agx_gen1_zs_class(dxgi) == 1)
            t->ro_depth = 1;                           /* G4A S3 (g4_dsrv_ro C): the pass loads the plane for the depth test and stores nothing */
        if (v->d.kind == AGX_D11_VK_DSV && v->res->samples > 1u && (v->res->bind & AGX_D11_BIND_DS))
            t->ms.samples = v->res->samples;           /* MSDEPTH: the depth allocation is the stretched multisample plane (a pass with it needs the 4x colour pass that stores it: gen1 msdepth) */
        if (id->msaa && v->d.kind == AGX_D11_VK_RTV)     /* GG3M: the allocation is the private multisample surface; the pass resolves into the destination ResolveSubresource names (agx_cl_msaa_resolve) */
            t->ms.samples = id->msaa;
        v->cache_ok = 1;
        if (v->d.kind == AGX_D11_VK_RTV)
            shared_state_log("write", id, v->res, dxgi, (uint32_t)t->width, (uint32_t)t->height, 1);
    } else if (v->d.kind == AGX_D11_VK_SRV) {
        agx_srv *r = &v->srv;

        memset(r, 0, sizeof *r);
        if (id->msaa) {                                /* GG3M: the allocation is the private multisample surface: no sampler form reads it (Load by sample is not captured), the view stays unusable like a refused one */
            if (msaa_srv_desc(v, id, r->desc) != 0) {
                v->cache_ok = -1;
                return;
            }
            r->desc_valid = 1;                         /* MSAAFIX4: the read twin of the pass's multisample write state */
        } else if (id->rtview) {                              /* G4B R4 (g5_rtv_chain_srv, C): an SRV of an RTVIEW allocation reads the whole compressed allocation (rtview_srv_desc); other views stay unusable */
            if (rtview_srv_desc(v, r->desc) != 0) {
                v->cache_ok = -1;
                return;
            }
            r->desc_valid = 1;
        } else if (v->d.is_buffer) {
            /* round 21a: a typed buffer view (Buffer<T> in a pixel shader, D2D's glyph shaders) is a linear 2-D texture AGX3_TEXBUF_WIDTH texels wide: the compiler loads texel i at
             * (i % W, i / W) (agx3c_lower_texbuf).  Raw / structured views and formats without a sampled row stay unusable (as before) */
            const agx_gen1_texfmt *tf = agx_gen1_tex_format(v->d.format);
            uint32_t n = v->d.num_elem, w = n < AGX_TEXBUF_W ? n : AGX_TEXBUF_W;

            /* round 26: the element size of a typed view is its format's (D2D's R8_UINT / R16_SINT / R16G16_UINT views were refused because the DDI side guessed 4 bytes for every format
             * it did not know); raw (R32_TYPELESS) and structured (UNKNOWN) views have no row and stay refused */
            if (!tf || tf->bw > 1 || !n ||
                (uint64_t)(v->d.first_elem + (uint64_t)n) * tf->bpp > id->size) {
                v->cache_ok = -1;
                return;
            }
            r->resource_id = id->id;
            r->gpu_va = id->va + (uint64_t)v->d.first_elem * tf->bpp;
            r->size_bytes = (uint64_t)n * tf->bpp;
            r->width = w;
            r->height = (n + AGX_TEXBUF_W - 1u) / AGX_TEXBUF_W;
            r->pitch_bytes = r->height > 1u ? AGX_TEXBUF_W * tf->bpp : (w * tf->bpp + 15u) & ~15u;     /* round 26: a linear row pitch is in 16-byte units (agx_gen1.h) */
            r->dxgi_format = r->view_format = v->d.format;
            r->layout = AGX_LAYOUT_LINEAR;
            r->mip_levels = 1;
            r->swizzle = SWZ_IDENTITY;
            r->res_mips = 1;
            v->cache_ok = 1;
            return;
        }
        if (depth_srv_view(v)) {                          /* DEPTHSRV: the plane's read state, built here; gpu_va stays the allocation (the pass's own depth target is H5's check) */
            if (depth_srv_why(v, r->desc) != NULL) {
                v->cache_ok = -1;
                return;
            }
            r->desc_valid = 1;
        } else if (id->tiled) {                           /* GG2C3: the descriptor is built here, from the view; the other fields only name the resource */
            if (tiled_srv_desc(v, id, r->desc) != 0) {
                v->cache_ok = -1;
                return;
            }
            r->desc_valid = 1;
        }
        r->resource_id = id->id;
        r->gpu_va = id->va;
        r->size_bytes = id->size;
        r->width = id->width ? id->width : v->res->width;
        r->height = id->height ? id->height : v->res->height;
        r->pitch_bytes = id->pitch;
        r->dxgi_format = v->res->dxgi_format;
        r->view_format = view_dxgi(v);
        if (!r->desc_valid && r->view_format != r->dxgi_format && agx_d11_typeless_view_ok(r->dxgi_format, r->view_format))
            r->dxgi_format = r->view_format;            /* TYPELESS: the view samples the family's storage in place, as a texture of its own format */
        r->layout = id->layout;
        r->mip_levels = v->d.nmips ? v->d.nmips : 1u;
        r->most_detailed_mip = v->d.mip;
        r->swizzle = v->d.swizzle ? v->d.swizzle : SWZ_IDENTITY;
        r->layers = v->d.nslices > 1u ? v->d.nslices : 0;
        r->res_mips = id->mips ? id->mips : v->res->mips;
        r->linrt = id->linrt;
        r->nocomp = id->nocomp;                        /* TYPELESS2 */
        r->first_slice = v->d.first_slice;
        r->is_array = v->d.nslices > 1u || v->d.is_array;
        v->cache_ok = 1;
        if (!r->desc_valid)
            shared_state_log("read", id, v->res, r->dxgi_format, r->width, r->height, 0);
    }
}

const agx_target *agx_d11_view_target(agx_d11_view *v)
{
    if (!v || (v->d.kind != AGX_D11_VK_RTV && v->d.kind != AGX_D11_VK_DSV))
        return NULL;
    if (!v->res || !v->res->cur)
        return NULL;
    if (v->cached_id != v->res->cur->id || !v->cache_ok)
        view_recache(v);
    return v->cache_ok == 1 ? &v->tgt : NULL;
}

const agx_srv *agx_d11_view_srv(agx_d11_view *v)
{
    if (!v || v->d.kind != AGX_D11_VK_SRV)
        return NULL;
    if (!v->res || !v->res->cur) {                    /* a null view: sampled as zeros */
        memset(&v->srv, 0, sizeof v->srv);
        v->srv.null_view = 1;
        v->srv.mip_levels = 1;
        v->srv.swizzle = v->d.swizzle ? v->d.swizzle : SWZ_IDENTITY;
        v->srv.is_array = v->d.is_array;
        v->srv.layers = v->d.nslices > 1u ? v->d.nslices : 0;
        return &v->srv;
    }
    if (v->cached_id != v->res->cur->id || !v->cache_ok)
        view_recache(v);
    return v->cache_ok == 1 ? &v->srv : NULL;
}

/* ---------------- the shadow: setters ---------------- */

void agx_d11_state_dirty_all(agx_d11_state *st)
{
    uint32_t i;

    st->dirty = AGX_D11_D_ALL;
    st->vb_dirty = 0xffffu;
    st->uav_dirty = 0xffffu;
    for (i = 0; i < AGX_D11_NSTAGE; i++) {
        uint32_t w;

        st->cb_dirty[i] = (1u << AGX_D11_NCB) - 1u;
        st->smp_dirty[i] = 0xffffu;
        for (w = 0; w < AGX_D11_NSRV / 32u; w++)
            st->srv_dirty[i][w] = 0xffffffffu;
    }
}

/* bind classes of the per-stage constant buffers / views (GG6F: stages 3..5 have their own classes after BC_UAV_CS) */
static uint32_t bc_cb(uint32_t stage) { return stage < 3u ? AGX_D11_BC_CB_VS + stage : AGX_D11_BC_CB_GS + stage - 3u; }
static uint32_t bc_srv(uint32_t stage) { return stage < 3u ? AGX_D11_BC_SRV_VS + stage : AGX_D11_BC_SRV_GS + stage - 3u; }

static void bind_swap(agx_d11_res *old, agx_d11_res *nw, uint32_t bc)
{
    if (old == nw)
        return;
    if (old)
        agx_d11_bind_note(old, bc, -1);
    if (nw)
        agx_d11_bind_note(nw, bc, +1);
}

void agx_d11_set_shader(agx_d11_ctx *c, uint32_t stage, agx_d11_sobj *o)
{
    agx_d11_obj **slot = stage == AGX_D11_S_VS ? &c->st.vs : stage == AGX_D11_S_PS ? &c->st.ps : stage == AGX_D11_S_GS ? &c->st.gs : stage == AGX_D11_S_HS ? &c->st.hs :
                         stage == AGX_D11_S_DS ? &c->st.ds : &c->st.cs;

    if (*slot == (agx_d11_obj *)o)
        return;
    *slot = (agx_d11_obj *)o;
    if (stage != AGX_D11_S_CS)
        c->st.dirty |= AGX_D11_D_PSO;
}

void agx_d11_set_il(agx_d11_ctx *c, agx_d11_sobj *o)
{
    if (c->st.il == (agx_d11_obj *)o)
        return;
    c->st.il = (agx_d11_obj *)o;
    c->st.dirty |= AGX_D11_D_PSO;
}

void agx_d11_set_blend(agx_d11_ctx *c, agx_d11_sobj *o, const float factor[4], uint32_t sample_mask)
{
    agx_d11_state *st = &c->st;

    if (st->bs != (agx_d11_obj *)o) {
        st->bs = (agx_d11_obj *)o;
        st->dirty |= AGX_D11_D_PSO;
    }
    if (factor && memcmp(st->blend_factor, factor, sizeof st->blend_factor) != 0) {
        memcpy(st->blend_factor, factor, sizeof st->blend_factor);
        st->dirty |= AGX_D11_D_BF;
    }
    if (st->sample_mask != sample_mask) {
        st->sample_mask = sample_mask;
        st->dirty |= AGX_D11_D_PSO;
    }
}

void agx_d11_set_dss(agx_d11_ctx *c, agx_d11_sobj *o, uint32_t stencil_ref)
{
    agx_d11_state *st = &c->st;

    if (st->dss != (agx_d11_obj *)o) {
        st->dss = (agx_d11_obj *)o;
        st->dirty |= AGX_D11_D_PSO;
    }
    if (st->stencil_ref != stencil_ref) {
        st->stencil_ref = stencil_ref;
        st->dirty |= AGX_D11_D_SREF;
    }
}

void agx_d11_set_rs(agx_d11_ctx *c, agx_d11_sobj *o)
{
    if (c->st.rs == (agx_d11_obj *)o)
        return;
    c->st.rs = (agx_d11_obj *)o;
    c->st.dirty |= AGX_D11_D_PSO;
}

void agx_d11_set_topology(agx_d11_ctx *c, uint32_t topo)
{
    if (c->st.topology == topo)
        return;
    c->st.topology = topo;
    c->st.dirty |= AGX_D11_D_TOPO | AGX_D11_D_PSO;
}

void agx_d11_set_vbs(agx_d11_ctx *c, uint32_t start, uint32_t n, agx_d11_res *const *res, const uint32_t *stride, const uint32_t *offset)
{
    uint32_t i;

    for (i = 0; i < n && start + i < AGX_D11_NVB; i++) {
        uint32_t k = start + i;
        agx_d11_res *r = res ? res[i] : NULL;
        uint32_t sd = stride ? stride[i] : 0, of = offset ? offset[i] : 0;

        if (c->st.vb[k].res == r && c->st.vb[k].stride == sd && c->st.vb[k].offset == of)
            continue;
        bind_swap(c->st.vb[k].res, r, AGX_D11_BC_VB);
        c->st.vb[k].res = r;
        c->st.vb[k].stride = sd;
        c->st.vb[k].offset = of;
        c->st.vb_dirty |= 1u << k;
    }
}

void agx_d11_set_ib(agx_d11_ctx *c, agx_d11_res *res, uint32_t format, uint32_t offset)
{
    if (c->st.ib.res == res && c->st.ib.format == format && c->st.ib.offset == offset)
        return;
    bind_swap(c->st.ib.res, res, AGX_D11_BC_IB);
    c->st.ib.res = res;
    c->st.ib.format = format;
    c->st.ib.offset = offset;
    c->st.dirty |= AGX_D11_D_IB;
}

void agx_d11_set_cbs(agx_d11_ctx *c, uint32_t stage, uint32_t start, uint32_t n, agx_d11_res *const *res, const uint32_t *first16, const uint32_t *num16)
{
    uint32_t i;

    if (stage >= AGX_D11_NSTAGE)
        return;
    for (i = 0; i < n && start + i < AGX_D11_NCB; i++) {
        uint32_t k = start + i;
        agx_d11_res *r = res ? res[i] : NULL;
        uint32_t f = first16 ? first16[i] : 0, nn = num16 ? num16[i] : 0;

        if (c->st.cb[stage][k].res == r && c->st.cb[stage][k].first16 == f && c->st.cb[stage][k].num16 == nn)
            continue;
        bind_swap(c->st.cb[stage][k].res, r, bc_cb(stage));
        c->st.cb[stage][k].res = r;
        c->st.cb[stage][k].first16 = f;
        c->st.cb[stage][k].num16 = nn;
        c->st.cb_dirty[stage] |= 1u << k;
    }
}

void agx_d11_set_srvs(agx_d11_ctx *c, uint32_t stage, uint32_t start, uint32_t n, agx_d11_view *const *views)
{
    uint32_t i;

    if (stage >= AGX_D11_NSTAGE)
        return;
    for (i = 0; i < n && start + i < AGX_D11_NSRV; i++) {
        uint32_t k = start + i;
        agx_d11_view *v = views ? views[i] : NULL;
        agx_d11_view *old = c->st.srv[stage][k];

        if (old == v)
            continue;
        bind_swap(old ? old->res : NULL, v ? v->res : NULL, bc_srv(stage));
        c->st.srv[stage][k] = v;
        c->st.srv_dirty[stage][k >> 5] |= 1u << (k & 31u);
    }
}

void agx_d11_set_samplers(agx_d11_ctx *c, uint32_t stage, uint32_t start, uint32_t n, agx_d11_sobj *const *smp)
{
    uint32_t i;

    if (stage >= AGX_D11_NSTAGE)
        return;
    for (i = 0; i < n && start + i < AGX_D11_NSMP; i++) {
        uint32_t k = start + i;
        agx_d11_obj *o = smp ? (agx_d11_obj *)smp[i] : NULL;

        if (c->st.smp[stage][k] == o)
            continue;
        c->st.smp[stage][k] = o;
        c->st.smp_dirty[stage] |= 1u << k;
    }
}

void agx_d11_set_rts(agx_d11_ctx *c, uint32_t n, agx_d11_view *const *rtv, agx_d11_view *dsv)
{
    agx_d11_state *st = &c->st;
    uint32_t i;
    int changed = 0;

    if (n > AGX_D11_NRTV)
        n = AGX_D11_NRTV;
    if (n > 0 && rtv && rtv[0] && dsv && rtv[0]->res && dsv->res && c->d11) {   /* 147: a target with a depth plane must sit at the layout VA (generator v1 rt-placement) */
        /* 149: the pair's own ClearRenderTargetView / ClearDepthStencilView, still clear-only passes at the tail of the open list, would be flushed by the move as passes of their own (a
         * depth-only one has no generator class: the 148 chain wall) and the draws would load instead of clear.  They are taken out, the pair moves, and they are recorded again on the moved
         * identities, so the first draw's pass folds them into its load actions. */
        agx_cl_tail_clears tc = {0};
        uint32_t took = 0;

        if (agx_d11_place_wanted(c->d11, rtv[0]->res, dsv->res)) {
            const agx_target *rt0 = agx_d11_view_target(rtv[0]), *ds0 = agx_d11_view_target(dsv);

            if (rt0 && ds0)
                took = agx_cl_take_tail_clears(&c->list.cl, rt0, ds0, &tc);
        }
        (void)agx_d11_place_pass(c->d11, rtv[0]->res, dsv->res);
        if (took) {
            const agx_target *rt1 = agx_d11_view_target(rtv[0]), *ds1 = agx_d11_view_target(dsv);
            agx_d11_ident *ri = agx_d11_view_ident(rtv[0]), *di = agx_d11_view_ident(dsv);

            if (tc.rt && rt1 && ri)
                agx_d11_clear_rtv(c, ri, rt1, tc.rgba);
            if (tc.ds_flags && ds1 && di)
                agx_d11_clear_dsv(c, di, ds1, tc.ds_flags, tc.depth, tc.stencil);
            if (c->log)
                c->log("d3d11 res: %u clear-only pass(es) of the placed pair recorded again on the moved identities (folded into the next pass)", (unsigned)took);
        }
    }
    for (i = 0; i < AGX_D11_NRTV; i++) {
        agx_d11_view *v = (i < n && rtv) ? rtv[i] : NULL, *old = st->rtv[i];

        if (old == v)
            continue;
        bind_swap(old ? old->res : NULL, v ? v->res : NULL, AGX_D11_BC_RT);
        st->rtv[i] = v;
        changed = 1;
    }
    if (st->nrtv != n) {
        st->nrtv = n;
        changed = 1;
    }
    if (st->dsv != dsv) {
        bind_swap(st->dsv ? st->dsv->res : NULL, dsv ? dsv->res : NULL, AGX_D11_BC_DS);
        st->dsv = dsv;
        changed = 1;
    }
    if (changed)
        st->dirty |= AGX_D11_D_RT | AGX_D11_D_PSO;
}

void agx_d11_set_so(agx_d11_ctx *c, uint32_t n, agx_d11_res *const *res, const uint32_t *offset)
{
    uint32_t i;

    for (i = 0; i < 4u; i++) {
        agx_d11_res *r = i < n && res ? res[i] : NULL;

        bind_swap(c->st.so[i].res, r, AGX_D11_BC_SO);
        c->st.so[i].res = r;
        c->st.so[i].offset = i < n && offset ? offset[i] : 0;
        if (r && c->st.so[i].offset != 0xffffffffu)
            r->so_filled = c->st.so[i].offset;          /* GG6SPEC 4.1: an offset starts the buffer's filled size there; -1 appends at the current one */
    }
}

void agx_d11_set_uavs(agx_d11_ctx *c, int ps, uint32_t start, uint32_t n, agx_d11_view *const *uav)
{
    agx_d11_view **arr = ps ? c->st.uav_ps : c->st.uav_cs;
    uint32_t i, base = ps ? 0u : 8u;

    for (i = 0; i < n && start + i < AGX_D11_NUAV; i++) {
        uint32_t k = start + i;
        agx_d11_view *v = uav ? uav[i] : NULL;

        if (arr[k] == v)
            continue;
        bind_swap(arr[k] ? arr[k]->res : NULL, v ? v->res : NULL, ps ? AGX_D11_BC_UAV_PS : AGX_D11_BC_UAV_CS);
        arr[k] = v;
        c->st.uav_dirty |= 1u << (base + k);
        if (ps)
            c->st.dirty |= AGX_D11_D_PSO;      /* PSTBUF: the pipeline key holds the typed formats of the pixel UAV views */
    }
}

void agx_d11_set_viewports(agx_d11_ctx *c, uint32_t n, const agx_viewport *vp)
{
    if (n > AGX_D11_NVP)
        n = AGX_D11_NVP;
    if (c->st.nvp == n && (n == 0 || memcmp(c->st.vp, vp, n * sizeof *vp) == 0))
        return;
    if (n)
        memcpy(c->st.vp, vp, n * sizeof *vp);
    c->st.nvp = n;
    c->st.dirty |= AGX_D11_D_VP;
}

void agx_d11_set_scissors(agx_d11_ctx *c, uint32_t n, const agx_rect *rc)
{
    if (n > AGX_D11_NVP)
        n = AGX_D11_NVP;
    if (c->st.nsc == n && (n == 0 || memcmp(c->st.sc, rc, n * sizeof *rc) == 0))
        return;
    if (n)
        memcpy(c->st.sc, rc, n * sizeof *rc);
    c->st.nsc = n;
    c->st.dirty |= AGX_D11_D_SC;
}

/* N1.4: a rename / rotate of res re-dirties the slots that hold it (T3 owns the body: it needs the shadow) */
void agx_d11_res_ident_changed(agx_d11_ctx *c, agx_d11_res *res)
{
    agx_d11_state *st;
    uint32_t i, stage;

    if (!c || !res)
        return;
    c->ident_changed_calls++;
    st = &c->st;
    if (res->nbind[AGX_D11_BC_VB])
        for (i = 0; i < AGX_D11_NVB; i++)
            if (st->vb[i].res == res)
                st->vb_dirty |= 1u << i;
    if (res->nbind[AGX_D11_BC_IB] && st->ib.res == res)
        st->dirty |= AGX_D11_D_IB;
    for (stage = 0; stage < AGX_D11_NSTAGE; stage++) {
        if (res->nbind[bc_cb(stage)])
            for (i = 0; i < AGX_D11_NCB; i++)
                if (st->cb[stage][i].res == res)
                    st->cb_dirty[stage] |= 1u << i;
        if (res->nbind[bc_srv(stage)])
            for (i = 0; i < AGX_D11_NSRV; i++)
                if (st->srv[stage][i] && st->srv[stage][i]->res == res)
                    st->srv_dirty[stage][i >> 5] |= 1u << (i & 31u);
    }
    if (res->nbind[AGX_D11_BC_UAV_PS])
        for (i = 0; i < AGX_D11_NUAV; i++)
            if (st->uav_ps[i] && st->uav_ps[i]->res == res)
                st->uav_dirty |= 1u << i;
    if (res->nbind[AGX_D11_BC_UAV_CS])
        for (i = 0; i < AGX_D11_NUAV; i++)
            if (st->uav_cs[i] && st->uav_cs[i]->res == res)
                st->uav_dirty |= 1u << (8u + i);
    if (res->nbind[AGX_D11_BC_RT] || res->nbind[AGX_D11_BC_DS])
        st->dirty |= AGX_D11_D_RT;
}

/* ---------------- predraw ---------------- */

static uint32_t topo_class(uint32_t t)      /* D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE: 1 point, 2 line, 3 triangle */
{
    switch (t) {
    case 1: return 1;                        /* D3D10_DDI_PRIMITIVE_TOPOLOGY_POINTLIST */
    case 2: case 3: return 2;                /* LINELIST, LINESTRIP */
    default: return 3;                       /* TRIANGLELIST, TRIANGLESTRIP and the rest */
    }
}

static int topo_core(uint32_t t)
{
    switch (t) {
    case 1: return AGX_TOPO_POINTLIST;
    case 2: return AGX_TOPO_LINELIST;
    case 3: return AGX_TOPO_LINESTRIP;
    case 4: return AGX_TOPO_TRIANGLELIST;
    case 5: return AGX_TOPO_TRIANGLESTRIP;
    default: return -1;
    }
}

static void touch_ident(agx_d11_ctx *c, agx_d11_ident *id, uint32_t access)
{
    if (!id)
        return;
    agx_d11_touch(c, id, access);
    if (id->kind == AGX_D11_ID_SUB && id->chunk)
        agx_d11_touch_chunk(c, id->chunk);
}

/* every touch below may flush (H1 / H2 / H4); the caller redoes the whole predraw when the list id moved */
#define LISTCHK(lid) do { if (c->list_id != (lid)) return -1; } while (0)

/* H5SUB: does the SRV's (level, slice) range contain the attachment's subresource?  0 in a range field = all (a SRV with nmips / nslices 0, a whole-resource view) */
static int h5_overlap(const agx_d11_view_desc *sv, const agx_d11_view_desc *av)
{
    const uint32_t sm = sv->nmips ? sv->nmips : 0xffffu, ss = sv->nslices ? sv->nslices : 0xffffu;
    const uint32_t an = av->nslices ? av->nslices : 1u;
    const int mip_in = av->mip >= sv->mip && av->mip - sv->mip < sm;
    const int sl_in = av->first_slice < sv->first_slice + ss && sv->first_slice < av->first_slice + an;

    return mip_in && sl_in;
}

static int h5_check(agx_d11_ctx *c, agx_d11_sdev *s)
{
    agx_d11_state *st = &c->st;
    uint32_t k, a;
    int hit = 0;

    for (k = 0; k < AGX_D11_NSRV; k++) {
        agx_d11_view *v = st->srv[AGX_D11_S_PS][k];
        agx_d11_ident *id = agx_d11_view_ident(v);

        if (!id)
            continue;
        for (a = 0; a <= AGX_D11_NRTV; a++) {
            agx_d11_view *att = a < AGX_D11_NRTV ? (a < st->nrtv ? st->rtv[a] : NULL) : st->dsv;

            /* G4A S3 (G4DEC 2, g4_dsrv_ro C): a read-only depth view of a D32 plane and a depth SRV of it: Apple loads the plane into the tiles for the test and samples the memory, nothing is stored */
            if (att && a == AGX_D11_NRTV && (att->d.ro & 1u) && agx_gen1_zs_class(att->res ? att->res->dxgi_format : 0) == 1 && depth_srv_view(v))
                continue;
            if (att && agx_d11_view_ident(att) == id && !h5_overlap(&v->d, &att->d))
                continue;           /* H5SUB (LAYERED3, sample_attached_rtv): the same resource, disjoint subresources: D3D11 allows sampling mip 1 while rendering mip 0 */
            if (att && agx_d11_view_ident(att) == id) {
                uint32_t j, seen = 0;

                for (j = 0; j < s->nh5 && j < NLOGGED; j++)
                    if (s->h5_logged[j].id == id->id && s->h5_logged[j].slot == k)
                        seen = 1;
                if (!seen) {
                    slog(s, "d3d11 draw: t%u samples identity %u that is also bound for output: draw skipped (H5)", (unsigned)k, (unsigned)id->id);
                    s->h5_logged[s->nh5 % NLOGGED].id = id->id;
                    s->h5_logged[s->nh5 % NLOGGED].slot = k;
                    s->nh5++;
                }
                agx_skip_note(AGX_SK_DRAW_H5);
                hit = 1;
            }
        }
    }
    return hit;
}

/* the PSO of the current state: 0 = the draw is skipped */
static uint32_t pso_resolve(agx_d11_ctx *c, agx_d11_sdev *s, const uint32_t *slotfmt, uint32_t nrt, const agx_target *dsv, uint32_t samples)
{
    agx_d11_state *st = &c->st;
    pso_key k;
    pso_ent *e;
    uint32_t i;
    agx_d11_sobj *vs = (agx_d11_sobj *)st->vs, *ps = (agx_d11_sobj *)st->ps, *il = (agx_d11_sobj *)st->il;
    agx_d11_sobj *bs = (agx_d11_sobj *)st->bs, *rs = (agx_d11_sobj *)st->rs, *dss = (agx_d11_sobj *)st->dss;
    agx_front_pso_desc d;
    agx_pso_state ps_st;
    uint32_t id;
    int rc;

    memset(&k, 0, sizeof k);
    k.vs = vs->h.sid; k.ps = ps ? ps->h.sid : 0; k.il = il ? il->h.sid : 0; k.bs = bs ? bs->h.sid : 0; k.rs = rs ? rs->h.sid : 0; k.dss = dss ? dss->h.sid : 0;
    k.topo = (uint8_t)topo_class(st->topology);
    k.nrt = (uint8_t)nrt;
    k.pad0[0] = (uint8_t)samples;                 /* GG3M: the pipeline of an MSAA pass has the target's sample count (0 / 1: the old key) */
    k.mask = st->sample_mask;
    for (i = 0; i < nrt && i < 8u; i++)
        k.rtf[i] = (uint8_t)(slotfmt[i] > 255u ? 255u : slotfmt[i]);
    k.dsf = dsv ? (uint8_t)(dsv->dxgi_format > 255u ? 255u : dsv->dxgi_format) : 0;
    for (i = 0; i < 8u && i < AGX_D11_NUAV; i++) {
        const uint32_t tf = view_typed_fmt(st->uav_ps[i]);

        k.uavf[i] = (uint8_t)(tf > 255u ? 255u : tf);
    }
    e = tab_find(s, &k);
    if (e) {
        s->st.pso_hits++;
        return e->pso_id;
    }
    id = s->next_pso++;
    agx_front_default_state(&ps_st);
    if (bs) {
        ps_st.have_blend = 1; ps_st.alpha_to_coverage = bs->u.ps.alpha_to_coverage; ps_st.independent_blend = bs->u.ps.independent_blend;
        for (i = 0; i < AGX_SCENE_MAX_RT; i++)
            ps_st.blend[i] = bs->u.ps.blend[i];
    }
    if (dss) {
        ps_st.have_depth = 1; ps_st.depth_enable = dss->u.ps.depth_enable; ps_st.depth_write = dss->u.ps.depth_write; ps_st.depth_func = dss->u.ps.depth_func;
        ps_st.stencil_enable = dss->u.ps.stencil_enable; ps_st.stencil_read_mask = dss->u.ps.stencil_read_mask; ps_st.stencil_write_mask = dss->u.ps.stencil_write_mask;
        ps_st.stencil_front = dss->u.ps.stencil_front; ps_st.stencil_back = dss->u.ps.stencil_back;
    }
    if (rs) {
        ps_st.have_raster = 1; ps_st.fill_mode = rs->u.ps.fill_mode; ps_st.cull_mode = rs->u.ps.cull_mode; ps_st.front_ccw = rs->u.ps.front_ccw;
        ps_st.depth_bias = rs->u.ps.depth_bias; ps_st.depth_bias_clamp = rs->u.ps.depth_bias_clamp; ps_st.slope_scaled_depth_bias = rs->u.ps.slope_scaled_depth_bias;
        ps_st.depth_clip_enable = rs->u.ps.depth_clip_enable; ps_st.scissor_enable = rs->u.ps.scissor_enable; ps_st.multisample_enable = rs->u.ps.multisample_enable;
    }
    memset(&d, 0, sizeof d);
    d.id = id;
    d.num_rt = nrt;
    d.rtv_format = nrt ? slotfmt[0] : 0;
    d.topology_is_triangle = k.topo == 3;
    d.have_layout = il != NULL;
    d.nelem = il ? il->u.il.n : 0;
    d.elem = il ? il->u.il.el : NULL;
    d.topology_type = k.topo;
    for (i = 0; i < nrt && i < AGX_SCENE_MAX_RT; i++)
        d.rtv_formats[i] = slotfmt[i];
    d.dsv_format = dsv ? dsv->dxgi_format : 0;
    d.sample_mask = st->sample_mask;
    d.sample_count = samples > 1 ? samples : 1;
    for (i = 0; i < 8u; i++)
        d.typed_fmt[16u + i] = k.uavf[i];
    d.state = &ps_st;
    rc = agx_front_pso_create(s->front, &d, &vs->u.sh.fs, ps ? &ps->u.sh.fs : NULL);   /* GG2SPEC A.2 item 2: a NULL pixel shader reaches here only for a pass with no render target (predraw) */
    if (rc != AGX_FRONT_OK) {
        agx_skip_note(AGX_SK_DRAW_PSO_REFUSED);
        slog(s, "d3d11 pso: key vs %u ps %u il %u bs %u rs %u dss %u topo %u nrt %u refused (%d)", (unsigned)k.vs, (unsigned)k.ps, (unsigned)k.il, (unsigned)k.bs, (unsigned)k.rs,
             (unsigned)k.dss, (unsigned)k.topo, (unsigned)k.nrt, rc);
        id = 0;
        s->st.pso_refused++;
    } else
        s->st.pso_created++;
    if (tab_add(s, &k, id) != 0 && id) {
        agx_front_pso_destroy(s->front, id);
        return 0;
    }
    return id;
}

static void cbv_range(const agx_d11_state *st, uint32_t stage, uint32_t slot, agx_d11_ident *id, uint64_t *va, uint32_t *size)
{
    /* SMALLS (constant_buffer_offset): the D3D11.1 offset and count are in shader constants of 16 bytes (the runtime's multiples of 16 constants = 256 bytes); the old x256 read the second range of
     * Wine's test (offset 16 constants) at byte 4096, past the 512-byte buffer: B and A of the colour were lost */
    const uint64_t unit = 16u;
    uint64_t off = (uint64_t)st->cb[stage][slot].first16 * unit;
    uint64_t sz = st->cb[stage][slot].num16 ? (uint64_t)st->cb[stage][slot].num16 * unit : (id->size > off ? id->size - off : 0);

    *va = id->va + off;
    *size = (uint32_t)sz;
}


/* GG1 (GLOBALGEN 4.2): the one support gate.  A bound view over a MEMORY-ONLY resource (a texture shape with no GPU path) skips the draw / dispatch: logged once per (device, reason), counted, never a device
 * error and never a list refusal.  Returns 1 = skip */
static int memonly_view(const agx_d11_view *v)
{
    return v && v->magic == AGX_D11_VIEW_MAGIC && agx_d11_res_memonly(v->res);
}

/* UAVFIX: a view over a UAVTEX identity (GG5T T.4: a LINEAR GPU allocation of a texture that was memory-only): its clears are the memory-only CPU fills through its layout, as before the bit.
 * LAYOUT3D: a view over a codec allocation whose RTVs do not render (RTVIEW clear) is cleared the same way, through the codec */
static int uavtex_view(const agx_d11_view *v)
{
    return v && v->magic == AGX_D11_VIEW_MAGIC && agx_d11_res_uavtex(v->res);
}

/* RTVGEN: an RTV over an rtview allocation of a codec format whose clear has no GPU pass: without AGX_GG_GPUCLEAR (the subresource clear pass is opt-in), or a layered view (the target of a layered
 * view is not resolved).  Its clear is the CPU fill through the codec of each subresource (agx_d11_mem_fill, as the memory-only texture it replaced before AGX_GG_RTVIEW).  P195: dropped, so
 * test_clear_render_target_view_2d (a 5-slice array, views of 5 / 3 / 1 slices) went PASS -> FAIL */
static int rtview_cpu_clear_view(const agx_d11_view *v)
{
    const agx_d11_ident *id;

    if (!v || v->magic != AGX_D11_VIEW_MAGIC || v->d.kind != AGX_D11_VK_RTV || v->d.is_buffer || !v->res)
        return 0;
    id = agx_d11_view_ident(v);
    return id && id->rtview && id->l3d && (!(agx_gg_bits() & AGX_GG_GPUCLEAR) || v->d.nslices > 1u);
}

static int memonly_gate(agx_d11_ctx *c, agx_d11_sdev *s, const char *what, uint32_t slot, const agx_d11_view *v)
{
    const char *why;
    uint32_t i;

    if (!memonly_view(v))
        return 0;
    why = v->res->cur->gpu_why ? v->res->cur->gpu_why : "no GPU path";
    c->skipped_support++;
    agx_skip_note_why(AGX_SK_DRAW_MEMONLY, why);
    for (i = 0; i < s->nskip_why && i < AGX_D11_SKIPLOG_MAX; i++)
        if (s->skip_why[i] == why)
            return 1;
    if (s->nskip_why < AGX_D11_SKIPLOG_MAX)
        s->skip_why[s->nskip_why++] = why;
    slog(s, "d3d11 draw skipped: %s slot %u view of a MEMORY-ONLY resource (%s; fmt %u, %ux%u, %u levels): %u draws skipped by support so far", what, (unsigned)slot, why, (unsigned)v->res->dxgi_format,
         (unsigned)v->res->width, (unsigned)v->res->height, (unsigned)v->res->mips, (unsigned)c->skipped_support);
    return 1;
}

/* OITCHAIN part C (OITB-DECODE C): a compute SRV of an uncompressed one-level 2-D GPU-tiled R32 texture (OIT11's fragmentCount, written by the pixel atomics in place) is read in place with the read state of
 * agx_gen1_tiled2d_states, as a UAV already is (cd_texture, UAV2).  No oracle for the read state of a tiled SRV: the read-state words are the UAV's read twin.  1 = eligible, rst = the read state */
static int cs_srv_tiled_inplace(const agx_d11_view *v, uint8_t rst[32])
{
    const agx_d11_ident *id;
    uint8_t wst[32];
    uint32_t tfmt, tw, th;

    if (!(agx_gg_bits() & AGX_GG_OITCHAIN) || !v || v->magic != AGX_D11_VIEW_MAGIC || v->d.is_buffer || !v->res || !(id = agx_d11_view_ident(v)) || !id->tiled)
        return 0;
    if (v->res->dim != AGX_D11_DIM_TEX2D || (v->res->mips ? v->res->mips : 1u) != 1u || (v->res->array ? v->res->array : 1u) != 1u || v->d.mip || v->d.nslices > 1u)
        return 0;
    tfmt = v->d.format ? v->d.format : v->res->dxgi_format;
    tw = id->width ? id->width : v->res->width;
    th = id->height ? id->height : v->res->height;
    return (tfmt == 41u || tfmt == 42u || tfmt == 43u) && agx_gen1_tiled2d_states(tfmt, tw, th, id->va, rst, wst) == 0;
}

/* GG2C3: a view over a GPU-tiled texture is drawn with only in the pixel stage, and not as a cube (the compiler has no cube sampling yet: GG2B.md): the other uses are skipped with a log line */
static int tiled_gate(agx_d11_ctx *c, agx_d11_sdev *s, const char *what, uint32_t slot, const agx_d11_view *v, uint32_t bit, const char *why)
{
    if (!v || v->magic != AGX_D11_VIEW_MAGIC || !agx_d11_res_tiled(v->res))
        return 0;
    c->skipped_support++;
    agx_skip_note_why(AGX_SK_DRAW_TILED, why);
    if (once(s, bit))
        slog(s, "d3d11 draw skipped: %s slot %u view of a GPU-tiled texture (fmt %u, %ux%u, %u levels): %s", what, (unsigned)slot, (unsigned)v->res->dxgi_format, (unsigned)v->res->width, (unsigned)v->res->height,
             (unsigned)v->res->mips, why);
    return 1;
}

/* DEPTHSRV: a depth SRV with no read state (levels / layers, a small plane, a view format of no plane) skips the draw with its reason, once per reason (not zeros: a shadow test against zeros is a silent miscompute) */
static int depthsrv_gate(agx_d11_ctx *c, agx_d11_sdev *s, uint32_t slot, const agx_d11_view *v)
{
    uint8_t tmp[32];
    const char *why;
    uint32_t i;

    if (!v || v->magic != AGX_D11_VIEW_MAGIC || !depth_srv_view(v) || (why = depth_srv_why(v, tmp)) == NULL)
        return 0;
    c->skipped_support++;
    agx_skip_note_why(AGX_SK_DRAW_DEPTHSRV, why);
    for (i = 0; i < s->nskip_why && i < AGX_D11_SKIPLOG_MAX; i++)
        if (s->skip_why[i] == why)
            return 1;
    if (s->nskip_why < AGX_D11_SKIPLOG_MAX)
        s->skip_why[s->nskip_why++] = why;
    slog(s, "d3d11 draw skipped: pixel SRV slot %u of a depth texture (fmt %u view %u, %ux%u, %u levels, %u layers): %s", (unsigned)slot, (unsigned)v->res->dxgi_format, (unsigned)view_dxgi(v),
         (unsigned)v->res->width, (unsigned)v->res->height, (unsigned)v->res->mips, (unsigned)v->res->array, why);
    return 1;
}

static int memonly_any_draw(agx_d11_ctx *c, agx_d11_sdev *s)
{
    const agx_d11_state *st = &c->st;
    uint32_t i;

    for (i = 0; i < AGX_D11_NSRV; i++) {
        if (memonly_gate(c, s, "vertex SRV", i, st->srv[AGX_D11_S_VS][i]) || memonly_gate(c, s, "pixel SRV", i, st->srv[AGX_D11_S_PS][i]))
            return 1;
        if (tiled_gate(c, s, "vertex SRV", i, st->srv[AGX_D11_S_VS][i], LG_TILE_VS, "vertex-stage sampling of a GPU-tiled texture has no path"))
            return 1;
        if (depthsrv_gate(c, s, i, st->srv[AGX_D11_S_PS][i]))
            return 1;
    }
    for (i = 0; i < st->nrtv && i < AGX_D11_NRTV; i++)
        if (memonly_gate(c, s, "render target", i, st->rtv[i]))
            return 1;
    if (memonly_gate(c, s, "depth view", 0, st->dsv))
        return 1;
    for (i = 0; i < AGX_D11_NUAV; i++)
        if (memonly_gate(c, s, "pixel UAV", i, st->uav_ps[i]))
            return 1;
    return 0;
}

static int memonly_any_dispatch(agx_d11_ctx *c, agx_d11_sdev *s)
{
    const agx_d11_state *st = &c->st;
    uint32_t i;

    for (i = 0; i < AGX_D11_NSRV; i++) {
        uint8_t rst_[32];

        if (memonly_gate(c, s, "compute SRV", i, st->srv[AGX_D11_S_CS][i]) ||
            (!cs_srv_tiled_inplace(st->srv[AGX_D11_S_CS][i], rst_) && tiled_gate(c, s, "compute SRV", i, st->srv[AGX_D11_S_CS][i], LG_TILE_CS, "compute sampling of a GPU-tiled texture has no path")))
            return 1;
    }
    for (i = 0; i < AGX_D11_NUAV; i++)
        if (memonly_gate(c, s, "compute UAV", i, st->uav_cs[i]))
            return 1;
    return 0;
}

/* PSUAV (AGX_GG_PSUAV, PSUAV.md): the UAV buffers of the bound pipeline's pixel program.  agx3c gives each UAV u<n> a pixel buffer slot 2 + m = the pair of the pixel CBV cell b<m> that the
 * program does not read (agx3_binding.h AGX3_PS_UAV_BIND0); the draw writes the view's VA into that cell (AGX_CBV_PS(m) / AGX_CBV_PSX(m): U4..U7 or the 32-word window).
 * psuav_check runs before anything is recorded: a skip it decides leaves the list as it was. */
static const char *psimg_of(const agx_d11_view *v, uint32_t k, uint32_t form, agx_psimg *t);   /* CAPIMPL5, below */
static int psbufsz_check(agx_d11_ctx *c, agx_d11_sdev *s)
{
    agx_d11_state *st = &c->st;
    uint32_t cell;
    uint8_t key[4];
    agx_d11_create cr;

    if (agx_front_pso_ps_bufsz(s->front, s->cur_pso, &cell, key) <= 0 || st->bsz_res)
        return 0;
    st->bsz_res = (agx_d11_res *)calloc(1, sizeof *st->bsz_res);
    if (!st->bsz_res)
        return 1;
    memset(&cr, 0, sizeof cr);
    cr.dim = AGX_D11_DIM_BUFFER; cr.usage = 0; cr.bind = AGX_D11_BIND_CB;
    cr.width = 64; cr.height = cr.depth = cr.mips = cr.array = cr.samples = 1;
    if (agx_d11_res_create(c->d11, st->bsz_res, &cr) < 0 || !st->bsz_res->cur) {
        free(st->bsz_res);
        st->bsz_res = NULL;
        agx_skip_note(AGX_SK_DRAW_PSUAV_BAD);
        if (once(s, LG_PSUAV))
            slog(s, "d3d11 draw: PSBUFSZ: no allocation for the size table: draws skipped");
        return 1;
    }
    return 0;
}

static int psuav_check(agx_d11_ctx *c, agx_d11_sdev *s, uint32_t nrt, int has_dsv)
{
    const agx_d11_state *st = &c->st;
    uint8_t reg[8], slot[8];
    uint32_t flags = 0, k;
    const int n = agx_front_pso_ps_uavs(s->front, s->cur_pso, reg, slot, &flags);
    uint8_t ireg[8];
    const int ni = agx_front_pso_ps_imgs(s->front, s->cur_pso, ireg);

    if (psbufsz_check(c, s))
        return 1;
    for (k = 0; k < (uint32_t)(ni > 0 ? ni : 0); k++) {       /* CAPIMPL5: the RW textures */
        agx_psimg t;
        const char *why = ireg[k] < AGX_D11_NUAV ? psimg_of(st->uav_ps[ireg[k]], k, agx_front_pso_ps_imgf(s->front, s->cur_pso), &t) : "not a UAV register";

        if (why) {
            agx_skip_note(AGX_SK_DRAW_PSUAV_BAD);
            if (once(s, LG_PSUAV))
                slog(s, "d3d11 draw: pixel RW texture u%u is %s: draws skipped (CAPIMPL5)", (unsigned)ireg[k], why);
            return 1;
        }
    }
    if (n <= 0 && ni <= 0 && nrt == 0 && !has_dsv) {      /* CAPIMPL4 P2: a pass without attachments is built for a pixel program with UAVs only (it writes nothing else) */
        agx_skip_note(AGX_SK_DRAW_NO_TARGET);
        return 1;
    }
    for (k = 0; k < (uint32_t)n; k++) {
        const agx_d11_view *v = (reg[k] & 0x80u) ? st->srv[AGX_D11_S_PS][reg[k] & 0x7fu] : reg[k] < AGX_D11_NUAV ? st->uav_ps[reg[k]] : NULL;   /* S5W1: 0x80 | t = a pixel buffer SRV */

        if (!agx_d11_view_ident(v) || !v->d.is_buffer || slot[k] < (ni > 0 ? 2u + AGX3_PS_IMG_CELLS - AGX3_PSF_DROPS(agx_front_pso_ps_imgf(s->front, s->cur_pso)) : 2u) ||   /* PSTBUF (UAVCS, rasteriser-ordered-views): a store-only RW texture window drops a cell (record uses pcells too) */
             slot[k] >= 2u + AGX_CBV_NB) {
            agx_skip_note(AGX_SK_DRAW_PSUAV_BAD);
            if (once(s, LG_PSUAV))
                slog(s, "d3d11 draw: pixel UAV u%u is %s: draws skipped (PSUAV serves buffer views)", (unsigned)reg[k], !v ? "not bound" : !v->d.is_buffer ? "a texture view (RW textures in a pixel shader are open, PSUAV.md)" : "not served");
            return 1;
        }
    }
    return 0;
}

/* CAPIMPL5: the RW texture view of element k as gen1's D5 block takes it (agx_gen1_psuav_tex_d5: one 2-D level, GPU-tiled; a compressed target allocation carries its tag plane behind the data).
 * NULL, or why it is not served */
static const char *psimg_of(const agx_d11_view *v, uint32_t k, uint32_t form, agx_psimg *t)
{
    const agx_d11_ident *id = agx_d11_view_ident(v);
    const agx_d11_res *r = v ? v->res : NULL;
    const agx_gen1_rtfmt *rf;
    agx_gen1_rtsize rs;

    if (!id || !r)
        return "not bound";
    if (v->d.is_buffer)
        return "a buffer view (the program declares a RW texture)";
    if (r->dim != AGX_D11_DIM_TEX2D || r->mips > 1u || r->array > 1u || r->samples > 1u || v->d.mip || v->d.first_slice || v->d.is_array)
        return "not a one-level, one-slice 2-D texture (the captured form, g4_psuav_tex)";
    if (id->gpu_class != AGX_D11_GPU_FULL || id->msaa || id->rtview || id->zshape || id->l3d || id->uavtex || id->linrt)
        return "an allocation of another form (memory-only, multisample, rtview, depth, linear UAV texture or linear target): only GPU-tiled one-level textures are served";
    memset(t, 0, sizeof *t);
    t->k = k;
    t->dxgi = view_dxgi(v);
    t->width = r->width;
    t->height = r->height;
    t->base_va = id->va;
    if (id->tiled)
        return NULL;                                          /* GG2C3: GPU-tiled, uncompressed */
    if (form & AGX3_PSF_ATOMIC)                               /* G7IMPLB2 P3 (g7_psuav_cmpx C): a texture with atomic ops is allocated uncompressed (states without w1 b29 / w3 b31 / the tag word) */
        return "a compressed allocation under image atomics (the texture must be uncompressed: GPU-tiled)";
    if (id->layout != AGX_LAYOUT_COMPRESSED || !(rf = agx_gen1_rt_format(r->dxgi_format)) || agx_gen1_rt_size(rf, r->width, r->height, &rs) != 0)
        return "not a compressed target allocation of a generator format";
    t->tag_va = id->va + rs.data;                             /* the tag plane behind the data plane (the target allocation's layout) */
    return NULL;
}

/* PSBUFSZ (UAV2-DECODE finding 5): the size table of the pixel program (agx3c binding classes 12 / 13): one 16-byte entry per queried buffer view, word 0 = the view's bytes (raw / structured) or elements (typed; the
 * same rule as the compute size table, cd_dims).  It travels as an internal DEFAULT constant buffer updated like an app's UpdateSubresource (ordered against the draws before it), bound as the pixel CBV b<cell>
 * that the program does not read.  1 = the draw is skipped (no table buffer), 0 = ok, -1 = a flush restarted the predraw. */
static uint32_t view_typed_fmt(const agx_d11_view *v);
static uint32_t psbufsz_word(const agx_d11_view *v, int ssbo_q)
{
    const agx_d11_ident *id = agx_d11_view_ident(v);
    uint32_t eb;
    uint64_t off, sz;

    if (!id || !v->d.is_buffer)
        return 0;
    eb = v->d.elem_bytes ? v->d.elem_bytes : 4u;
    off = (uint64_t)v->d.first_elem * eb;
    sz = v->d.num_elem ? (uint64_t)v->d.num_elem * eb : (id->size > off ? id->size - off : 0);
    /* UAVCS C3 (PSBUFSZ2): the query kind decides, not the view: a typed query (image size / txs) takes elements, a raw / structured one bytes */
    return (uint32_t)(ssbo_q ? sz : sz / eb);
}
static int psbufsz_record(agx_d11_ctx *c, agx_d11_sdev *s, uint32_t lid, uint32_t *cells)
{
    agx_d11_state *st = &c->st;
    uint32_t cell = 0, w[16] = { 0 }, e;
    uint8_t key[4] = { 0 };
    const int nb = agx_front_pso_ps_bufsz(s->front, s->cur_pso, &cell, key);

    if (nb <= 0)
        return 0;
    for (e = 0; e < (uint32_t)nb && e < 4u; e++)
        {
        const uint32_t kk = key[e] & 0x7fu;

        w[4u * e] = psbufsz_word(kk < 16u ? st->srv[AGX_D11_S_PS][kk] : kk - 16u < AGX_D11_NUAV ? st->uav_ps[kk - 16u] : NULL, (key[e] & 0x80u) != 0);
    }
    if (!st->bsz_res)
        return 0;                                 /* psuav_check made it: not reached */
    if (agx_d11_update(c->d11, st->bsz_res, 0, NULL, w, 0, 0, 0) != 0 && once(s, LG_PSUAV))
        slog(s, "d3d11 draw: PSBUFSZ: the size table could not be updated: the draw reads the previous sizes");
    touch_ident(c, st->bsz_res->cur, AGX_D11_A_GR);
    LISTCHK(lid);
    agx_flist_set_cbv(&c->list, cell < 2u ? AGX_CBV_PS(cell) : AGX_CBV_PSX(cell), st->bsz_res->cur->va, (uint32_t)sizeof w);
    *cells |= 1u << cell;
    return 0;
}

/* records the UAV VAs into their pixel CBV cells, touches them GW; *cells = the mask of cells used (they are sent again by the next draw); -1 = a touch flushed the list (restart the predraw) */
static int psuav_record(agx_d11_ctx *c, agx_d11_sdev *s, uint32_t lid, uint32_t *cells)
{
    agx_d11_state *st = &c->st;
    uint8_t reg[8], slot[8];
    uint32_t flags = 0, k;
    const int n = agx_front_pso_ps_uavs(s->front, s->cur_pso, reg, slot, &flags);

    uint8_t ireg[8];
    const int ni = agx_front_pso_ps_imgs(s->front, s->cur_pso, ireg);

    *cells = 0;
    {
        const int br = psbufsz_record(c, s, lid, cells);

        if (br)
            return br;
    }
    for (k = 0; k < (uint32_t)(ni > 0 ? ni : 0); k++) {       /* CAPIMPL5: the RW textures (psuav_check served each) */
        agx_psimg t;

        if (psimg_of(st->uav_ps[ireg[k]], k, agx_front_pso_ps_imgf(s->front, s->cur_pso), &t))
            return 1;
        touch_ident(c, agx_d11_view_ident(st->uav_ps[ireg[k]]), AGX_D11_A_GW);
        LISTCHK(lid);
        agx_flist_set_psimg(&c->list, &t);
    }
    for (k = 0; k < (uint32_t)n; k++) {
        agx_d11_view *v = (reg[k] & 0x80u) ? st->srv[AGX_D11_S_PS][reg[k] & 0x7fu] : st->uav_ps[reg[k]];
        agx_d11_ident *id = agx_d11_view_ident(v);
        const uint32_t m = slot[k] - 2u, eb = v->d.elem_bytes ? v->d.elem_bytes : 4u;
        const uint64_t off = (uint64_t)v->d.first_elem * eb, sz = v->d.num_elem ? (uint64_t)v->d.num_elem * eb : (id->size > off ? id->size - off : 0);

        touch_ident(c, id, (reg[k] & 0x80u) ? AGX_D11_A_GR : AGX_D11_A_GW);      /* S5W1: a buffer SRV is only read */
        LISTCHK(lid);
        agx_flist_set_cbv(&c->list, m < 2u ? AGX_CBV_PS(m) : AGX_CBV_PSX(m), id->va + off, (uint32_t)sz);
        *cells |= 1u << m;
    }
    return 0;
}

/* PSIMGRO (UAV2-DECODE 2.5): a read-only RW texture of the pixel program compiled as the ordinary pixel texture t<treg> (agx3c binding class 11, Apple's own form for it): the UAV's resource is bound there as an
 * SRV view built from the UAV view (one level, the UAV's slices as the array shape: an SRV desc names them, a UAV desc does not).  The synthetic view stands in the app's SRV slot only while the pipeline has such
 * a texture; the app's own view comes back at the next draw (an app's own bind in between wins).  Runs at the start of the predraw: the later gathers see an ordinary SRV, no UAV pass is built. */
static void psro_sync(agx_d11_ctx *c, agx_d11_sdev *s)
{
    agx_d11_state *st = &c->st;
    uint8_t ureg[8], treg[8];
    uint32_t k;
    int n;

    for (k = 0; k < 8u; k++)
        if (st->ro_t[k]) {
            const uint32_t t = (uint32_t)st->ro_t[k] - 1u;

            if (st->srv[AGX_D11_S_PS][t] == st->ro_view[k]) {
                st->srv[AGX_D11_S_PS][t] = st->ro_saved[k];
                st->srv_dirty[AGX_D11_S_PS][t >> 5] |= 1u << (t & 31u);
            }
            st->ro_t[k] = 0;
        }
    n = agx_front_pso_ps_roimgs(s->front, s->cur_pso, ureg, treg);
    for (k = 0; k < (uint32_t)(n > 0 ? n : 0); k++) {
        const uint32_t t = treg[k];
        const agx_d11_view *uv = ureg[k] < AGX_D11_NUAV ? st->uav_ps[ureg[k]] : NULL;
        agx_d11_view_desc vd;

        if (t >= AGX_D11_NSRV)
            continue;
        if (once(s, LG_PSUAV))
            slog(s, "d3d11 draw: PSIMGRO: pixel RW texture u%u is the pixel texture t%u (%s)", (unsigned)ureg[k], (unsigned)t, uv && uv->res ? "bound" : "not bound");
        st->ro_saved[k] = st->srv[AGX_D11_S_PS][t];
        st->ro_t[k] = (uint16_t)(t + 1u);
        if (!uv || !uv->res || uv->d.kind != AGX_D11_VK_UAV || uv->d.is_buffer) {
            st->srv[AGX_D11_S_PS][t] = NULL;                  /* an unbound UAV reads zeros */
        } else {
            vd = uv->d;
            vd.kind = AGX_D11_VK_SRV;
            vd.mip = 0;
            vd.nmips = 1;
            vd.vdim = AGX_D11_DIM_TEX2D;
            vd.is_array = vd.nslices > 1u;
            if (!st->ro_view[k])
                st->ro_view[k] = (agx_d11_view *)calloc(1, sizeof(agx_d11_view));
            if (!st->ro_view[k]) {
                st->srv[AGX_D11_S_PS][t] = NULL;
                continue;
            }
            agx_d11_view_init(st->ro_view[k], uv->res, &vd);
            st->srv[AGX_D11_S_PS][t] = st->ro_view[k];
        }
        st->srv_dirty[AGX_D11_S_PS][t >> 5] |= 1u << (t & 31u);
    }
}

static int predraw_once(agx_d11_ctx *c, agx_d11_sdev *s, int is_indexed)
{
    agx_d11_state *st = &c->st;
    const uint32_t lid = c->list_id;
    agx_flist *l = &c->list;
    agx_target rt[AGX_D11_NRTV];
    const agx_target *dsv = NULL;
    uint32_t i, stg, nrt = 0, nslot = 0, slotfmt[8] = { 0 };
    agx_d11_view *rtvd[8] = { 0 };
    agx_d11_sobj *vs = (agx_d11_sobj *)st->vs, *ps = (agx_d11_sobj *)st->ps;

    memset(rt, 0, sizeof rt);
    /* GG4SPEC R.5: an adjacency or patch topology with no geometry / tessellation stage (none exists in this driver yet: GG6) is a clean skip of the draw, not a refused list.  D3D_PRIMITIVE_TOPOLOGY: 10..13 adjacency, 33..64 patch lists */
    if (((st->topology >= 10u && st->topology <= 13u) || (st->topology >= 33u && st->topology <= 64u))) {
        agx_skip_note(AGX_SK_DRAW_ADJ_NOGS);
        if (once(s, LG_ADJ))
            slog(s, "d3d11 draw: %s without a geometry shader: draws skipped", st->topology <= 13u ? "adjacency topology" : "patch list without HS / DS");
        return 1;
    }
    /* LEDGER1: a NULL pixel shader with colour targets and a depth view bound writes no colour (D3D11), only depth / stencil: the draw is a depth-only draw of the ZONLY class, its pass gets the
     * depth view alone (the colour targets keep their contents: nothing in this pass writes them) */
    const int zdraw = vs && !ps && st->nrtv != 0 && st->dsv;

    if (!vs || (!ps && !zdraw && !(st->nrtv == 0 && st->dsv))) {   /* GG2SPEC A.2 item 2: with the ZONLY bit, no pixel shader and no render target is a depth-only draw; a NULL pixel shader with a render target bound stays a skip */
        if (vs)
            agx_skip_note_why(AGX_SK_DRAW_NOPS, !st->dsv ? "no depth view: writes nothing" : st->nrtv ? "rt and dsv bound: bit LEDGER1" : "dsv only: bit ZONLY");
        else
            agx_skip_note(AGX_SK_DRAW_NOVS);
        if (once(s, vs ? LG_NOPS : LG_NOVS))
            slog(s, "d3d11 draw: no %s shader bound: draws skipped", vs ? "pixel" : "vertex");
        return 1;
    }
    if (memonly_any_draw(c, s))
        return 1;
    for (stg = 0; stg < 2u; stg++) {                          /* constant buffers beyond the IR (F8): BINDLIM: b14+ (none: D3D11 has b0..b13) */
        uint32_t lim = AGX_CBV_NB;

        for (i = lim; i < AGX_D11_NCB; i++)
            if (st->cb[stg][i].res && st->cb[stg][i].res->cur) {
                agx_skip_note(AGX_SK_DRAW_CB_HIGH);
                if (!(s->cb_logged[stg] & (1u << i))) {
                    s->cb_logged[stg] |= 1u << i;
                    slog(s, "d3d11 draw: %s constant buffer b%u is beyond the IR limit (vertex b0..b2, pixel b0..b1): draws using it are skipped", stg == AGX_D11_S_VS ? "vertex" : "pixel", (unsigned)i);
                }
                return 1;
            }
    }
    for (i = 0; !(agx_gg_bits() & AGX_GG_CAPIMPL) && i < AGX_D11_NSRV; i++)      /* CAPIMPL2: vertex SRVs are gathered by the pipeline's vertex map below */
        if (st->srv[AGX_D11_S_VS][i] && st->srv[AGX_D11_S_VS][i]->res) {
            agx_skip_note(AGX_SK_DRAW_VS_SRV);
            if (once(s, LG_VSSRV))
                slog(s, "d3d11 draw: a vertex-stage SRV is bound (t%u): the IR has no vertex-stage textures, draws skipped", (unsigned)i);
            return 1;
        }
    if (h5_check(c, s))
        return 1;
    /* render targets resolve first: the PSO key needs their formats */
    for (i = 0; i < (zdraw ? 0u : st->nrtv); i++) {
        const agx_target *t = agx_d11_view_target(st->rtv[i]);

        if (!t && !st->rtv[i]) {      /* GG3R R.2: a NULL slot of OMSetRenderTargets: the pipeline key keeps the gap (format 0), the pass gets the bound targets densely */
            slotfmt[i] = 0;
            nslot = i + 1;
            continue;
        }
        if (!t) {
            agx_skip_note(AGX_SK_DRAW_RT_UNRES);
            if (once(s, LG_HOLE))
                slog(s, "d3d11 draw: render target %u is unbound or cannot be resolved: draws skipped", (unsigned)i);
            return 1;
        }
        rt[nrt] = *t;
        rtvd[nrt] = st->rtv[i];
        slotfmt[i] = t->dxgi_format;
        nslot = i + 1;
        nrt++;
    }
    if (st->dsv) {
        dsv = agx_d11_view_target(st->dsv);
        if (!dsv) {
            agx_skip_note(AGX_SK_DRAW_DS_UNRES);
            if (once(s, LG_HOLE))
                slog(s, "d3d11 draw: the depth view cannot be resolved: draws skipped");
            return 1;
        }
    }
    if (!nrt && !dsv && !(ps)) {   /* CAPIMPL4 P2: with PSUAV, psuav_check decides (a pixel program with UAVs draws without attachments) */
        agx_skip_note(AGX_SK_DRAW_NO_TARGET);
        return 1;
    }
    const int rt_send = (st->dirty & AGX_D11_D_RT) || zdraw != s->zdraw;   /* LEDGER1: the pass's target set follows the depth-only form, not only the bindings */

    if ((st->dirty & (AGX_D11_D_PSO | AGX_D11_D_RT | AGX_D11_D_TOPO)) || !s->cur_valid || zdraw != s->zdraw) {
        s->cur_pso = pso_resolve(c, s, slotfmt, nslot, dsv, nrt && rt[0].ms.samples > 1 ? rt[0].ms.samples : 0);
        s->cur_valid = 1;
    }
    if (!s->cur_pso)
        return 1;
    psro_sync(c, s);                          /* PSIMGRO: the pipeline (and so its read-only RW textures) is known only now */
    if (is_indexed && !st->ib.res)
        return 1;
    if (psuav_check(c, s, nrt, dsv != NULL))
        return 1;
    /* ---- record: every group touches its identities first (a flush there restarts the predraw) ---- */
    if ((st->dirty & AGX_D11_D_PSO) || s->emitted_pso != s->cur_pso) {
        agx_flist_set_pipeline(l, s->cur_pso);
        s->emitted_pso = s->cur_pso;
    }
    if (rt_send) {
        s->zdraw = zdraw;
        uint8_t fresh_rt[AGX_SCENE_MAX_RT] = {0};

        for (i = 0; i < nrt; i++) {
            agx_d11_ident *rid = agx_d11_view_ident(rtvd[i]);

            fresh_rt[i] = rid && !rid->gpu_touched && rt[i].ms.samples <= 1u;
            c->rtbind_nomark = 1u;
            touch_ident(c, rid, AGX_D11_A_GW);
            c->rtbind_nomark = 0;
            LISTCHK(lid);
        }
        for (i = 0; i < nrt; i++) {     /* LOADZERO: no flush happened (LISTCHK): the first bind consumes the fresh state */
            agx_d11_ident *rid = agx_d11_view_ident(rtvd[i]);

            rt[i].fresh = fresh_rt[i];
            if (rid)
                rid->gpu_touched = 1;
        }
        if (dsv) {
            touch_ident(c, agx_d11_view_ident(st->dsv), AGX_D11_A_GW);
            LISTCHK(lid);
        }
        agx_flist_set_render_targets(l, nrt, rt, dsv);
    }
    if (st->vb_dirty) {
        uint32_t k = 0;

        while (k < AGX_D11_NVB) {
            agx_vertex_buffer vb[AGX_D11_NVB];
            uint32_t run = 0, start;

            /* a slot is sent when it is dirty, and, in a fresh list, only when it holds a buffer (an unbound slot is the list's default) */
            if (!(st->vb_dirty & (1u << k)) || (s->fresh && !st->vb[k].res)) {
                k++;
                continue;
            }
            start = k;
            while (k < AGX_D11_NVB && (st->vb_dirty & (1u << k)) && !(s->fresh && !st->vb[k].res)) {
                agx_d11_ident *id = st->vb[k].res ? st->vb[k].res->cur : NULL;

                memset(&vb[run], 0, sizeof vb[run]);
                vb[run].slot = k;
                if (id) {
                    uint64_t off = st->vb[k].offset;

                    touch_ident(c, id, AGX_D11_A_GR);
                    LISTCHK(lid);
                    vb[run].gpu_va = id->va + off;
                    vb[run].size_bytes = (uint32_t)(id->size > off ? id->size - off : 0);
                    vb[run].stride_bytes = st->vb[k].stride;
                }
                run++;
                k++;
            }
            agx_flist_set_vertex_buffers(l, start, run, vb);
        }
    }
    if ((st->dirty & AGX_D11_D_IB) && st->ib.res && st->ib.res->cur) {
        agx_d11_ident *id = st->ib.res->cur;
        uint64_t off = st->ib.offset;

        touch_ident(c, id, AGX_D11_A_GR);
        LISTCHK(lid);
        agx_flist_set_index_buffer(l, id->va + off, (uint32_t)(id->size > off ? id->size - off : 0), st->ib.format);
    }
    uint8_t psimg_reg[8];
    const int psimg = agx_front_pso_ps_imgs(s->front, s->cur_pso, psimg_reg) > 0;   /* CAPIMPL5: CBV b<k> in cell k + 2 (agx3_binding.h AGX3_PS_IMG_*) */
    const uint32_t pcells = AGX3_PS_IMG_CELLS - AGX3_PSF_DROPS(agx_front_pso_ps_imgf(s->front, s->cur_pso));   /* G7IMPLB2: one cell less per dropped pair */

    if (psimg)
        st->cb_dirty[AGX_D11_S_PS] = 0x3fffu;                  /* every pixel CBV goes to its moved cell (and back with the next draw, below) */
    for (stg = 0; stg < 2u; stg++) {                          /* VS b0..b2, PS b0..b1 (BINDLIM: b0..b13, the new cells with the AGX_CBV_VSX / PSX codes) */
        const uint32_t olim = stg == AGX_D11_S_VS ? 3u : 2u;      /* b0..b2 / b0..b1 keep the old cell codes, the rest AGX_CBV_VSX / PSX */
        uint32_t lim = AGX_CBV_NB, k;

        if (stg == AGX_D11_S_PS && psimg && lim > AGX_CBV_NB - pcells)
            lim = AGX_CBV_NB - pcells;

        for (k = 0; k < lim; k++) {
            agx_d11_ident *id;
            uint64_t va = 0;
            uint32_t size = 0;

            if (!(st->cb_dirty[stg] & (1u << k)))
                continue;
            id = st->cb[stg][k].res ? st->cb[stg][k].res->cur : NULL;
            if (id) {
                touch_ident(c, id, AGX_D11_A_GR);
                LISTCHK(lid);
                cbv_range(st, stg, k, id, &va, &size);
            } else if (s->fresh)
                continue;
            if (stg == AGX_D11_S_PS && psimg)
                agx_flist_set_cbv(l, k + pcells < 2u ? AGX_CBV_PS(k + pcells) : AGX_CBV_PSX(k + pcells), va, size);
            else
                agx_flist_set_cbv(l, k < olim ? (stg == AGX_D11_S_VS ? AGX_CBV_VS(k) : AGX_CBV_PS(k)) : (stg == AGX_D11_S_VS ? AGX_CBV_VSX(k) : AGX_CBV_PSX(k)), va, size);
        }
    }
    uint32_t uav_cells = 0;

    if (psuav_record(c, s, lid, &uav_cells))
        return -1;
    /* 146: a pipeline whose pixel program provably samples nothing records no pixel SRVs / samplers: a stale t0 left bound by an earlier draw would make the pass textured (class texture) and a depth pass
     * with it has no program pack (D3D11 keeps bindings until they are replaced).  The dirty bits stay set: the first draw of a pipeline that samples sends them. */
    const int ps_samples = agx_front_pso_ps_samples(s->front, s->cur_pso);
    uint32_t keep_srv[AGX_D11_NSRV / 32u] = { 0 }, keep_smp = 0;

    uint8_t bl_t[AGX_CL_MAX_TEX], bl_s[AGX_CL_MAX_TEX];
    uint32_t bl_nt = 0, bl_ns = 0;
    const int bl = agx_front_pso_ps_texmap(s->front, s->cur_pso, bl_t, &bl_nt, bl_s, &bl_ns);

    if (!bl && s->bl_pso) {                                    /* BINDLIM: the arrays hold another pipeline's gather: every register is sent again in register order */
        memset(st->srv_dirty[AGX_D11_S_PS], 0xff, sizeof st->srv_dirty[AGX_D11_S_PS]);
        st->smp_dirty[AGX_D11_S_PS] = 0xffffu;
        s->bl_pso = 0;
    }
    if (bl) {
        /* BINDLIM: element k of the pixel texture / sampler arrays = register bl_t[k] / bl_s[k] of the program's dense map (agx3c, Apple's form): t0..t127, s0..s15, at most 16 of each.
         * A new map sends every element; with the same map only the elements whose register changed. */
        const int remap = s->bl_pso != s->cur_pso;
        uint32_t k;

        for (k = 0; k < bl_nt; k++) {
            const uint32_t r = bl_t[k];
            agx_d11_view *v = st->srv[AGX_D11_S_PS][r];
            agx_d11_ident *id = agx_d11_view_ident(v);
            const agx_srv *sv = NULL;
            agx_srv z;

            if (!remap && !(st->srv_dirty[AGX_D11_S_PS][r >> 5] & (1u << (r & 31u))))
                continue;
            if (id) {
                touch_ident(c, id, AGX_D11_A_GR);
                LISTCHK(lid);
                sv = agx_d11_view_srv(v);
                if (!sv && once(s, LG_SRVBAD))
                    slog(s, "d3d11 draw: pixel SRV t%u (format %u%s) has no GPU form: bound as a null view (reads zeros)", (unsigned)r, (unsigned)v->d.format, v->d.is_buffer ? ", buffer view" : "");
            } else if (s->fresh && !remap)
                continue;
            if (!sv) {
                memset(&z, 0, sizeof z);
                z.null_view = 1;
                z.mip_levels = 1;
                z.swizzle = SWZ_IDENTITY;
                sv = &z;
            }
            agx_flist_set_srv_reg(l, 0, k, sv);
        }
        for (k = 0; k < bl_ns; k++) {
            const uint32_t r = bl_s[k];
            agx_d11_sobj *sm = (agx_d11_sobj *)st->smp[AGX_D11_S_PS][r];

            if ((remap || (st->smp_dirty[AGX_D11_S_PS] & (1u << r))) && sm)
                agx_flist_set_sampler_reg(l, 0, k, &sm->u.smp);
        }
        s->bl_pso = s->cur_pso;
    }
    {   /* CAPIMPL2 (g4_vtex_* C): element k of the vertex program's arrays = t / s register of its dense map; every element is sent with each draw (one D0 array set per pass, the generator refuses a change) */
        uint8_t vt[AGX_CL_MAX_TEX], vsr[AGX_CL_MAX_TEX];
        uint32_t vnt = 0, vns = 0, k;

        if ((agx_gg_bits() & AGX_GG_CAPIMPL) && agx_front_pso_vs_texmap(s->front, s->cur_pso, vt, &vnt, vsr, &vns)) {
            for (k = 0; k < vnt; k++) {
                agx_d11_view *v = st->srv[AGX_D11_S_VS][vt[k]];
                agx_d11_ident *id = agx_d11_view_ident(v);
                const agx_srv *sv = NULL;
                agx_srv z;

                if (id) {
                    touch_ident(c, id, AGX_D11_A_GR);
                    LISTCHK(lid);
                    sv = agx_d11_view_srv(v);
                }
                if (!sv) {
                    memset(&z, 0, sizeof z);
                    z.null_view = 1;
                    z.mip_levels = 1;
                    z.swizzle = SWZ_IDENTITY;
                    sv = &z;
                }
                agx_flist_set_vs_srv(l, k, sv);
            }
            for (k = 0; k < vns; k++) {
                agx_d11_sobj *sm = (agx_d11_sobj *)st->smp[AGX_D11_S_VS][vsr[k]];

                if (sm)
                    agx_flist_set_vs_sampler(l, k, &sm->u.smp);
            }
        }
    }
    for (i = 0; !bl && i < agx_cl_tex_limit(); i++) {          /* PS t0..t15 / s0..s15 (t63 with AGX_GG_HIRES; D3D11 has s0..s15 only) */
        agx_d11_view *v = st->srv[AGX_D11_S_PS][i];
        agx_d11_sobj *sm = i < AGX_D11_NSMP ? (agx_d11_sobj *)st->smp[AGX_D11_S_PS][i] : NULL;

        if (!ps_samples) {
            keep_srv[i >> 5] |= st->srv_dirty[AGX_D11_S_PS][i >> 5] & (1u << (i & 31u));
            if (i < AGX_D11_NSMP)
                keep_smp |= st->smp_dirty[AGX_D11_S_PS] & (1u << i);
            continue;
        }
        if (st->srv_dirty[AGX_D11_S_PS][i >> 5] & (1u << (i & 31u))) {
            agx_d11_ident *id = agx_d11_view_ident(v);

            if (id) {
                const agx_srv *sv;

                touch_ident(c, id, AGX_D11_A_GR);
                LISTCHK(lid);
                sv = agx_d11_view_srv(v);
                if (sv) {
                    agx_flist_set_srv_reg(l, 0, i, sv);
                } else {                 /* round 26: a view the GPU cannot read is sampled as zeros (was: nothing bound, the register kept an earlier view: a silent miscompute) */
                    agx_srv z;

                    if (once(s, LG_SRVBAD))
                        slog(s, "d3d11 draw: pixel SRV t%u (format %u%s) has no GPU form: bound as a null view (reads zeros)", (unsigned)i, (unsigned)v->d.format, v->d.is_buffer ? ", buffer view" : "");
                    memset(&z, 0, sizeof z);
                    z.null_view = 1;
                    z.mip_levels = 1;
                    z.swizzle = SWZ_IDENTITY;
                    agx_flist_set_srv_reg(l, 0, i, &z);
                }
            } else if (!s->fresh) {
                agx_srv z;

                memset(&z, 0, sizeof z);
                z.null_view = 1;
                z.mip_levels = 1;
                z.swizzle = SWZ_IDENTITY;
                agx_flist_set_srv_reg(l, 0, i, &z);
            }
        }
        if (i < AGX_D11_NSMP && (st->smp_dirty[AGX_D11_S_PS] & (1u << i)) && sm)
            agx_flist_set_sampler_reg(l, 0, i, &sm->u.smp);
    }
    for (i = agx_cl_tex_limit(); !bl && i < AGX_D11_NSRV; i++)
        if (st->srv[AGX_D11_S_PS][i] && st->srv[AGX_D11_S_PS][i]->res) {
            agx_skip_note(AGX_SK_DRAW_SRV_HIGH);
            if (once(s, LG_SRVHI))
                slog(s, "d3d11 draw: pixel SRV t%u is beyond t15 (the IR limit): ignored", (unsigned)i);
        }
    if ((st->dirty & AGX_D11_D_VP) && st->nvp)
        agx_flist_set_viewports(l, st->nvp, st->vp);
    if ((st->dirty & AGX_D11_D_SC) && st->nsc)
        agx_flist_set_scissors(l, st->nsc, st->sc);
    if (st->dirty & AGX_D11_D_BF)
        agx_flist_set_blend_factor(l, st->blend_factor);
    if (st->dirty & AGX_D11_D_SREF)
        agx_flist_set_stencil_ref(l, st->stencil_ref);
    agx_d11_occl_commit(c, l);
    if (st->dirty & AGX_D11_D_TOPO)
        agx_flist_set_topology(l, topo_core(st->topology));
    /* all recorded without a flush: the bits of the graphics classes are consumed */
    st->dirty = 0;
    st->vb_dirty = 0;
    st->cb_dirty[AGX_D11_S_VS] = st->cb_dirty[AGX_D11_S_PS] = 0;
    st->cb_dirty[AGX_D11_S_PS] = uav_cells | (psimg ? 0x3fffu : 0u);   /* PSUAV: a cell that carried a UAV this draw is sent again (the CBV bound there, or 0) by the next draw; CAPIMPL5: after moved cells every pixel CBV goes back to its own */
    for (i = 0; i < AGX_D11_NSRV / 32u; i++)
        st->srv_dirty[AGX_D11_S_PS][i] = keep_srv[i];
    st->smp_dirty[AGX_D11_S_PS] = keep_smp;
    s->fresh = 0;                                              /* the list now knows the state: from here a NULL slot is a real unbind */
    return 0;
}

int agx_d11_predraw(agx_d11_ctx *c, int is_indexed)
{
    agx_d11_sdev *s = c ? c->sdev : NULL;
    int attempt;

    if (!s)
        return 1;
    for (attempt = 0; attempt < 4; attempt++) {
        int rc;

        agx_d11_set_kind(c, AGX_D11_KIND_RENDER);              /* may flush (H4) */
        if (s->list_seen != c->list_id) {                      /* a new core list knows no state (N2.3 step 4): everything is sent again */
            agx_d11_state_dirty_all(&c->st);
            s->list_seen = c->list_id;
            s->emitted_pso = 0;
            s->bl_pso = 0;
            s->fresh = 1;
        }
        rc = predraw_once(c, s, is_indexed);
        if (rc >= 0) {
            if (rc) {
                c->skipped_draws++;
                s->st.skipped++;
            }
            return rc;
        }
    }
    c->skipped_draws++;
    s->st.skipped++;
    return 1;
}

/* ---------------- GG6SPEC 5.1 (GG6F): emulated stages in split mode ---------------- */

static int cd_sig_get(agx_d11_sdev *s);
static void cd_buffer(agx_cd_desc *d, uint32_t cls, const agx_d11_view *v, agx_d11_ident *id);
static void cd_texture(agx_cd_desc *d, uint32_t cls, const agx_d11_view *v, agx_d11_ident *id);

int agx_d11_prerast_bound(const agx_d11_ctx *c)
{
    const agx_d11_state *st = &c->st;

    return st->gs || st->hs || st->ds;           /* CRASH193: bound SO targets without a GS object are inactive in D3D11 (SO is a GS-object feature): a plain draw; the VS + SO shape needs the code-less GS object (stage object, not NULL) */
}

static uint32_t sig_regs(const agx_dxbc_sig_entry *e, uint32_t n)
{
    uint32_t i, m = 0;

    for (i = 0; i < n; i++)
        if (e[i].reg + 1u > m && e[i].reg < 32u)
            m = e[i].reg + 1u;
    return m;
}

/* GEOMISC: a GS that declares output streams > 0 has several signature elements on one register (one per stream); the converter gives every element its own record cell
 * (1 + element index in signature order, g8 SO-statistics host test), so the cell count and the SO entries' cells count ELEMENTS, not registers (unchanged when no stream > 0 is declared) */
static uint32_t sig_multi_stream(const agx_dxbc_sig_entry *e, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        if (e[i].stream > 0u)
            return 1;
    return 0;
}

/* GEO3 (PTVS0): SV_ClipDistance / SV_CullDistance components of a DS / GS output signature become record cells after the register cells (ceil4(nclip) + ceil4(ncull) of them);
 * 0 / 0 without the bit, with several streams, or when more than 8 components */
static void sig_clip(const agx_dxbc_sig_entry *e, uint32_t ne, uint32_t *ncl, uint32_t *ncu)
{
    uint32_t i, m, n;

    *ncl = *ncu = 0;
    if (sig_multi_stream(e, ne))
        return;
    for (i = 0; i < ne; i++) {
        if (e[i].system_value != 2u && e[i].system_value != 3u)
            continue;
        m = e[i].mask;
        n = (m & 1u) + (m >> 1 & 1u) + (m >> 2 & 1u) + (m >> 3 & 1u);
        if (e[i].system_value == 2u)
            *ncl += n;
        else
            *ncu += n;
    }
    if (*ncl + *ncu > 8u)
        *ncl = *ncu = 0;
}

static void stage_clip(const agx_d11_stage *st, uint32_t *ncl, uint32_t *ncu)
{
    *ncl = *ncu = 0;
    if (st)
        sig_clip(st->out, st->nout, ncl, ncu);
}

static uint32_t clip_cells(uint32_t ncl, uint32_t ncu)
{
    return (ncl + 3u) / 4u + (ncu + 3u) / 4u;
}

/* CLIPGS (vkd3d clip-cull-distance-1 :579): SV_ClipDistance / SV_CullDistance components of a GS INPUT signature become VS_CS record cells after the register cells (the same layout as the GS output
 * records, agx3c rec_clip_cell); 0 / 0 without the bit */
static void gs_in_clip(const agx_d11_stage *gs, uint32_t *ncl, uint32_t *ncu)
{
    *ncl = *ncu = 0;
    if (gs && (agx_gg_bits() & AGX_GG_CLIPGS))
        sig_clip(gs->in, gs->nin, ncl, ncu);
}

/* GEO4 (VPARRAY): 1 when the GS output signature has SV_ViewportArrayIndex (D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX = 5): the records get one more cell, the LAST (after the clip / cull cells), holding the index as a uint
 * (agx3c_key.rec_vp); needs PTVS0 (the passthrough vertex program that reads the cell), one stream, no more than 8 cells in all */
static uint32_t stage_vpidx(const agx_d11_stage *st)
{
    uint32_t i;

    if (!st || sig_multi_stream(st->out, st->nout))
        return 0;
    for (i = 0; i < st->nout; i++)
        if (st->out[i].system_value == 5u)
            return 1;
    return 0;
}

/* the register cells of a signature without the viewport-index element (its register carries no data cell: the index has its own last cell) */
static uint32_t sig_regs_novp(const agx_dxbc_sig_entry *e, uint32_t n)
{
    uint32_t i, m = 0;

    for (i = 0; i < n; i++)
        if (e[i].system_value != 5u && e[i].reg + 1u > m && e[i].reg < 32u)
            m = e[i].reg + 1u;
    return m;
}

static uint32_t gs_cells_out(const agx_d11_stage *gs)
{
    uint32_t ncl, ncu;

    stage_clip(gs, &ncl, &ncu);
    if (stage_vpidx(gs))
        return 1u + sig_regs_novp(gs->out, gs->nout) + clip_cells(ncl, ncu) + 1u;
    return sig_multi_stream(gs->out, gs->nout) ? 1u + gs->nout : 1u + sig_regs(gs->out, gs->nout) + clip_cells(ncl, ncu);
}

/* the record cell of an SO entry (stream, register); pos_reg = register of SV_Position or 0xff */
static uint32_t gs_so_cell(const agx_d11_stage *gs, const agx_d11_so_ent *t, uint32_t pos_reg)
{
    uint32_t i;

    if (sig_multi_stream(gs->out, gs->nout)) {
        for (i = 0; i < gs->nout; i++)
            if (gs->out[i].reg == t->reg && gs->out[i].stream == t->stream)
                return gs->out[i].system_value == 1u ? 0u : 1u + i;
    }
    return t->reg == pos_reg ? 0u : 1u + t->reg;
}

static int prerast_skip(agx_d11_ctx *c, const char *why)
{
    agx_d11_sdev *s = c->sdev;

    agx_skip_note_why(AGX_SK_DRAW_EMU_STAGE, why);
    if (c->prerast_why != why && s)
        slog(s, "d3d11 draw: emulated stage skipped: %s", why);
    c->prerast_why = why;
    c->prerast_skipped++;
    c->skipped_draws++;
    if (s)
        s->st.skipped++;
    return 1;
}

static void cd_heap(agx_cd_desc *d, uint32_t cls, uint64_t va, uint64_t size)
{
    memset(d, 0, sizeof *d);
    d->kind = AGX_CD_D_BUFFER;
    d->cls = cls;
    d->va = va;
    d->size = size;
}

/* GG6FIX: the prerast kernels declare every slot of their table (u0 / t1 / t2 / b0..: agx3c compile_vscs / gs_cs) and the dispatch refuses an unwritten one (P191
 * geometry_shader: "b0: descriptor 0 ... is not a written buffer view"); an unused slot gets the launch's own heap extent (the u0 extent: no extra buffer, never accessed) */
static void cd_fill_unused(agx_cd_desc *d, uint32_t n, uint32_t cls, uint64_t va, uint64_t size)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        if (d[i].kind != AGX_CD_D_BUFFER)
            cd_heap(&d[i], cls, va, size);
}

/* GG6S: the VS_CS pipelines of a context, one per (vertex shader object, compile key) */
struct agx_d11_vscs_pso { const agx_d11_obj *vs; agx_rtc_key key; uint32_t id; };

/* the VS_CS compile key of a VS + SO draw (agx3c.h vscs_*): the input layout's attributes (format, slot, step rate, the bound strides), the record cells, the SO entries of the GS-with-SO
 * object mapped to cells (SV_Position's register -> cell 0, register n -> cell 1 + n).  sob[]: the SO slots the declaration uses with their buffers */
static int vscs_key(agx_d11_ctx *c, const agx_d11_stage *gs, int indexed, int idx16, uint32_t prim, uint32_t strip, uint32_t nout, uint32_t rec_ncl, uint32_t rec_ncu, agx_rtc_key *k, agx_prerast_so_buf sob[4], const char **why)
{
    const agx_d11_state *st = &c->st;
    const agx_d11_sobj *il = (const agx_d11_sobj *)st->il;
    uint32_t i, e, pos_reg = 0xffu;

    memset(k, 0, sizeof *k);
    memset(sob, 0, 4 * sizeof sob[0]);
    k->stage = AGX_RTC_VSCS;
    k->vs_generic = 1;
    k->vs_tbl = 1;
    k->vs_nslot = AGX_D11_NVB;
    k->vscs_nout = nout;
    k->nclip = rec_ncl; k->ncull = rec_ncu;      /* CLIPGS: the GS input's clip / cull record cells (0 / 0 otherwise) */
    k->vscs_drop = 1u;   /* GSPOINT VSDROP: VS registers above the consumer's inputs are dropped, not refused */
    k->vscs_indexed = (uint32_t)indexed;
    k->vscs_index16 = idx16 ? 1u : 0u;
    k->vscs_so_prim = prim;
    k->vscs_so_strip = strip;
    if (il && il->kind == AGX_D11_OK_IL)
        for (i = 0; i < il->u.il.n; i++) {
            const agx_front_elem *el = &il->u.il.el[i];
            uint32_t nc, by;
            int f = agx_rtc_vfmt(el->format, &nc, &by);

            if (k->nattr >= AGX_RTC_MAX_ATTR || el->slot >= AGX_D11_NVB) {
                *why = "stream output: more than 16 input elements";
                return -1;
            }
            if (f < 0) {
                *why = "stream output: an input element format the vertex fetch does not know";
                return -1;
            }
            k->attr[k->nattr].nir_loc = el->input_register;
            k->attr[k->nattr].offset = el->offset;
            k->attr[k->nattr].ncomp = nc;
            k->attr[k->nattr].fmt = (uint32_t)f;
            k->attr_slot[k->nattr++] = el->slot;
            k->vs_slot_stride[el->slot] = st->vb[el->slot].stride;
            k->vs_slot_step[el->slot] = el->per_instance ? 1u + el->step_rate : 0u;
        }
    for (i = 0; i < gs->nout; i++)
        if (gs->out[i].system_value == 1u)            /* D3D10_SB_NAME_POSITION */
            pos_reg = gs->out[i].reg;
    if (!gs->dxbc && !gs->nout && st->vs && ((const agx_d11_sobj *)st->vs)->kind == AGX_D11_OK_VS)
        pos_reg = ((const agx_d11_sobj *)st->vs)->u.sh.out_pos;     /* GG6FIX: an object without code captures the bound VS's outputs */
    for (e = 0; prim && e < gs->so.nent; e++) {     /* GG6G: prim 0 = the VS before a GS (records only) */
        const agx_d11_so_ent *t = &gs->so.ent[e];

        if (t->gap || t->stream != 0u)                /* gaps write nothing; streams 1..3 of a VS-only SO object carry nothing (GG6G) */
            continue;
        if (!st->so[t->slot].res || !st->so[t->slot].res->cur)
            continue;                                 /* an unbound slot: its entries are dropped (D3D11) */
        k->vscs_so[k->vscs_nso].buf = t->slot;
        k->vscs_so[k->vscs_nso].cell = t->reg == pos_reg ? 0u : 1u + t->reg;
        k->vscs_so[k->vscs_nso].comp0 = t->comp0;
        k->vscs_so[k->vscs_nso].ncomp = t->ncomp;
        k->vscs_so[k->vscs_nso++].off = t->off;
        if (k->vscs_so[k->vscs_nso - 1].cell >= nout) {
            *why = "stream output: a declaration entry names a register outside the output signature";
            return -1;
        }
        sob[t->slot].used = 1;
        if (t->slot + 1u > k->vscs_so_nbuf)
            k->vscs_so_nbuf = t->slot + 1u;
    }
    for (i = 0; i < 4; i++) {
        k->vscs_so_stride[i] = gs->so.stride[i];
        sob[i].stride = gs->so.stride[i];
        if (sob[i].used) {
            sob[i].bound = 1;
            sob[i].size = st->so[i].res->width;
            sob[i].filled = st->so[i].res->so_filled;
        }
    }
    return 0;
}

static uint32_t vscs_get(agx_d11_ctx *c, const agx_rtc_key *k, const char **why)
{
    agx_d11_sdev *s = c->sdev;
    const agx_d11_sobj *vs = (const agx_d11_sobj *)c->st.vs;
    static char wbuf[300];
    struct agx_d11_vscs_pso *n;
    uint32_t i, id;

    for (i = 0; i < c->nvscs; i++)
        if (c->vscs[i].vs == c->st.vs && !memcmp(&c->vscs[i].key, k, sizeof *k))
            return c->vscs[i].id;
    if (c->prerast_pso[AGX_PRK_VS_CS])                /* a fixed VS_CS pipeline (host tests: no compiler) */
        return c->prerast_pso[AGX_PRK_VS_CS];
    if (!vs || vs->kind != AGX_D11_OK_VS || !vs->u.sh.fs.code) {
        *why = "stream output: no vertex shader code";
        return 0;
    }
    n = (struct agx_d11_vscs_pso *)realloc(c->vscs, (c->nvscs + 1u) * sizeof *n);
    if (!n) {
        *why = "stream output: out of memory";
        return 0;
    }
    c->vscs = n;
    id = s->next_cpso++;
    wbuf[0] = 0;
    if (agx_front_cpso_create_key(s->front, id, vs->u.sh.fs.code, vs->u.sh.fs.size, k, wbuf, sizeof wbuf) != AGX_FRONT_OK) {
        snprintf(wbuf + strlen(wbuf), sizeof wbuf - strlen(wbuf), " (the vertex shader as a stream-output kernel)");
        *why = wbuf;
        return 0;
    }
    s->st.cpso_created++;
    n[c->nvscs].vs = c->st.vs;
    n[c->nvscs].key = *k;
    n[c->nvscs++].id = id;
    return id;
}

/* GG6G2: the GS_CS pipelines of a context, one per (GS code, compile key: main / count kernel, draw topology, record cells, rasterised stream, SO entries of every stream) */
struct agx_d11_gscs_pso { uint64_t hash; size_t size; agx_rtc_key key; uint32_t id; int gs_static[4]; unsigned ts[8]; };

/* LAYERED4 (GSLAYER): the record cell (1 + the output register; the key field of the compiler is 1 + that) of the GS's SV_RenderTargetArrayIndex output (D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX = 4); 0 = none or the bit is clear */
static uint32_t gs_layer_cell(const agx_d11_stage *gs)
{
    uint32_t i;

    if (!gs || sig_multi_stream(gs->out, gs->nout))
        return 0;
    for (i = 0; i < gs->nout; i++)
        if (gs->out[i].system_value == 4u && gs->out[i].reg + 1u < AGX_PR_MAX_FINAL)
            return 1u + gs->out[i].reg;
    return 0;
}

/* GSPOINT (GSPRIMID): the record cell (1 + the output register) of the GS's SV_PrimitiveID output (D3D10_SB_NAME_PRIMITIVE_ID = 7); 0 = none or the bit is clear.  Needs the layer-style pixel path (GSLAYERPS) off-bit independent */
static uint32_t gs_primid_cell(const agx_d11_stage *gs)
{
    uint32_t i;

    if (!gs || sig_multi_stream(gs->out, gs->nout))
        return 0;
    for (i = 0; i < gs->nout; i++)
        if (gs->out[i].system_value == 7u && gs->out[i].reg + 1u < AGX_PR_MAX_FINAL)
            return 1u + gs->out[i].reg;
    return 0;
}

static void gscs_key(const agx_d11_stage *gs, uint32_t count, uint32_t topo, uint32_t vs_nout, uint32_t nout, uint32_t rast, const uint32_t bstream[4], const agx_d11_state *st, agx_rtc_key *k)
{
    uint32_t i, e, pos_reg = 0xffu;

    memset(k, 0, sizeof *k);
    k->stage = AGX_RTC_GSCS;
    stage_clip(gs, &k->nclip, &k->ncull);      /* GEO3 PTVS0 */
    k->vpidx = stage_vpidx(gs);                /* GEO4 VPARRAY */
    AGX_RTC_KX(k, AGX_RTC_X_GS_COUNT) = count;
    AGX_RTC_KX(k, AGX_RTC_X_GS_IN_TOPO) = topo;
    AGX_RTC_KX(k, AGX_RTC_X_GS_VS_NOUT) = vs_nout;
    AGX_RTC_KX(k, AGX_RTC_X_GS_NOUT) = nout;
    AGX_RTC_KX(k, AGX_RTC_X_GS_RAST) = rast;
    {
        uint32_t icl, icu;

        gs_in_clip(gs, &icl, &icu);
        AGX_RTC_KX(k, AGX_RTC_X_GS_IN_CLIP) = icl | icu << 8;       /* CLIPGS */
    }
    for (i = 0; i < 4; i++)
        AGX_RTC_KX(k, AGX_RTC_X_GS_BS0 + i) = bstream[i] <= 3u ? bstream[i] : 0u;
    for (i = 0; i < gs->nout; i++)
        if (gs->out[i].system_value == 1u)            /* D3D10_SB_NAME_POSITION */
            pos_reg = gs->out[i].reg;
    AGX_RTC_KX(k, AGX_RTC_X_GS_LAYER) = gs_layer_cell(gs) ? gs_layer_cell(gs) + 1u : 0u;   /* LAYERED4 GSLAYER: the compiler key is 1 + the cell */
    AGX_RTC_KX(k, AGX_RTC_X_GS_PRIMID) = gs_primid_cell(gs) ? gs_primid_cell(gs) + 1u : 0u;   /* GSPOINT GSPRIMID */
    for (e = 0; gs->has_so && e < gs->so.nent && k->vscs_nso < 64u; e++) {
        const agx_d11_so_ent *t = &gs->so.ent[e];

        if (t->gap || bstream[t->slot] > 3u || !st->so[t->slot].res)
            continue;                                 /* gaps write nothing; an unbound slot's entries are dropped (D3D11) */
        k->vscs_so[k->vscs_nso].buf = t->slot;
        k->vscs_so[k->vscs_nso].cell = gs_so_cell(gs, t, pos_reg);
        k->vscs_so[k->vscs_nso].comp0 = t->comp0;
        k->vscs_so[k->vscs_nso].ncomp = t->ncomp;
        k->vscs_so[k->vscs_nso++].off = t->off;
        if (t->slot + 1u > k->vscs_so_nbuf)
            k->vscs_so_nbuf = t->slot + 1u;
    }
    for (i = 0; i < 4; i++)
        k->vscs_so_stride[i] = gs->so.stride[i];
}

/* the pipeline id of a GS_CS key (0 with *why), its static counts in st4 */
static uint32_t gscs_get(agx_d11_ctx *c, const agx_d11_stage *gs, const agx_rtc_key *k, int st4[4], const char **why)
{
    agx_d11_sdev *s = c->sdev;
    static char wbuf[300];
    struct agx_d11_gscs_pso *n;
    const agx_rtc_prog *pr = NULL;
    uint32_t i, id;

    for (i = 0; i < c->ngscs; i++)
        if (c->gscs[i].hash == gs->gfs.key && c->gscs[i].size == gs->gfs.size && !memcmp(&c->gscs[i].key, k, sizeof *k)) {
            memcpy(st4, c->gscs[i].gs_static, sizeof c->gscs[i].gs_static);
            return c->gscs[i].id;
        }
    if (!gs->gfs.code) {
        *why = "geometry shader: the code was not converted to DXIL (dxilconv)";
        return 0;
    }
    n = (struct agx_d11_gscs_pso *)realloc(c->gscs, (c->ngscs + 1u) * sizeof *n);
    if (!n) {
        *why = "geometry shader: out of memory";
        return 0;
    }
    c->gscs = n;
    id = s->next_cpso++;
    wbuf[0] = 0;
    if (agx_front_cpso_create_key(s->front, id, gs->gfs.code, gs->gfs.size, k, wbuf, sizeof wbuf) != AGX_FRONT_OK ||
        !(pr = agx_cfront_pso_find(agx_front_cfront(s->front), id))) {
        snprintf(wbuf + strlen(wbuf), sizeof wbuf - strlen(wbuf), " (the geometry shader as a compute kernel)");
        *why = wbuf;
        return 0;
    }
    s->st.cpso_created++;
    n[c->ngscs].hash = gs->gfs.key;
    n[c->ngscs].size = gs->gfs.size;
    n[c->ngscs].key = *k;
    n[c->ngscs].id = id;
    memcpy(n[c->ngscs].gs_static, pr->gs_static, sizeof pr->gs_static);
    memcpy(st4, pr->gs_static, sizeof pr->gs_static);
    c->ngscs++;
    return id;
}

/* the internal kernels of the GS chain (prefix_sum, pre_gs): built once per context through rtc (AGX_RTC_GSK); a fixed pipeline of a host test is kept */
static int gsk_get(agx_d11_ctx *c, uint32_t kernel, const char **why)
{
    agx_d11_sdev *s = c->sdev;
    static char wbuf[300];
    agx_rtc_key k;
    uint32_t id;

    if (c->prerast_pso[kernel])
        return 0;
    memset(&k, 0, sizeof k);
    k.stage = AGX_RTC_GSK;
    AGX_RTC_KX(&k, AGX_RTC_X_GSK) = kernel == AGX_PRK_PREFIX_SUM ? 0u : 1u;      /* AGX3C_GSK_PREFIX_SUM / AGX3C_GSK_PRE_GS */
    id = s->next_cpso++;
    wbuf[0] = 0;
    if (agx_front_cpso_create_key(s->front, id, agx_rtc_gsk_bytes, sizeof agx_rtc_gsk_bytes, &k, wbuf, sizeof wbuf) != AGX_FRONT_OK) {
        snprintf(wbuf + strlen(wbuf), sizeof wbuf - strlen(wbuf), " (GS chain kernel %s)", agx_prerast_kernel_name(kernel));
        *why = wbuf;
        return -1;
    }
    s->st.cpso_created++;
    c->prerast_pso[kernel] = id;
    return 0;
}

/* GG6SPEC 3.3: the passthrough vertex object of the final draw over records of n cells (its program is compiled with the pixel shader at the PSO: agx_rtc_ptvs_key) and its synthetic
 * input layout (R32G32B32A32_FLOAT at 16 * i, slot 0: the fetch moves raw words, so integer cells pass unchanged).  Made once per context and cell count; a host test's objects are kept */
static int ptvs_make(agx_d11_ctx *c, uint32_t n, uint32_t ncl, uint32_t ncu, uint32_t lay, uint32_t hw, uint32_t vp, uint32_t pid, agx_d11_sobj **ovs, agx_d11_sobj **oil)
{
    agx_d11_sdev *s = c->sdev;
    agx_d11_sobj *vs, *il;
    agx_front_shader fs;
    agx_front_elem el[AGX_PR_MAX_FINAL];
    uint32_t i;

    if (n < 1 || n > AGX_PR_MAX_FINAL)
        return -1;
    vs = (agx_d11_sobj *)calloc(1, sizeof *vs);
    il = (agx_d11_sobj *)calloc(1, sizeof *il);
    memset(&fs, 0, sizeof fs);
    fs.stage = AGX_STAGE_VERTEX;
    fs.code = (uint8_t *)malloc(sizeof agx_rtc_gsk_bytes);
    fs.size = sizeof agx_rtc_gsk_bytes;
    fs.ptvs_nout = n;
    fs.nclip = (uint8_t)ncl; fs.ncull = (uint8_t)ncu;     /* GEO3 PTVS0: clip_key() puts them into the vertex and pixel keys */
    fs.ptvs_layer = lay | pid << 8; fs.ptvs_hw = hw;      /* GSPOINT GSPRIMID: the primitive id cell in bits 8..15 */                 /* LAYERED4: the layer cell (GSLAYERPS) and the hardware layer (GSLAYERHW) */
    fs.vpidx = (uint8_t)vp;                              /* GEO4 VPARRAY: the last cell is the viewport index */
    for (i = 0; i < n; i++) {
        memset(&el[i], 0, sizeof el[i]);
        el[i].offset = 16u * i;
        el[i].format = 2u;                            /* DXGI_FORMAT_R32G32B32A32_FLOAT */
        el[i].input_register = i;
    }
    if (!vs || !il || !fs.code) {
        free(vs); free(il); free(fs.code);
        return -1;
    }
    memcpy(fs.code, agx_rtc_gsk_bytes, sizeof agx_rtc_gsk_bytes);
    fs.key = agx_shader_key(fs.code, fs.size) + n + 0x100u * ncl + 0x10000u * ncu + 0x1000000u * lay + ((uint64_t)hw << 32) + ((uint64_t)vp << 40) + ((uint64_t)pid << 48);    /* one shader identity per cell count */
    if (agx_d11_shader_adopt(s, AGX_D11_OK_VS, &fs, vs) != 0) {
        free(fs.code); free(vs); free(il);
        return -1;
    }
    if (agx_d11_il_create(s, el, n, il) != 0) {
        (void)agx_d11_obj_destroy(c, vs);
        free(vs); free(il);
        return -1;
    }
    *ovs = vs;
    *oil = il;
    return 0;
}

static int ptvs_get(agx_d11_ctx *c, uint32_t n)
{
    if (n < 1 || n > AGX_PR_MAX_FINAL)
        return -1;
    if (c->prerast_ptvs[n] && c->prerast_ptil[n])
        return 0;
    if (ptvs_make(c, n, 0, 0, 0, 0, 0, 0, &c->prerast_ptvs[n], &c->prerast_ptil[n]))
        return -1;
    c->prerast_pt_own |= 1u << n;
    return 0;
}

/* GEO3 (PTVS0): the passthrough objects of a record of n cells whose last cells are ncl / ncu clip / cull components; found or made; 0 = built (objects in *vs / *il) */
static int ptvs_pick(agx_d11_ctx *c, uint32_t n, uint32_t ncl, uint32_t ncu, uint32_t lay, uint32_t hw, uint32_t vp, uint32_t pid, agx_d11_sobj **vs, agx_d11_sobj **il)
{
    uint32_t i;

    if (!ncl && !ncu && !lay && !vp && !pid) {
        if (ptvs_get(c, n))
            return -1;
        *vs = c->prerast_ptvs[n]; *il = c->prerast_ptil[n];
        return 0;
    }
    for (i = 0; i < c->prerast_ncv; i++)
        if (c->prerast_cn[i] == n && c->prerast_cncl[i] == ncl && c->prerast_cncu[i] == ncu && c->prerast_clay[i] == (lay | hw << 8) && c->prerast_cvp[i] == vp && c->prerast_cpid[i] == pid) {
            *vs = c->prerast_cvs[i]; *il = c->prerast_cil[i];
            return 0;
        }
    if (c->prerast_ncv >= 8u || ptvs_make(c, n, ncl, ncu, lay, hw, vp, pid, vs, il))
        return -1;
    i = c->prerast_ncv++;
    c->prerast_cvs[i] = *vs; c->prerast_cil[i] = *il; c->prerast_cn[i] = n; c->prerast_cncl[i] = ncl; c->prerast_cncu[i] = ncu; c->prerast_clay[i] = lay | hw << 8; c->prerast_cvp[i] = vp; c->prerast_cpid[i] = pid;
    return 0;
}

void agx_d11_prerast_fini(agx_d11_ctx *c)
{
    uint32_t n;

    for (n = 1; n <= AGX_PR_MAX_FINAL; n++)
        if (c->prerast_pt_own >> n & 1u) {
            (void)agx_d11_obj_destroy(c, c->prerast_ptvs[n]);
            (void)agx_d11_obj_destroy(c, c->prerast_ptil[n]);
            free(c->prerast_ptvs[n]);
            free(c->prerast_ptil[n]);
            c->prerast_ptvs[n] = c->prerast_ptil[n] = NULL;
        }
    for (n = 0; n < c->prerast_ncv; n++) {
        (void)agx_d11_obj_destroy(c, c->prerast_cvs[n]);
        (void)agx_d11_obj_destroy(c, c->prerast_cil[n]);
        free(c->prerast_cvs[n]);
        free(c->prerast_cil[n]);
    }
    c->prerast_ncv = 0;
    c->prerast_pt_own = 0;
    if (c->st.bsz_res) {            /* PSBUFSZ: the size table buffer */
        agx_d11_res_destroy(c->d11, c->st.bsz_res);
        free(c->st.bsz_res);
        c->st.bsz_res = NULL;
    }
    for (n = 0; n < 8u; n++) {      /* PSIMGRO: the synthetic SRVs */
        free(c->st.ro_view[n]);
        c->st.ro_view[n] = NULL;
        c->st.ro_t[n] = 0;
    }
    free(c->gscs);
    c->gscs = NULL;
    free(c->tscs);
    c->tscs = NULL;
    c->ntscs = 0;
    c->ngscs = 0;
}

agx_d11_res *agx_d11_prh_alloc_default(agx_d11_ctx *c, uint64_t bytes)
{
    agx_d11_create cr;
    agx_d11_res *r = (agx_d11_res *)calloc(1, sizeof *r);

    if (!r || bytes > 0xffffffffull) {
        free(r);
        return NULL;
    }
    memset(&cr, 0, sizeof cr);
    cr.dim = AGX_D11_DIM_BUFFER; cr.usage = 0; cr.bind = 0;          /* DEFAULT, no bind: an own allocation (no sub-allocation) */
    cr.width = (uint32_t)bytes; cr.height = cr.depth = cr.mips = cr.array = cr.samples = 1;
    if (agx_d11_res_create(c->d11, r, &cr) < 0 || !r->cur) {
        free(r);
        return NULL;
    }
    return r;
}

void agx_d11_draw_auto(agx_d11_ctx *c)
{
    agx_d11_res *r = c->st.vb[0].res;

    agx_d11_so_resolve(c, 1);                         /* GG6G2: a GS draw with data-dependent counts may still have to advance the filled size */

    if (!r || !(r->bind & 0x10u)) {                   /* D3D10_DDI_BIND_STREAM_OUTPUT: DrawAuto of anything else is undefined: nothing is drawn */
        slog(c->sdev, "d3d11 DrawAuto: vertex buffer 0 is not a stream-output buffer: nothing drawn");
        return;
    }
    agx_d11_draw(c, agx_prerast_drawauto_count(r->so_filled, c->st.vb[0].offset, c->st.vb[0].stride), 1, 0, 0);
}

/* the pipeline of a launch: the draw's own VS_CS / GS_CS / count pipeline, else the context's internal one */
/* GG6T: the HS_CS / DS_CS pipeline of a key (0 with *why); ts[8] = the compiler's tessellation properties (agx_rtc_prog.ts) */
static uint32_t tscs_get(agx_d11_ctx *c, const agx_d11_stage *o, const agx_rtc_key *k, unsigned ts[8], const char **why)
{
    agx_d11_sdev *s = c->sdev;
    static char wbuf[300];
    struct agx_d11_gscs_pso *n;
    const agx_rtc_prog *pr = NULL;
    uint32_t i, id;

    for (i = 0; i < c->ntscs; i++)
        if (c->tscs[i].hash == o->gfs.key && c->tscs[i].size == o->gfs.size && !memcmp(&c->tscs[i].key, k, sizeof *k)) {
            memcpy(ts, c->tscs[i].ts, sizeof c->tscs[i].ts);
            return c->tscs[i].id;
        }
    if (c->prerast_pso[k->stage == AGX_RTC_HSCS ? AGX_PRK_HS_CS : AGX_PRK_DS_CS]) {     /* GG6T2: a host test's fixed pipeline and its properties (no compiler) */
        memcpy(ts, c->prerast_ts[k->stage == AGX_RTC_HSCS ? 0 : 1], sizeof c->prerast_ts[0]);
        return c->prerast_pso[k->stage == AGX_RTC_HSCS ? AGX_PRK_HS_CS : AGX_PRK_DS_CS];
    }
    if (!o->gfs.code) {
        *why = "hull / domain shader: the code was not converted to DXIL (dxilconv)";
        return 0;
    }
    if (!(n = (struct agx_d11_gscs_pso *)realloc(c->tscs, (c->ntscs + 1u) * sizeof *n))) {
        *why = "hull / domain shader: out of memory";
        return 0;
    }
    c->tscs = n;
    id = s->next_cpso++;
    wbuf[0] = 0;
    if (agx_front_cpso_create_key(s->front, id, o->gfs.code, o->gfs.size, k, wbuf, sizeof wbuf) != AGX_FRONT_OK || !(pr = agx_cfront_pso_find(agx_front_cfront(s->front), id))) {
        snprintf(wbuf + strlen(wbuf), sizeof wbuf - strlen(wbuf), " (the %s shader as a compute kernel)", k->stage == AGX_RTC_HSCS ? "hull" : "domain");
        *why = wbuf;
        return 0;
    }
    s->st.cpso_created++;
    memset(&n[c->ntscs], 0, sizeof n[c->ntscs]);
    n[c->ntscs].hash = o->gfs.key;
    n[c->ntscs].size = o->gfs.size;
    n[c->ntscs].key = *k;
    n[c->ntscs].id = id;
    memcpy(n[c->ntscs].ts, pr->ts, sizeof pr->ts);
    memcpy(ts, pr->ts, sizeof pr->ts);
    c->ntscs++;
    return id;
}

/* HSSPLIT: the HS_CS pipelines of a hull shader.  Bit clear: the one kernel as before.  Bit set: hsp[0..ncp-1] = one kernel per output control point (key ts_cp_sel k + 1: one thread, the id a
 * constant, so one arm of the 16-way switch of SubD11's SubDToBezierHS, whose single kernel is 68260 bytes against the 45056-byte compute limit) and hsp[ncp] = the patch-constant kernel
 * (0xffff); *nsplit = ncp + 1 and the return value is the patch-constant kernel's id.  Every hull shader is split under the bit (ncp_out + 1 launches per draw), so the tessellation tests
 * of the Wine suite exercise it; a size-only gate is for the day the bit joins the default. */
static uint32_t hs_get(agx_d11_ctx *c, const agx_d11_stage *o, const agx_rtc_key *k, unsigned ts[8], uint32_t *hsp, uint32_t *nsplit, const char **why)
{
    agx_rtc_key sk;
    uint32_t i, id, ncp;

    *nsplit = 0;
    if (!(agx_gg_bits() & AGX_GG_HSSPLIT))
        return tscs_get(c, o, k, ts, why);
    sk = *k;
    AGX_RTC_KX(&sk, AGX_RTC_X_TS_CP_SEL) = 0xffffu;
    if (!(id = tscs_get(c, o, &sk, ts, why)))
        return 0;
    ncp = ts[4];
    if (!ncp || ncp > 32u) {
        *why = "hull shader split: output control points out of range";
        return 0;
    }
    for (i = 0; i < ncp; i++) {
        AGX_RTC_KX(&sk, AGX_RTC_X_TS_CP_SEL) = i + 1u;
        if (!(hsp[i] = tscs_get(c, o, &sk, ts, why)))
            return 0;
    }
    hsp[ncp] = id;
    *nsplit = ncp + 1u;
    if (!c->ts_hs_launches)
        slog(c->sdev, "d3d11 draw: the hull shader runs as %u control-point kernels + one patch-constant kernel (HSSPLIT)", (unsigned)ncp);
    return id;
}

/* GG6T: a tessellator kernel (AGX3C_TSK_*) through rtc, once per context */
static uint32_t tsk_get(agx_d11_ctx *c, uint32_t kind, const char **why)
{
    agx_d11_sdev *s = c->sdev;
    static char wbuf[300];
    agx_rtc_key k;
    uint32_t id;

    if (kind >= 7u)
        return 0;
    if (c->tess_pso[kind])
        return c->tess_pso[kind];
    memset(&k, 0, sizeof k);
    k.stage = AGX_RTC_TSK;
    AGX_RTC_KX(&k, AGX_RTC_X_GSK) = kind;
    id = s->next_cpso++;
    wbuf[0] = 0;
    if (agx_front_cpso_create_key(s->front, id, agx_rtc_gsk_bytes, sizeof agx_rtc_gsk_bytes, &k, wbuf, sizeof wbuf) != AGX_FRONT_OK) {
        snprintf(wbuf + strlen(wbuf), sizeof wbuf - strlen(wbuf), " (tessellator kernel %u)", kind);
        *why = wbuf;
        return 0;
    }
    s->st.cpso_created++;
    return c->tess_pso[kind] = id;
}

/* the pipeline of a launch: a per-draw one (ov[kernel], the shader's own kernels) or the context's internal one */
static uint32_t launch_pso(const agx_d11_ctx *c, uint32_t kernel, const uint32_t *ov)
{
    return ov[kernel] ? ov[kernel] : c->prerast_pso[kernel];
}

/* the pipeline of a launch (HSSPLIT: a split hull shader's launch names its own kernel) */
static uint32_t hs_launch_pso(const agx_d11_ctx *c, const agx_prerast_launch *l, const uint32_t *ov, const uint32_t *hsp, uint32_t hsn)
{
    return l->kernel == AGX_PRK_HS_CS && l->sub && hsn ? hsp[l->sub == 0xffffu ? hsn - 1u : l->sub - 1u] : launch_pso(c, l->kernel, ov);
}

/* GG6G / GG6T2: the GS part of a VS -> GS or DS -> GS draw: its declarations against the topology it reads (the draw's, or the tessellator's list), its record cells, the rasterised
 * stream and the SO streams of the bound buffers, the main kernel through rtc (its static counts decide whether the count chain runs).  rec_nout = cells of the input records.
 * 0 = ok, 1 = the draw has no output at all, -1 = skipped (*why) */
static int gs_setup(agx_d11_ctx *c, agx_d11_stage *gs, uint32_t in_topo, uint32_t rec_nout, agx_prerast_in *in, agx_prerast_gs_info *gsi, uint32_t *gs_rast, uint32_t gs_bstream[4],
                    agx_rtc_key *gs_key, uint32_t *gsm_pso, const char **why)
{
    const agx_d11_state *st = &c->st;
    uint32_t e, sm = 0, cm = 0;

    if (agx_prerast_gs_parse(gs->dxbc, gs->dxbc_bytes, gsi)) {
        *why = "geometry shader: no input primitive / output topology / maxvertexcount declaration";
        return -1;
    }
    if (agx_prerast_topo_verts(in_topo) != gsi->in_verts) {
        *why = in->shape == AGX_PR_VS_TESS_GS ? "geometry shader: the tessellator's output primitive is not the shader's input primitive (D3D11 leaves the draw undefined)"
                                              : "geometry shader: the draw topology does not give the shader's input primitive (D3D11 leaves the draw undefined)";
        return -1;
    }
    in->gs_nout = gs_cells_out(gs);
    in->gs_maxvert = gsi->maxvert;
    in->gs_instances = gsi->instances;
    in->gs_out_topo = gsi->out_topo;
    *gs_rast = gs->has_so ? (gs->so.rast_stream <= 3u ? gs->so.rast_stream : 4u) : 0u;   /* GG6FIX: D3D11_SO_NO_RASTERIZED_STREAM (0xffffffff) is the compiler's 4 = none */
    for (e = 0; gs->has_so && in->so && e < gs->so.nent; e++)
        if (!gs->so.ent[e].gap && st->so[gs->so.ent[e].slot].res) {
            gs_bstream[gs->so.ent[e].slot] = gs->so.ent[e].stream;
            sm |= 1u << gs->so.ent[e].stream;
        }
    for (e = 0; gs->has_so && e < gs->so.nent; e++)       /* GEO2 (SOCOUNT): the streams the declaration lists, bound or not */
        if (!gs->so.ent[e].gap)
            cm |= 1u << gs->so.ent[e].stream;
    if (*gs_rast > 3u && !sm) {                   /* GG6FIX: no rasterised stream and no bound SO buffer: the draw has no output ...*/
        if (!cm)
            return 1;                             /* ... (PrimitivesStorageNeeded of such a draw is not counted unless SOCOUNT: D3D11 counts the declared streams, test_so_statistics_query line 6875) */
        in->so = 1;                               /* SOCOUNT: count-only: the count chain runs (GS_COUNT, PREFIX_SUM, PRE_GS: generated per stream, written 0 with no buffer) */
        in->gs_dynamic = 1;
    }
    in->gs_nrs = *gs_rast < 4u ? 1u : 0u;
    for (e = 0; e < 4; e++)
        in->gs_nrs += (sm >> e & 1u) && e != *gs_rast;
    /* GG6G2: the main kernel through rtc (its static counts decide whether the count chain runs); a fixed pipeline of a host test keeps the object's gs_props */
    gscs_key(gs, 0, in_topo, rec_nout, in->gs_nout, *gs_rast, gs_bstream, st, gs_key);
    if (in->shape != AGX_PR_VS_GS)
        AGX_RTC_KX(gs_key, AGX_RTC_X_GS_IN_CLIP) = 0;      /* CLIPGS: only the VS_CS records carry the input clip / cull cells (a DS record has its own layout) */
    if (!c->prerast_pso[AGX_PRK_GS_CS]) {
        int st4[4];

        if (!(*gsm_pso = gscs_get(c, gs, gs_key, st4, why)))
            return -1;
        gs->gs_props = 1;
        for (e = 0; e < 4; e++)
            gs->gs_static[e] = st4[e];
    }
    for (e = 0; e < 4; e++)
        if ((sm >> e & 1u) && (!gs->gs_props || gs->gs_static[e] < 0))
            in->gs_dynamic = 1;
    return 0;
}

int agx_d11_prerast_draw(agx_d11_ctx *c, int indexed, uint32_t count, uint32_t instances, uint32_t first, int32_t base_vertex, uint32_t first_instance)
{
    agx_d11_state *st = &c->st;
    agx_d11_sdev *s = c->sdev;
    agx_d11_stage *gs = st->gs ? ((agx_d11_sobj *)st->gs)->u.stage : NULL, *hs = st->hs ? ((agx_d11_sobj *)st->hs)->u.stage : NULL, *ds = st->ds ? ((agx_d11_sobj *)st->ds)->u.stage : NULL;
    agx_prerast_in in;
    agx_prerast_plan p;
    agx_d11_ident *hid, *vid = NULL, *iid = NULL;
    uint64_t area, va;
    uint32_t i, w;
    agx_rtc_key vsc_key;                         /* GG6S: the VS_CS compile key of a VS + SO draw */
    agx_prerast_so_buf sob[4];
    agx_prerast_so_res sor;
    uint32_t vsc_prim = 0, vsc_pso = 0, vsc_strip_ib = 0;
    uint64_t vsc_so_va[4] = {0, 0, 0, 0};
    const char *vsc_why = NULL;
    uint32_t gicl = 0, gicu = 0;       /* CLIPGS: the GS input signature's clip / cull components (VS_GS shape) */
    agx_prerast_gs_info gsi;                     /* GG6G */
    agx_prerast_gs_so gso;
    uint32_t gs_rast = 4u, gs_bstream[4] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu}, gs_param_off = 0;
    uint32_t gsm_pso = 0, gsc_pso = 0;           /* GG6G2: the GS_CS main / count pipelines of the draw */
    uint32_t ov[AGX_PRK_COUNT];                  /* the draw's own pipelines per kernel (launch_pso) */
    unsigned hts[8] = {0}, dts[8] = {0};         /* GG6T: the HS / DS properties (agx_rtc_prog.ts) */
    uint32_t hsp[33], hsn = 0;                   /* HSSPLIT: the split hull shader's kernels (control points, then the patch constants) */
    uint32_t ts_pass, ts_idx = 0, ts_pts = 0;
    uint64_t area2 = 0;                          /* GG6T: the second area (chain 2), heap offset */
    agx_rtc_key gs_key;
    /* the GS kernels' inputs (GSCS_P_NPRIM / NVERT) and areas, from the draw's area: the plan's (VS -> GS), the second area's (GG6T2: DS -> GS, set after chain 1) */
    uint32_t g_topo = st->topology, g_nvert = count;
    uint64_t g_in = 0, g_out = 0, g_ib = 0, g_cnt = 0, g_res = 0;
    int gr;

    memset(&gsi, 0, sizeof gsi);
    memset(&gso, 0, sizeof gso);
    memset(&gs_key, 0, sizeof gs_key);
    memset(&vsc_key, 0, sizeof vsc_key);
    memset(ov, 0, sizeof ov);
    memset(&sor, 0, sizeof sor);

    if (!s)
        return 1;
    agx_d11_so_resolve(c, 1);                    /* GG6G2: an earlier GS draw's data-dependent filled sizes (this draw may append) */
    memset(&in, 0, sizeof in);
    in.topology = st->topology;
    in.indexed = (uint32_t)indexed;
    in.index_bytes = st->ib.format == 57u ? 2u : 4u;            /* DXGI_FORMAT_R16_UINT */
    in.count = count;
    in.instances = instances;
    in.first = first;
    in.base_vertex = base_vertex;
    in.first_instance = first_instance;
    in.so = st->so[0].res || st->so[1].res || st->so[2].res || st->so[3].res;
    if (!st->vs)
        return prerast_skip(c, "no vertex shader bound");
    if (gs && stage_vpidx(gs) && !st->nvp)      /* GEO4 VPARRAY: D3D11 rasterises nothing with no viewport bound (RSSetViewports(0) is never recorded: the command list would keep the previous one) */
        return prerast_skip(c, "geometry shader with a viewport index and no viewport bound");
    if (hs && ds) {
        /* GG6T: records cell 0 = SV_Position, 1 + n = register n (VS_CS / HS_CS / DS_CS layout); the HS's compile gives the output layout the planner and the DS key need */
        agx_rtc_key hk, dk;
        uint32_t dncl, dncu;

        in.shape = gs ? AGX_PR_VS_TESS_GS : AGX_PR_VS_TESS;
        if (gs && (!gs->dxbc || gs->code_vs))
            return prerast_skip(c, "a domain shader feeding stream output without a geometry shader (GG6X)");
        if (st->topology < 33u || st->topology > 64u)
            return prerast_skip(c, "hull / domain shaders need a patch-list topology");
        in.vs_nout = 1u + sig_regs(hs->in, hs->nin);
        stage_clip(ds, &dncl, &dncu);
        in.ds_nout = 1u + sig_regs(ds->out, ds->nout) + clip_cells(dncl, dncu);
        memset(&hk, 0, sizeof hk);
        hk.stage = AGX_RTC_HSCS;
        AGX_RTC_KX(&hk, AGX_RTC_X_TS_VS_NOUT) = in.vs_nout;
        AGX_RTC_KX(&hk, AGX_RTC_X_TS_NCP_IN) = st->topology - 32u;
        if (!(ov[AGX_PRK_HS_CS] = hs_get(c, hs, &hk, hts, hsp, &hsn, &vsc_why)))
            return prerast_skip(c, vsc_why);
        memset(&dk, 0, sizeof dk);
        dk.stage = AGX_RTC_DSCS;
        AGX_RTC_KX(&dk, AGX_RTC_X_TS_CP_NOUT) = hts[5];
        AGX_RTC_KX(&dk, AGX_RTC_X_TS_NPC) = hts[6];
        AGX_RTC_KX(&dk, AGX_RTC_X_TS_NCP_OUT) = hts[4];
        AGX_RTC_KX(&dk, AGX_RTC_X_TS_NOUT) = in.ds_nout;
        dk.nclip = dncl; dk.ncull = dncu;           /* GEO3 PTVS0 */
        AGX_RTC_KX(&dk, AGX_RTC_X_TS_DS_IB) = gs ? 1u : 0u;      /* GG6T2: before a GS, one DS thread per tessellator index */
        if (!(ov[AGX_PRK_DS_CS] = tscs_get(c, ds, &dk, dts, &vsc_why)))
            return prerast_skip(c, vsc_why);
        in.hs_ncp_out = hts[4];
        in.hs_split = hsn;
        in.hs_stride = hts[7];
        in.ts_domain = hts[0];
        in.ts_points = hts[2];
        if (gs) {                                 /* GG6T2: the GS reads the DS records as a plain list of the tessellator's primitives */
            g_topo = agx_prerast_tess_topology(hts[0], hts[2]);
            if ((gr = gs_setup(c, gs, g_topo, in.ds_nout, &in, &gsi, &gs_rast, gs_bstream, &gs_key, &gsm_pso, &vsc_why)) < 0)
                return prerast_skip(c, vsc_why);
            if (gr) {
                s->st.draws++;
                return 0;
            }
        }
    } else if (hs || ds) {
        return prerast_skip(c, "a hull shader without a domain shader (or the reverse)");
    } else if (gs && gs->dxbc && !gs->code_vs) {
        /* GG6G: the GS's declarations from its tokens; records: cell 0 = SV_Position, cell 1 + n = register n (VS_CS / GS_CS layout) */
        in.shape = AGX_PR_VS_GS;
        gs_in_clip(gs, &gicl, &gicu);
        in.vs_nout = 1u + sig_regs(gs->in, gs->nin) + clip_cells(gicl, gicu);      /* CLIPGS: clip / cull cells after the register cells */
        if ((gr = gs_setup(c, gs, st->topology, in.vs_nout, &in, &gsi, &gs_rast, gs_bstream, &gs_key, &gsm_pso, &vsc_why)) < 0)
            return prerast_skip(c, vsc_why);
        if (gr) {
            s->st.draws++;
            return 0;
        }
    } else {
        in.shape = AGX_PR_VS_SO;
        in.vs_nout = 1u + (gs ? sig_regs(gs->out, gs->nout) : 0u);      /* cell 0 = SV_Position, cell 1 + n = output register n */
        if (gs && !gs->dxbc && !gs->nout && ((const agx_d11_sobj *)st->vs)->kind == AGX_D11_OK_VS)
            in.vs_nout = 1u + ((const agx_d11_sobj *)st->vs)->u.sh.out_nreg;   /* GG6FIX: an object without code: the bound VS's outputs (the runtime gives the object no signature) */
        if (gs && in.vs_nout < 2u)
            return prerast_skip(c, "stream output: neither the GS object nor the bound VS has an output signature");
    }
    if (agx_prerast_plan_make(&in, &p))
        return prerast_skip(c, p.why);
    g_in = p.vsout_off; g_out = p.gsout_off; g_ib = p.ib_off; g_cnt = p.counts_off; g_res = p.result_off;
    if ((in.shape == AGX_PR_VS_GS || in.shape == AGX_PR_VS_TESS_GS) && in.so && in.gs_dynamic) {     /* GG6G2: the count kernel and the internal kernels of the chain */
        int st4[4];

        AGX_RTC_KX(&gs_key, AGX_RTC_X_GS_COUNT) = 1;
        if (!c->prerast_pso[AGX_PRK_GS_COUNT] && !(gsc_pso = gscs_get(c, gs, &gs_key, st4, &vsc_why)))
            return prerast_skip(c, vsc_why);
        if (gsk_get(c, AGX_PRK_PREFIX_SUM, &vsc_why) || gsk_get(c, AGX_PRK_PRE_GS, &vsc_why))
            return prerast_skip(c, vsc_why);
    }
    if (p.cpu_read) {                             /* GG6T: the VS_CS pipeline (no SO), the tessellator kernels of the domain, prefix_sum */
        if (vscs_key(c, hs, indexed, in.index_bytes == 2u, 0, 0, in.vs_nout, 0, 0, &vsc_key, sob, &vsc_why) || !(vsc_pso = vscs_get(c, &vsc_key, &vsc_why)))
            return prerast_skip(c, vsc_why);
        if (!(ov[AGX_PRK_TESS_COUNT] = tsk_get(c, 2u * hts[0], &vsc_why)) || !(ov[AGX_PRK_TESS_EMIT] = tsk_get(c, 2u * hts[0] + 1u, &vsc_why)) || (hts[0] == 1u && !(ov[AGX_PRK_TESS_EMIT2] = tsk_get(c, 6u, &vsc_why))) || gsk_get(c, AGX_PRK_PREFIX_SUM, &vsc_why))
            return prerast_skip(c, vsc_why);
        memset(sob, 0, sizeof sob);
    }
    if (in.shape == AGX_PR_VS_SO) {               /* GG6S: the static-count SO of the draw and the VS_CS pipeline of its key */
        uint32_t strip, b;

        if (!(vsc_prim = agx_prerast_so_prim(st->topology, &strip)))
            return prerast_skip(c, "stream output without a geometry shader: point / line / triangle lists and strips only");
        if (indexed && strip && st->ib.res)
            vsc_strip_ib = 1;
        if (vscs_key(c, gs, indexed, in.index_bytes == 2u, vsc_prim, strip, in.vs_nout, 0, 0, &vsc_key, sob, &vsc_why) || !(vsc_pso = vscs_get(c, &vsc_key, &vsc_why)))
            return prerast_skip(c, vsc_why);
        if (agx_prerast_so_static(st->topology, count, instances, sob, &sor))
            return prerast_skip(c, "stream output topology");
        for (b = 0; b < 4; b++)
            vsc_so_va[b] = sob[b].used && sob[b].bound ? st->so[b].res->cur->va : 0;
    }
    if (in.shape == AGX_PR_VS_GS || in.shape == AGX_PR_VS_TESS_GS) {   /* GG6G: the VS records the GS reads; the SO of the draw (static: on the CPU; dynamic: pre_gs); GG6T2: DS records */
        uint32_t b;

        if (in.shape == AGX_PR_VS_GS && (vscs_key(c, gs, indexed, in.index_bytes == 2u, 0, 0, in.vs_nout, gicl, gicu, &vsc_key, sob, &vsc_why) || !(vsc_pso = vscs_get(c, &vsc_key, &vsc_why))))
            return prerast_skip(c, vsc_why);
        memset(sob, 0, sizeof sob);
        for (b = 0; b < 4; b++)
            if (gs_bstream[b] <= 3u) {
                sob[b].used = sob[b].bound = 1;
                sob[b].stride = gs->so.stride[b];
                sob[b].size = st->so[b].res->width;
                sob[b].filled = st->so[b].res->so_filled;
                vsc_so_va[b] = st->so[b].res->cur->va;
            }
        if (in.shape == AGX_PR_VS_GS)             /* GG6T2: DS -> GS after the totals of chain 1 */
            agx_prerast_gs_so_static(p.gs_threads, gs->gs_static, gsi.out_topo, gs_bstream, sob, &gso);
    }
    ov[AGX_PRK_VS_CS] = vsc_pso; ov[AGX_PRK_GS_CS] = gsm_pso; ov[AGX_PRK_GS_COUNT] = gsc_pso;
    for (i = 0; i < p.nlaunch; i++)
        if (!launch_pso(c, p.l[i].kernel, ov)) {
            static char why[96];

            snprintf(why, sizeof why, "prerast kernel %s is not built (GG6S / GG6G / GG6T)", agx_prerast_kernel_name(p.l[i].kernel));
            return prerast_skip(c, why);
        }
    if ((in.shape == AGX_PR_VS_GS || in.shape == AGX_PR_VS_TESS_GS) && gs_rast <= 3u && p.final_nout > AGX_PR_MAX_FINAL)
        return prerast_skip(c, "geometry shader: a rasterised record of more than 8 cells (the passthrough vertex program's limit, GG6X)");
    struct agx_d11_sobj *fpvs = NULL, *fpil = NULL;      /* GEO3 PTVS0: the final draw's passthrough objects (clip / cull cells of the last stage's signature) */
    if (((in.shape == AGX_PR_VS_GS || in.shape == AGX_PR_VS_TESS_GS) && gs_rast <= 3u) || in.shape == AGX_PR_VS_TESS) {
        uint32_t fncl, fncu, fvp = in.shape == AGX_PR_VS_TESS ? 0u : stage_vpidx(gs);

        uint32_t flay = in.shape == AGX_PR_VS_TESS ? 0u : gs_layer_cell(gs), fhw = 0;

        uint32_t fpid = in.shape == AGX_PR_VS_TESS ? 0u : gs_primid_cell(gs);

        stage_clip(in.shape == AGX_PR_VS_TESS ? ds : gs, &fncl, &fncu);
        if (flay && st->nrtv >= 1u) {      /* LAYERED4: a layered target (whole-array view, LAYERPASS) takes the hardware layer variant */
            const agx_target *lt = agx_d11_view_target(st->rtv[0]);

            fhw = lt && lt->rtv.on && lt->rtv.layered_n > 1u ? lt->rtv.layered_n : 0u;
        }
        if (p.final_nout >= 1u && p.final_nout <= AGX_PR_MAX_FINAL)
            (void)ptvs_pick(c, p.final_nout, fncl, fncu, flay, fhw, fvp, fpid, &fpvs, &fpil);
    }
    if (!fpvs && p.final_nout >= 1u && p.final_nout <= AGX_PR_MAX_FINAL) {      /* GG6G2: the passthrough objects of a host test / an earlier draw */
        fpvs = c->prerast_ptvs[p.final_nout];
        fpil = c->prerast_ptil[p.final_nout];
    }
    if (!p.final_app_vs && !((in.shape == AGX_PR_VS_GS || in.shape == AGX_PR_VS_TESS_GS) && gs_rast > 3u) && (p.final_nout > AGX_PR_MAX_FINAL || !fpvs || !fpil))
        return prerast_skip(c, "the passthrough vertex program of the final draw is not built");
    if (indexed && !st->ib.res)
        return prerast_skip(c, "an indexed emulated draw without an index buffer");   /* GG6FIX: the VS_CS kernel would read t2 */
    if (vsc_strip_ib)
        (void)0;                                  /* an index buffer strip is decomposed by vertex position like any strip (no restart is honoured: D3D11 SO of a strip with cuts needs GG6G) */
    if (cd_sig_get(s) != 0)
        return prerast_skip(c, "compute root signature");
    /* the heap (3.1): reset once the list that last used it completed; grow on demand through the allocator hook, then the draw's area */
    if (c->prh.used && c->prh_list != c->list_id && agx_d11_list_done(c, c->prh_list))
        agx_prerast_heap_reset(&c->prh);
    {
        uint64_t want = agx_prerast_heap_size_for(&c->prh, p.bytes);

        if (!want)
            return prerast_skip(c, "prerast heap: the draw does not fit in 256 MiB");
        if (want > c->prh.size || !c->prh_res) {
            agx_d11_res *r = c->prh_alloc ? c->prh_alloc(c, want) : agx_d11_prh_alloc_default(c, want);

            if (!r || !r->cur)
                return prerast_skip(c, "prerast heap: no allocation");
            if (c->prh_res && c->prh_own) {      /* retired: freed when its fence passes (the areas of the open list stay valid until then) */
                agx_d11_res_destroy(c->d11, c->prh_res);
                free(c->prh_res);
            }
            c->prh_own = !c->prh_alloc;
            c->prh_res = r;
            c->prh.size = want;
            c->prh.va = r->cur->va;
            c->prh.grows++;
        }
    }
    area = agx_prerast_heap_take(&c->prh, p.bytes);
    if (area == ~(uint64_t)0)
        return prerast_skip(c, "prerast heap: no room");
    c->prh_list = c->list_id;
    hid = c->prh_res->cur;
    va = hid->va + area;
    if (st->vb[0].res)
        vid = st->vb[0].res->cur;
    if (indexed && st->ib.res)
        iid = st->ib.res->cur;
    /* chain 1: the compute list (H4 flushes the open render list); GG6T: chain 2 after the CPU read of the tessellation totals (3.4) */
    for (ts_pass = 1; ts_pass <= (p.cpu_read ? 2u : 1u); ts_pass++) {
    if (ts_pass == 2) {                          /* GG6T: run chain 1, read the totals (indices, points) of the last patch's inclusive sums, lay out the second area */
        const uint32_t lid = c->list_id;
        uint32_t tot[2] = {0, 0};

        agx_d11_flush(c, AGX_D11_FR_QUERY);
        if (!agx_d11_list_done(c, lid))
            (void)agx_d3d11_dev_wait(c->dev, agx_d11_fence_of_list(c, lid));
        if (agx_d11_ident_read(c->d11, hid, area + p.counts_off + 16u * (p.ts_patches - 1u), tot, sizeof tot))
            return prerast_skip(c, "tessellation: the totals of chain 1 could not be read");
        ts_idx = tot[0]; ts_pts = tot[1];
        c->ts_hs_invocations += p.ts_patches;
        c->ts_ds_invocations += ts_pts;
        agx_d11_stats_tess(c, ts_pts);
        if (agx_prerast_tess_chain2(&p, ts_idx, ts_pts, in.ds_nout))
            return prerast_skip(c, p.why);
        if (!ts_idx || !ts_pts) {                /* every patch culled */
            c->prerast_draws++;
            s->st.draws++;
            return 0;
        }
        area2 = agx_prerast_heap_take(&c->prh, p.ts2_bytes);   /* no growth here: chain 2 reads chain 1's area in this buffer */
        if (area2 == ~(uint64_t)0)
            return prerast_skip(c, "prerast heap: the tessellation output does not fit (GG6H: GPU heap)");
        p.final_vb_off = area2 - area + p.ts2_ds_off;
        p.ib_off = area2 - area + p.ts2_ib_off;
        if (p.ts_gs) {                            /* GG6T2: the GS reads the DS records (a plain list); its areas, its static SO, the final draw over its records */
            g_topo = p.ts_gs_topo; g_nvert = ts_idx;
            g_in = p.final_vb_off;
            g_cnt = area2 - area + p.ts2_gscnt_off;
            g_res = area2 - area + p.ts2_result_off;
            g_out = area2 - area + p.ts2_gsout_off;
            g_ib = area2 - area + p.ts2_gsib_off;
            agx_prerast_gs_so_static(p.gs_threads, gs->gs_static, gsi.out_topo, gs_bstream, sob, &gso);
            p.final_vb_off = g_out;
            p.ib_off = g_ib;
        }
    }
    agx_d11_set_kind(c, AGX_D11_KIND_COMPUTE);
    for (i = 0; i < p.nlaunch; i++) {
        const agx_prerast_launch *l = &p.l[i];
        const int so_vs = l->kernel == AGX_PRK_VS_CS && in.shape != AGX_PR_NONE;   /* every shape's VS_CS has the key's attribute slots */
        const uint64_t po = l->param_off;        /* slot 0 of the launch starts at its parameter block: every heap offset below is relative to it */
        /* GG6S: SV_VertexID excludes the first vertex of a non-indexed draw and the base vertex of an indexed one (P_BASEVTX is subtracted, Wine test_vertex_id) */
        uint32_t pw[24] = {l->threads, l->base, count, first, (uint32_t)(so_vs && !indexed ? (int32_t)first : base_vertex), first_instance, (uint32_t)(p.vsout_off - po),
                           sor.ppi, (uint32_t)sor.written, sor.off[0], sor.off[1], sor.off[2], sor.off[3]};
        uint32_t npw = so_vs ? AGX_PR_P_SO_WORDS : AGX_PR_P_WORDS, b;

        if (l->kernel == AGX_PRK_GS_CS || l->kernel == AGX_PRK_GS_COUNT) {        /* GG6G: AGX3C_GSCS_P_* */
            const uint32_t g[16] = {l->threads, l->base, agx_prerast_prims(g_topo, g_nvert), g_nvert, (uint32_t)(g_in - po), (uint32_t)(g_out - po), (uint32_t)(g_ib - po),
                                    (uint32_t)(g_cnt - po), gso.off[0], gso.off[1], gso.off[2], gso.off[3], (uint32_t)gso.written[0], (uint32_t)gso.written[1],
                                    (uint32_t)gso.written[2], (uint32_t)gso.written[3]};
            memcpy(pw, g, sizeof g);
            npw = 16;
            if (l->kernel == AGX_PRK_GS_CS)
                gs_param_off = (uint32_t)po;
        } else if (l->kernel == AGX_PRK_PREFIX_SUM) {                              /* AGX3C_PS_P_* */
            pw[0] = p.cpu_read && l->chain == 1 ? p.ts_patches : p.gs_threads; pw[1] = (uint32_t)((p.cpu_read && l->chain == 1 ? p.counts_off : g_cnt) - po);
            npw = 2;
        } else if (l->kernel == AGX_PRK_HS_CS) {                                   /* GG6T: AGX3C_HS_P_* */
            const uint32_t h[6] = {l->threads, l->base, count / (st->topology - 32u), count, (uint32_t)(p.vsout_off - po), (uint32_t)(p.gsout_off - po)};
            memcpy(pw, h, sizeof h);
            npw = 6;
        } else if (l->kernel == AGX_PRK_TESS_COUNT || l->kernel == AGX_PRK_TESS_EMIT || l->kernel == AGX_PRK_TESS_EMIT2) {   /* GG6T: AGX3C_TS_P_* (EMIT's block in pass 2: the second area is known) */
            const uint32_t t[10] = {l->threads, l->base, (uint32_t)(p.gsout_off - po), hts[7], (uint32_t)(p.counts_off - po), (uint32_t)(area2 + p.ts2_pts_off - area - po),
                                    (uint32_t)(area2 + p.ts2_ib_off - area - po), hts[1], hts[2], hts[3]};
            memcpy(pw, t, sizeof t);
            npw = 10;
        } else if (l->kernel == AGX_PRK_DS_CS) {                                   /* GG6T: AGX3C_DS_P_* */
            const uint32_t d6[6] = {l->threads, l->base, (uint32_t)(area2 + p.ts2_pts_off - area - po), (uint32_t)(p.gsout_off - po), (uint32_t)(area2 + p.ts2_ds_off - area - po),
                                    (uint32_t)(area2 + p.ts2_ib_off - area - po)};
            memcpy(pw, d6, sizeof d6);
            npw = p.ts_gs ? 6 : 5;                /* GG6T2: AGX3C_DS_P_IB of the DS before a GS */
        } else if (l->kernel == AGX_PRK_PRE_GS) {                                  /* AGX3C_PG_P_*: the GS_CS block is the last launch's */
            pw[0] = p.gs_threads; pw[1] = (uint32_t)(g_cnt - po); pw[2] = (uint32_t)(p.l[p.nlaunch - 1].param_off - po); pw[3] = (uint32_t)(g_res - po);
            pw[4] = gsi.out_topo;
            for (b = 0; b < 4; b++) {
                pw[5 + b] = gs->gs_props && gs->gs_static[b] >= 0 ? (uint32_t)gs->gs_static[b] : 0xffffffffu;
                pw[9 + b] = gs_bstream[b];
                pw[13 + b] = sob[b].stride;
                pw[17 + b] = sob[b].used && sob[b].size > sob[b].filled ? sob[b].size - sob[b].filled : 0u;
            }
            npw = 21;
        }
        if (p.cpu_read && l->chain != ts_pass)
            continue;
        for (w = 0; w < npw; w++)
            agx_d11_write_imm(c, hid, va + po + 4u * w, pw[w]);
    }
    /* GG6G2: every parameter block is written before the first dispatch (a CPU write after a launch's GPU write flushes, H2: pre_gs's limits in the GS_CS block were then overwritten) */
    for (i = 0; i < p.nlaunch; i++) {
        const agx_prerast_launch *l = &p.l[i];
        const int so_vs = l->kernel == AGX_PRK_VS_CS && in.shape != AGX_PR_NONE;   /* every shape's VS_CS has the key's attribute slots */
        const uint64_t po = l->param_off;
        agx_cd_desc d[AGX_CD_MAX_TABLE];

        if (p.cpu_read && l->chain != ts_pass)
            continue;

        agx_d11_touch(c, hid, AGX_D11_A_GW);
        agx_flist_set_compute_root_signature(&c->list, CD_SIG_ID, &s->cd_sig);
        agx_flist_set_compute_pipeline(&c->list, hs_launch_pso(c, l, ov, hsp, hsn));
        c->ts_hs_launches += l->kernel == AGX_PRK_HS_CS;
        const int tstex = (agx_gg_bits() & AGX_GG_TSTEX) && (l->kernel == AGX_PRK_HS_CS || l->kernel == AGX_PRK_DS_CS);

        memset(d, 0, sizeof d);
        if (so_vs || l->kernel == AGX_PRK_GS_CS || l->kernel == AGX_PRK_GS_COUNT || l->kernel == AGX_PRK_HS_CS || l->kernel == AGX_PRK_DS_CS) {
            const uint32_t sg = so_vs ? AGX_D11_S_VS : l->kernel == AGX_PRK_HS_CS ? AGX_D11_S_HS : l->kernel == AGX_PRK_DS_CS ? AGX_D11_S_DS : AGX_D11_S_GS;   /* the stage's b0..b13 */

            for (w = 0; w < AGX_D11_NCB; w++) {
                agx_d11_ident *cid = st->cb[sg][w].res ? st->cb[sg][w].res->cur : NULL;
                uint32_t sz;

                if (!cid)
                    continue;
                touch_ident(c, cid, AGX_D11_A_GR);
                d[w].kind = AGX_CD_D_BUFFER;
                d[w].cls = 2;
                cbv_range(st, sg, w, cid, &d[w].va, &sz);
                d[w].size = sz;
            }
        }
        cd_fill_unused(d, AGX_D11_NCB, 2, va + po, c->prh.size - (area + po));
        agx_flist_set_compute_table(&c->list, 0, d, AGX_D11_NCB);
        memset(d, 0, sizeof d);
        if (so_vs) {                                       /* t1 = the first used vertex buffer slot, t<2 + k> the further ones (vscs_key order) */
            uint32_t k = 0, sl, used = 0;

            for (sl = 0; sl < vsc_key.nattr; sl++)
                used |= 1u << vsc_key.attr_slot[sl];

            for (sl = 0; sl < AGX_D11_NVB; sl++) {
                agx_d11_ident *bid;
                uint32_t r;

                if (!(used & (1u << sl)))
                    continue;
                r = k ? 2u + k : 1u;
                k++;
                if (!st->vb[sl].res || !(bid = st->vb[sl].res->cur))
                    continue;
                touch_ident(c, bid, AGX_D11_A_GR);
                cd_heap(&d[r], 0, bid->va + st->vb[sl].offset, bid->size > st->vb[sl].offset ? bid->size - st->vb[sl].offset : 0);
            }
            if (iid) {
                touch_ident(c, iid, AGX_D11_A_GR);
                cd_heap(&d[2], 0, iid->va + st->ib.offset, iid->size > st->ib.offset ? iid->size - st->ib.offset : 0);
            }
        } else if (tstex) {                                /* TSTEX: t0..t15 of the tessellation stage (the kernel's texture entries, binding class 3, reg = the t register) */
            const uint32_t sg = l->kernel == AGX_PRK_HS_CS ? AGX_D11_S_HS : AGX_D11_S_DS;

            for (w = 0; w < AGX_CD_MAX_TABLE; w++) {
                agx_d11_view *v = st->srv[sg][w];
                agx_d11_ident *vi = agx_d11_view_ident(v);

                if (!vi)
                    continue;
                touch_ident(c, vi, AGX_D11_A_GR);
                if (v->d.is_buffer)
                    cd_buffer(&d[w], 0, v, vi);
                else
                    cd_texture(&d[w], 0, v, vi);
            }
        } else if (l->kernel == AGX_PRK_VS_CS) {
            if (vid) {
                touch_ident(c, vid, AGX_D11_A_GR);
                cd_heap(&d[1], 0, vid->va + st->vb[0].offset, vid->size > st->vb[0].offset ? vid->size - st->vb[0].offset : 0);
            }
            if (iid) {
                touch_ident(c, iid, AGX_D11_A_GR);
                cd_heap(&d[2], 0, iid->va + st->ib.offset, iid->size > st->ib.offset ? iid->size - st->ib.offset : 0);
            }
        }
        if (l->kernel == AGX_PRK_VS_CS && d[1].kind != AGX_CD_D_BUFFER && !vsc_key.nattr)
            cd_heap(&d[1], 0, va + po, c->prh.size - (area + po));    /* GG6FIX: t1 is declared without attributes (SV_VertexID only); never read */
        if (l->kernel == AGX_PRK_VS_CS && !indexed)
            cd_heap(&d[2], 0, va + po, c->prh.size - (area + po));    /* GG6FIX: t2 (index buffer) of a non-indexed draw: never read */
        agx_flist_set_compute_table(&c->list, 1, d, AGX_CD_MAX_TABLE);
        memset(d, 0, sizeof d);
        cd_heap(&d[0], 1, va + po, c->prh.size - (area + po));
        for (w = 0; (so_vs ? in.shape == AGX_PR_VS_SO : l->kernel == AGX_PRK_GS_CS || l->kernel == AGX_PRK_GS_COUNT) && w < 4; w++)   /* u1..u4 = SO slots 0..3 (written: H1-H4 order later reads and copies) */
            if (vsc_so_va[w]) {
                agx_d11_ident *sid = st->so[w].res->cur;

                touch_ident(c, sid, AGX_D11_A_GW);
                cd_heap(&d[1 + w], 1, sid->va, st->so[w].res->width);
            }
        cd_fill_unused(d, AGX_D11_NUAV, 1, va + po, c->prh.size - (area + po));
        agx_flist_set_compute_table(&c->list, 2, d, AGX_D11_NUAV);
        if (tstex) {                                       /* TSTEX: s0..s15 of the tessellation stage (binding class 5, reg = the s register), the word of agxumd_ddi_list.c's cls 3 descriptor */
            const uint32_t sg = l->kernel == AGX_PRK_HS_CS ? AGX_D11_S_HS : AGX_D11_S_DS;

            memset(d, 0, sizeof d);
            for (w = 0; w < AGX_D11_NSMP && w < AGX_CD_MAX_TABLE; w++) {
                agx_d11_sobj *sm = (agx_d11_sobj *)st->smp[sg][w];
                uint64_t sw = 0;
                char why[200];

                if (!sm || agx_gen1_sampler_state(&sm->u.smp, &sw, why, sizeof why) != 0)
                    continue;
                d[w].kind = AGX_CD_D_SAMPLER;
                d[w].cls = 3;
                for (uint32_t q = 0; q < 8; q++)
                    d[w].state[q] = (uint8_t)(sw >> (8 * q));
            }
            agx_flist_set_compute_table(&c->list, 3, d, AGX_CD_MAX_TABLE);
        }
        agx_flist_dispatch(&c->list, l->groups, 1, 1);
        c->ops_since_flush++;
    }
    }
    /* GG6S: the filled sizes and the SO statistics of stream 0 (VS stream output has one stream), exact at record time for static counts */
    if (in.shape == AGX_PR_VS_SO) {
        for (w = 0; w < 4; w++)
            if (vsc_so_va[w])
                st->so[w].res->so_filled = sor.filled[w];
        c->so_written[0] += sor.written;
        c->so_needed[0] += sor.needed;
        c->so_overflow[0] += sor.overflow;
    }
    /* GG6G: the GS draw's SO (static counts: exact here; dynamic: pre_gs's result block holds them, the CPU readback of filled sizes and SO statistics is open) */
    if ((in.shape == AGX_PR_VS_GS || in.shape == AGX_PR_VS_TESS_GS) && in.so) {
        if (in.gs_dynamic) {                      /* GG6G2: pre_gs's result block is read once the list completed (agx_d11_so_resolve) */
            if (c->nso_pend < 16u) {
                c->so_pend[c->nso_pend].list_id = c->list_id;
                c->so_pend[c->nso_pend].off = area + g_res;
                c->so_pend[c->nso_pend].count_only = gs_rast > 3u && gs_bstream[0] > 3u && gs_bstream[1] > 3u && gs_bstream[2] > 3u && gs_bstream[3] > 3u;   /* SOCOUNT: nothing is bound: only the generated counts are real (PRE_GS's written / overflow assume unlimited room) */
                c->so_pend[c->nso_pend].heap = c->prh_res;
                for (w = 0; w < 4; w++) {
                    c->so_pend[c->nso_pend].buf[w] = gs_bstream[w] <= 3u ? st->so[w].res : NULL;
                    c->so_pend[c->nso_pend].filled0[w] = sob[w].filled;
                }
                c->nso_pend++;
            } else
                slog(s, "d3d11 draw: GS stream output: 16 data-dependent results pending in one list: this draw's filled sizes / SO statistics are not advanced");
        } else {
            for (w = 0; w < 4; w++) {
                if (gs_bstream[w] <= 3u)
                    st->so[w].res->so_filled = gso.filled[w];
                c->so_written[w] += gso.written[w];
                c->so_needed[w] += gso.generated[w];
                c->so_overflow[w] += gso.overflow[w];
            }
        }
    }
    (void)gs_param_off;
    /* the final draw in a render list (H4 flushes the compute list); none when no stream is rasterised */
    c->prerast_draws++;
    if ((in.shape == AGX_PR_VS_GS || in.shape == AGX_PR_VS_TESS_GS) && gs_rast > 3u) {
        c->ops_since_flush++;
        s->st.draws++;
        return 0;
    }
    if (p.final_app_vs && gs && gs->has_so && gs->so.rast_stream != 0u) {
        c->ops_since_flush++;
        s->st.draws++;
        return 0;
    }
    if (p.final_app_vs) {
        if (agx_d11_predraw(c, indexed))
            return 1;
        if (indexed)
            agx_flist_draw_indexed(&c->list, count, instances, first, base_vertex, first_instance);
        else
            agx_flist_draw(&c->list, count, instances, first, first_instance);
    } else {
        /* the transient state of 3.3: passthrough VS + synthetic layout, VB 0 and the index buffer in the heap, the GS / DS output topology; restored after the draw */
        agx_d11_obj *svs = st->vs, *sil = st->il, *sgs = st->gs, *shs = st->hs, *sds = st->ds;
        uint32_t stopo = st->topology;
        struct { agx_d11_res *res; uint32_t stride, offset; } svb = {st->vb[0].res, st->vb[0].stride, st->vb[0].offset};
        struct { agx_d11_res *res; uint32_t format, offset; } sib = {st->ib.res, st->ib.format, st->ib.offset};
        int rc;

        st->vs = (agx_d11_obj *)fpvs;
        st->il = (agx_d11_obj *)fpil;
        st->gs = st->hs = st->ds = NULL;
        st->topology = p.final_topology;
        st->vb[0].res = c->prh_res; st->vb[0].stride = p.final_stride; st->vb[0].offset = (uint32_t)(area + p.final_vb_off);
        st->ib.res = c->prh_res; st->ib.format = 42u; st->ib.offset = (uint32_t)(area + p.ib_off);   /* DXGI_FORMAT_R32_UINT, restart 0xffffffff */
        st->dirty |= AGX_D11_D_PSO | AGX_D11_D_IB | AGX_D11_D_TOPO;
        st->vb_dirty |= 1u;
        {   /* GSPOINT (PRFINALSRV): the passthrough VS reads no SRV; the application's vertex-stage SRVs (a VS that pulls its vertices from t0) belong to the VS_CS kernel, not to this transient draw */
            agx_d11_view *ssrv[AGX_D11_NSRV];
            uint32_t k;
            int clr = 1;

            for (k = 0; clr && k < AGX_D11_NSRV; k++) {
                ssrv[k] = st->srv[AGX_D11_S_VS][k];
                st->srv[AGX_D11_S_VS][k] = NULL;
            }
            rc = agx_d11_predraw(c, p.final_indexed);
            for (k = 0; clr && k < AGX_D11_NSRV; k++)
                st->srv[AGX_D11_S_VS][k] = ssrv[k];
        }
        if (!rc) {
            if (p.final_indexed)
                agx_flist_draw_indexed(&c->list, p.final_count, p.final_instances, 0, 0, 0);
            else
                agx_flist_draw(&c->list, p.final_count, p.final_instances, 0, 0);
        }
        st->vs = svs; st->il = sil; st->gs = sgs; st->hs = shs; st->ds = sds;
        st->topology = stopo;
        st->vb[0].res = svb.res; st->vb[0].stride = svb.stride; st->vb[0].offset = svb.offset;
        st->ib.res = sib.res; st->ib.format = sib.format; st->ib.offset = sib.offset;
        st->dirty |= AGX_D11_D_PSO | AGX_D11_D_IB | AGX_D11_D_TOPO;
        st->vb_dirty |= 1u;
        if (rc)
            return 1;
    }
    c->ops_since_flush++;
    s->st.draws++;
    return 0;
}

void agx_d11_draw(agx_d11_ctx *c, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance)
{
    agx_d11_stats_draw(c, c->st.topology, vertex_count, instance_count);     /* GG4SPEC Q.3: counted whether or not the draw is built (the application issued it) */
    if (agx_d11_prerast_bound(c)) {          /* GG6F: GS / HS / DS / SO bound under their bits */
        agx_d11_prerast_draw(c, 0, vertex_count, instance_count, first_vertex, 0, first_instance);
        return;
    }
    if (agx_d11_predraw(c, 0))
        return;
    agx_flist_draw(&c->list, vertex_count, instance_count, first_vertex, first_instance);
    c->ops_since_flush++;
    c->sdev->st.draws++;
}

void agx_d11_draw_indexed(agx_d11_ctx *c, uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t base_vertex, uint32_t first_instance)
{
    agx_d11_stats_draw(c, c->st.topology, index_count, instance_count);
    if (agx_d11_prerast_bound(c)) {
        agx_d11_prerast_draw(c, 1, index_count, instance_count, first_index, base_vertex, first_instance);
        return;
    }
    if (agx_d11_predraw(c, 1))
        return;
    agx_flist_draw_indexed(&c->list, index_count, instance_count, first_index, base_vertex, first_instance);
    c->ops_since_flush++;
    c->sdev->st.draws++;
}

/* the args buffer is touched BEFORE the state is recorded: a touch can flush (H1 / H2), and a state recorded before a flush would be left in the old list.  If anything flushed between the touch and
 * the end of predraw / dispatch_prep (an H4 kind change, a touch inside), the list moved: touch the args again in the new list and redo the record (the state is re-sent after a flush). */
static int dispatch_front(agx_d11_ctx *c);
static int indirect_front(agx_d11_ctx *c, agx_d11_ident *id, int compute, int indexed)
{
    int attempt;

    for (attempt = 0; attempt < 4; attempt++) {
        uint32_t lid;
        int rc;

        touch_ident(c, id, AGX_D11_A_GR);
        lid = c->list_id;
        rc = compute ? dispatch_front(c) : agx_d11_predraw(c, indexed);
        if (rc)
            return rc;
        if (c->list_id == lid && id->use_list == lid)
            return 0;
    }
    return 1;
}

void agx_d11_draw_indirect(agx_d11_ctx *c, int indexed, agx_d11_res *args, uint32_t args_offset)
{
    agx_d11_ident *id = args ? args->cur : NULL;

    if (!id || !c || !c->sdev || indirect_front(c, id, 0, indexed))
        return;
    agx_flist_draw_indirect(&c->list, indexed, 1, id->va + args_offset, indexed ? 20u : 16u, 0);
    c->ops_since_flush++;
    c->sdev->st.draws++;
}

/* ---------------- compute ---------------- */

static int cd_sig_get(agx_d11_sdev *s)
{
    if (!s->cd_sig_ok) {
        agx_bind_range r[4];
        agx_bind_param p[4];
        uint32_t i;
        static const uint32_t types[4] = { AGX_BIND_RANGE_CBV, AGX_BIND_RANGE_SRV, AGX_BIND_RANGE_UAV, AGX_BIND_RANGE_SAMPLER };
        static const uint32_t nums[4] = { AGX_D11_NCB, AGX_CD_MAX_TABLE, AGX_D11_NUAV, AGX_CD_MAX_TABLE };

        memset(r, 0, sizeof r);
        memset(p, 0, sizeof p);
        for (i = 0; i < 4; i++) {
            r[i].type = types[i];
            r[i].num = nums[i];
            p[i].kind = AGX_BIND_PARAM_TABLE;
            p[i].ranges = &r[i];
            p[i].nranges = 1;
        }
        if (agx_cd_sig_build(&s->cd_sig, p, 4) != 0)
            return -1;
        s->cd_sig_ok = 1;
    }
    return 0;
}

/* GG5SPEC T.1: a buffer view is TYPED when it has a view format other than R32_TYPELESS (the raw view) and its buffer is not structured */
static uint32_t view_typed_fmt(const agx_d11_view *v)
{
    if (!v || !v->d.is_buffer || !v->d.format || v->d.format == 39u || !v->res || v->res->byte_stride)
        return 0;
    return v->d.format;
}

/* the compiler key's typed_fmt of the views bound to the compute stage: t<n> = n, u<n> = 16 + n; all zero without AGX_GG_UAVTEX or without a typed view */
static void typed_key(const agx_d11_state *st, uint32_t tf[24])
{
    uint32_t i;

    memset(tf, 0, 24u * sizeof tf[0]);
    for (i = 0; i < 16; i++)
        tf[i] = view_typed_fmt(st->srv[AGX_D11_S_CS][i]);
    for (i = 0; i < AGX_D11_NUAV && i < 8; i++)
        tf[16 + i] = view_typed_fmt(st->uav_cs[i]);
}

static void cd_buffer(agx_cd_desc *d, uint32_t cls, const agx_d11_view *v, agx_d11_ident *id)
{
    uint32_t eb = v->d.elem_bytes ? v->d.elem_bytes : 4u;
    uint64_t off = (uint64_t)v->d.first_elem * eb, sz = v->d.num_elem ? (uint64_t)v->d.num_elem * eb : (id->size > off ? id->size - off : 0);

    d->kind = AGX_CD_D_BUFFER;
    d->cls = cls;
    d->va = id->va + off;
    d->size = sz;
    if (view_typed_fmt(v))
        d->typed_elem = eb;                                    /* the size table reports elements for a typed view */
}

static void cd_texture(agx_cd_desc *d, uint32_t cls, const agx_d11_view *v, agx_d11_ident *id)
{
    const uint32_t tw = id->width ? id->width : v->res->width, th = id->height ? id->height : v->res->height;
    uint8_t rst[32], wst[32];
    const uint32_t tfmt = v->d.format ? v->d.format : v->res->dxgi_format;
    /* PSUAVTILE by use (UAV2-DECODE finding 4): a RW texture whose allocation is GPU-tiled (the pixel RW-texture allocation of PSUAVTILE, or an R32 UAV texture TEXGPU tiles) is memory the GPU owns: the dispatch
     * reads and writes it in place through its own read / write states, not through the linear-row shadow (which would permute the texels); the same prebuilt-state route as GENMIPS */
    const int inplace = (agx_gg_bits() & AGX_GG_PSUAVTILE) && cls == 1 && id->tiled && v->res->dim == AGX_D11_DIM_TEX2D && (v->res->mips ? v->res->mips : 1u) == 1u && (v->res->array ? v->res->array : 1u) == 1u &&
                        (tfmt == 41u || tfmt == 42u || tfmt == 43u) && agx_gen1_tiled2d_states(tfmt, tw, th, id->va, rst, wst) == 0;

    d->kind = AGX_CD_D_TEXTURE;
    d->cls = cls;
    d->va = id->va;
    d->size = id->size;
    if (cls == 0 && cs_srv_tiled_inplace(v, rst)) {      /* OITCHAIN part C: the tiled SRV in place with the read state (no shadow) */
        memcpy(d->state, rst, 32);
        d->ext = 1;
        d->dim[0] = tw; d->dim[1] = th; d->dim[3] = 1u;
        return;
    }
    if (inplace) {
        memcpy(d->state, wst, 32);
        memcpy(d->rstate, rst, 32);
        d->has_rstate = 1;
        d->ext = 1;
        d->dim[0] = tw; d->dim[1] = th; d->dim[3] = 1u;      /* what GetDimensions reports; tx.w stays 0: no shadow */
        return;
    }
    d->tx.w = id->width ? id->width : v->res->width;
    d->tx.h = id->height ? id->height : v->res->height;
    d->tx.pitch = id->pitch;
    d->tx.layout = id->layout;
    d->tx.nocomp = id->nocomp;   /* UPLOADPLAIN: a plain (CPU-uploaded) target read by a dispatch is read with the plain state */
    d->tx.fmt = v->d.format ? v->d.format : v->res->dxgi_format;
    d->tx.levels = cls == 0 && v->d.nmips ? v->d.nmips : 1u;
    d->tx.layers = v->d.nslices > 1u ? v->d.nslices : 0;
    if (v->res) {           /* GG5SPEC T.3: what GetDimensions of the view reports: the size of its mip level, slices or depth, levels */
        const agx_d11_res *r = v->res;
        const uint32_t m = v->d.mip, rw = r->width ? r->width : 1u, rh = r->height ? r->height : 1u, rd = r->depth ? r->depth : 1u;
        const uint32_t w = (rw >> m) ? (rw >> m) : 1u, h = (rh >> m) ? (rh >> m) : 1u, dp = (rd >> m) ? (rd >> m) : 1u;
        const uint32_t n = v->d.nslices ? v->d.nslices : (r->array ? r->array : 1u);

        d->dim[0] = w;
        if (r->dim == AGX_D11_DIM_TEX3D) {
            d->dim[1] = h; d->dim[2] = dp;
        } else if (r->dim == AGX_D11_DIM_TEX1D) {
            d->dim[1] = v->d.is_array || r->array > 1u ? n : 0;
        } else {
            d->dim[1] = h; d->dim[2] = v->d.is_array || r->array > 1u ? n : 0;
        }
        d->dim[3] = cls == 0 && v->d.nmips ? v->d.nmips : 1u;
    }
}

/* shared front of Dispatch / DispatchIndirect: touches, H6 barriers, tables.  0 = ready to record, 1 = skipped, -1 = the list moved (flush inside a touch) */
static int dispatch_prep(agx_d11_ctx *c, agx_d11_sdev *s)
{
    agx_d11_state *st = &c->st;
    agx_flist *l = &c->list;
    const uint32_t lid = c->list_id;
    agx_d11_sobj *cs = (agx_d11_sobj *)st->cs;
    agx_cd_desc d[AGX_CD_MAX_TABLE];
    uint32_t tf[24], pso_id = 0;
    uint32_t i;

    if (!cs || cs->kind != AGX_D11_OK_CS) {
        agx_skip_note(AGX_SK_DISP_NOCS);
        if (once(s, LG_NOCS))
            slog(s, "d3d11 dispatch: no compute shader bound: skipped");
        return 1;
    }
    if (memonly_any_dispatch(c, s))
        return 1;
    typed_key(st, tf);
    for (i = 0; i < 24 && !tf[i]; i++)
        ;
    if (i < 24) {                                              /* GG5SPEC T.1: typed buffer views are bound: the variant of the pipeline for these formats */
        uint32_t q;
        char why[160];

        why[0] = 0;
        if (!cs->u.sh.cv)
            cs->u.sh.cv = (agx_d11_cvars *)calloc(1, sizeof *cs->u.sh.cv);
        if (!cs->u.sh.cv)
            return 1;
        for (q = 0; q < cs->u.sh.cv->n && memcmp(cs->u.sh.cv->fmt[q], tf, sizeof tf); q++)
            ;
        if (q == cs->u.sh.cv->n) {
            uint32_t id;

            if (q == 4) {
                agx_skip_note(AGX_SK_DISP_TYPED_SETS);
                if (once(s, LG_NOCS))
                    slog(s, "d3d11 dispatch: a fifth typed-buffer format set for one compute shader: skipped");
                return 1;
            }
            id = s->next_cpso++;
            if (agx_front_cpso_create_t(s->front, id, cs->u.sh.fs.code, cs->u.sh.fs.size, tf, why, sizeof why) != AGX_FRONT_OK) {
                agx_skip_note(AGX_SK_DISP_CS_REFUSED);
                slog(s, "d3d11 dispatch: the compute shader was refused by the compiler for its typed buffer formats (%s)", why);
                return 1;
            }
            memcpy(cs->u.sh.cv->fmt[q], tf, sizeof tf);
            cs->u.sh.cv->id[q] = id;
            cs->u.sh.cv->n++;
            s->st.cpso_created++;
        }
        pso_id = cs->u.sh.cv->id[q];
        if (cd_sig_get(s) != 0)
            return 1;
    } else if (cs->u.sh.cpso_state == 0) {
        char why[160];
        uint32_t id = s->next_cpso++;

        why[0] = 0;
        if (agx_front_cpso_create(s->front, id, cs->u.sh.fs.code, cs->u.sh.fs.size, why, sizeof why) == AGX_FRONT_OK) {
            cs->u.sh.cpso = id;
            cs->u.sh.cpso_state = 1;
            s->st.cpso_created++;
        } else {
            cs->u.sh.cpso_state = (uint32_t)-1;
            agx_skip_note(AGX_SK_DISP_CS_REFUSED);
            slog(s, "d3d11 dispatch: the compute shader was refused by the compiler (%s)", why);
        }
    }
    if (!pso_id && (cs->u.sh.cpso_state != 1 || cd_sig_get(s) != 0))
        return 1;
    if (!pso_id)
        pso_id = cs->u.sh.cpso;
    if (agx_gg_bits() & AGX_GG_CSIMGATOM) {      /* UAVATOM1: a kernel that declares RW texture u<n> while u<n> holds no texture view (vkd3d uav-atomics: RWTexture2D<int> over a typed buffer) is dropped as when the compiler refused it; resolving it later refused the whole list */
        const agx_rtc_prog *bp = agx_cfront_pso_find(agx_front_cfront(s->front), pso_id);
        uint32_t b;

        for (b = 0; bp && b < bp->nbindings; b++)
            if (bp->binding[b].cls == 4 && bp->binding[b].reg < AGX_D11_NUAV && (!agx_d11_view_ident(st->uav_cs[bp->binding[b].reg]) || st->uav_cs[bp->binding[b].reg]->d.is_buffer)) {
                agx_skip_note(AGX_SK_DISP_CS_REFUSED);
                if (once(s, LG_NOCS))
                    slog(s, "d3d11 dispatch: RW texture u%u is not a texture view: skipped", (unsigned)bp->binding[b].reg);
                return 1;
            }
    }
    for (i = 0; i < AGX_D11_NUAV; i++) {                       /* H6: a UAV an earlier dispatch of this list wrote gets a barrier first */
        agx_d11_ident *id = agx_d11_view_ident(st->uav_cs[i]);

        if (id && id->use_list == c->list_id && (id->use_bits & AGX_D11_U_GW))
            agx_flist_barrier(l, id->id, AGX_D11_ST_UAV, AGX_D11_ST_UAV);
    }
    for (i = 0; i < AGX_D11_NCB; i++)
        if (st->cb[AGX_D11_S_CS][i].res && st->cb[AGX_D11_S_CS][i].res->cur) {
            touch_ident(c, st->cb[AGX_D11_S_CS][i].res->cur, AGX_D11_A_GR);
            LISTCHK(lid);
        }
    for (i = 0; i < AGX_CD_MAX_TABLE; i++)
        if (agx_d11_view_ident(st->srv[AGX_D11_S_CS][i])) {
            touch_ident(c, agx_d11_view_ident(st->srv[AGX_D11_S_CS][i]), AGX_D11_A_GR);
            LISTCHK(lid);
        }
    for (i = 0; i < AGX_D11_NUAV; i++)
        if (agx_d11_view_ident(st->uav_cs[i])) {
            touch_ident(c, agx_d11_view_ident(st->uav_cs[i]), AGX_D11_A_GW);
            LISTCHK(lid);
        }
    agx_flist_set_compute_root_signature(l, CD_SIG_ID, &s->cd_sig);
    agx_flist_set_compute_pipeline(l, pso_id);
    c->cs_local = 0;
    const agx_rtc_prog *pr = agx_cfront_pso_find(agx_front_cfront(s->front), pso_id);

    if (pr)
        c->cs_local = pr->local[0] * pr->local[1] * pr->local[2];
    memset(d, 0, sizeof d);
    for (i = 0; i < AGX_D11_NCB; i++) {                        /* param 0: b0..b13 */
        agx_d11_ident *id = st->cb[AGX_D11_S_CS][i].res ? st->cb[AGX_D11_S_CS][i].res->cur : NULL;

        if (id) {
            uint32_t sz;

            d[i].kind = AGX_CD_D_BUFFER;
            d[i].cls = 2;
            cbv_range(st, AGX_D11_S_CS, i, id, &d[i].va, &sz);
            d[i].size = sz;
        }
    }
    agx_flist_set_compute_table(l, 0, d, AGX_D11_NCB);
    memset(d, 0, sizeof d);
    for (i = 0; i < AGX_CD_MAX_TABLE; i++) {                   /* param 1: t0..t15 */
        agx_d11_view *v = st->srv[AGX_D11_S_CS][i];
        agx_d11_ident *id = agx_d11_view_ident(v);

        if (!id)
            continue;
        if (v->d.is_buffer)
            cd_buffer(&d[i], 0, v, id);
        else
            cd_texture(&d[i], 0, v, id);
    }
    agx_flist_set_compute_table(l, 1, d, AGX_CD_MAX_TABLE);
    memset(d, 0, sizeof d);
    for (i = 0; i < AGX_D11_NUAV; i++) {                       /* param 2: u0..u7 */
        agx_d11_view *v = st->uav_cs[i];
        agx_d11_ident *id = agx_d11_view_ident(v);

        if (!id)
            continue;
        if (v->d.is_buffer)
            cd_buffer(&d[i], 1, v, id);
        else
            cd_texture(&d[i], 1, v, id);
        if (v->d.ctr_cell) {     /* GG5SPEC K.2: the counter of uN is the cell's address (binding class 8) */
            d[i].ctr_va = agx_d11_ctr_va(s, v->d.ctr_cell);
            agx_d11_touch(c, s->ctr_pool, AGX_D11_A_GW);
        }
    }
    agx_flist_set_compute_table(l, 2, d, AGX_D11_NUAV);
    for (i = 0; i < AGX_D11_NSMP; i++)
        if (st->smp[AGX_D11_S_CS][i] && once(s, LG_CSSMP))
            slog(s, "d3d11 dispatch: compute samplers are not built yet (s%u): the table stays empty", (unsigned)i);
    for (i = 0; i < AGX_D11_NSRV / 32u; i++)
        st->srv_dirty[AGX_D11_S_CS][i] = 0;
    st->cb_dirty[AGX_D11_S_CS] = 0;
    st->uav_dirty &= 0x00ffu;
    return 0;
}

static int dispatch_front(agx_d11_ctx *c)
{
    agx_d11_sdev *s = c ? c->sdev : NULL;
    int attempt;

    if (!s)
        return 1;
    for (attempt = 0; attempt < 4; attempt++) {
        int rc;

        agx_d11_set_kind(c, AGX_D11_KIND_COMPUTE);             /* may flush (H4) */
        rc = dispatch_prep(c, s);
        if (rc >= 0)
            return rc;
    }
    return 1;
}

void agx_d11_dispatch(agx_d11_ctx *c, uint32_t x, uint32_t y, uint32_t z)
{
    if (dispatch_front(c))
        return;
    agx_flist_dispatch(&c->list, x, y, z);
    agx_d11_stats_dispatch(c, x, y, z);
    c->ops_since_flush++;
}

void agx_d11_dispatch_indirect(agx_d11_ctx *c, agx_d11_res *args, uint32_t args_offset)
{
    agx_d11_ident *id = args ? args->cur : NULL;

    if (!id || !c || indirect_front(c, id, 1, 0))
        return;
    agx_flist_dispatch_indirect(&c->list, 1, id->va + args_offset, 12u, 0);
    c->ops_since_flush++;
}

/* ---------------- GenMips (N2.6) ---------------- */

int agx_d11_genmips_plan(const agx_d11_ident *id, uint32_t level, uint32_t id_prev, uint32_t id_cur, agx_srv *src, agx_target *dst, agx_rect *srcr, agx_rect *dstr)
{
    const agx_gen1_texfmt *tf;
    const agx_gen1_rtfmt *rf;
    uint32_t pw, ph, w, h;

    if (!id || !level || !id->width || !id->height)
        return -1;
    tf = agx_gen1_tex_format(id->dxgi_format);
    rf = agx_gen1_rt_format(id->dxgi_format);
    if (!tf || !rf || tf->bw > 1u)
        return -1;
    pw = (id->width >> (level - 1u)) ? (id->width >> (level - 1u)) : 1u;
    ph = (id->height >> (level - 1u)) ? (id->height >> (level - 1u)) : 1u;
    w = (id->width >> level) ? (id->width >> level) : 1u;
    h = (id->height >> level) ? (id->height >> level) : 1u;
    memset(src, 0, sizeof *src);
    src->resource_id = id_prev;
    src->gpu_va = id->va + (level == 1u ? 0u : agx_gen1_mip_offset(tf, id->width, id->height, level - 1u));
    src->size_bytes = id->size;
    src->width = pw;
    src->height = ph;
    src->pitch_bytes = level == 1u ? id->pitch : agx_gen1_mip_pitch(tf, id->width, level - 1u);
    src->dxgi_format = src->view_format = id->dxgi_format;
    src->layout = level == 1u ? id->layout : AGX_LAYOUT_LINEAR;
    src->mip_levels = 1;
    src->swizzle = SWZ_IDENTITY;
    src->linrt = level == 1u ? id->linrt : 1u;
    src->nocomp = level == 1u ? id->nocomp : 0u;     /* TYPELESS2 */
    memset(dst, 0, sizeof *dst);
    dst->gpu_va = id->va + agx_gen1_mip_offset(tf, id->width, id->height, level);
    dst->size_bytes = id->size;
    dst->width = w;
    dst->height = h;
    dst->pitch_bytes = agx_gen1_mip_pitch(tf, id->width, level);
    dst->format = agx_gen1_rt_abi(rf);
    dst->dxgi_format = id->dxgi_format;
    dst->resource_id = id_cur;
    dst->layout = AGX_LAYOUT_LINEAR;
    dst->linrt = 1;
    srcr->left = 0; srcr->top = 0; srcr->right = (int32_t)pw; srcr->bottom = (int32_t)ph;
    dstr->left = 0; dstr->top = 0; dstr->right = (int32_t)w; dstr->bottom = (int32_t)h;
    return 0;
}

/* ---------------- GENMIPS (AGX_GG_GENMIPS, GENMIPS.md): GenerateMips as one box-filter dispatch per (slice, level) ---------------- */

#include "agxumd_genmips_cs.h"

static void gm_words(uint8_t out[32], const uint32_t w[8])
{
    uint32_t i;

    for (i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)w[i]; out[4 * i + 1] = (uint8_t)(w[i] >> 8); out[4 * i + 2] = (uint8_t)(w[i] >> 16); out[4 * i + 3] = (uint8_t)(w[i] >> 24);
    }
}

/* The three states of one dispatch (G6DEC section 3, Apple's generateMipmaps, per level k = `level` >= 1 and slice): src = the read state of level k - 1 (levels k-1..k-1, the one B of Apple's read-state array),
 * dst_read = the read twin of the destination (A: levels k..k), dst_write = the write state (levels_m1 = levels - 1, level field k).  Every slice is its own 2-D state at the slice's base and tag
 * (g6_genmips_arr: base +0x1800 / +0x3000, tag +0x10 per slice).  0, or -1 for a shape / format outside the RTVIEW layout. */
/* GENMIPS4: plain != 0 builds the three states in the uncompressed form (agx_rtview.nocomp: w1 b29 / w3 b31 clear, no tag word) over the same chain; the CPU codec's tags stay 0x7f, so the plane is read as raw tiles */
int agx_d11_genmips_states_ex(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, uint32_t slice, uint32_t level, uint64_t alloc_va, int plain, uint8_t src[32], uint8_t dst_read[32], uint8_t dst_write[32])
{
    agx_rtview vs, vd;
    uint32_t r[8], wr[8], ar[8], dummy[8];
    const agx_fmt *f = agx_fmt_get(dxgi);

    if (!f || level == 0 || level >= mips)
        return -1;
    if (agx_rtview_make(AGX_D11_DIM_TEX2D, w, h, layers, mips, f, level - 1u, slice, &vs) != 0 || agx_rtview_make(AGX_D11_DIM_TEX2D, w, h, layers, mips, f, level, slice, &vd) != 0)
        return -1;
    if (plain)
        vs.nocomp = vd.nocomp = 1;
    if (agx_gen1_rtview_states(dxgi, &vs, alloc_va, dummy, r) != 0 || agx_gen1_rtview_states(dxgi, &vd, alloc_va, wr, ar) != 0)
        return -1;
    gm_words(src, r);
    gm_words(dst_read, ar);
    gm_words(dst_write, wr);
    return 0;
}

int agx_d11_genmips_states(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, uint32_t slice, uint32_t level, uint64_t alloc_va, uint8_t src[32], uint8_t dst_read[32], uint8_t dst_write[32])
{
    return agx_d11_genmips_states_ex(dxgi, w, h, layers, mips, slice, level, alloc_va, 0, src, dst_read, dst_write);
}

static int gm_sig_build(agx_cd_sig *sig)
{
    agx_bind_range r[2];
    agx_bind_param p[3];

    memset(r, 0, sizeof r);
    memset(p, 0, sizeof p);
    p[0].kind = AGX_BIND_PARAM_CONSTANTS;                      /* b0 = {src w, src h, dst w, dst h} */
    p[0].shader_register = 0;
    p[0].num32 = 4;
    r[0].type = AGX_BIND_RANGE_SRV;  r[0].num = 1;             /* t0 = level k - 1 */
    r[1].type = AGX_BIND_RANGE_UAV;  r[1].num = 1;             /* u0 = level k */
    p[1].kind = AGX_BIND_PARAM_TABLE;  p[1].ranges = &r[0];  p[1].nranges = 1;
    p[2].kind = AGX_BIND_PARAM_TABLE;  p[2].ranges = &r[1];  p[2].nranges = 1;
    return agx_cd_sig_build(sig, p, 3);
}

/* host tests (no compiler): the box-filter pipeline of this device is the given id */
void agx_d11_genmips_set_pso(agx_d11_ctx *c, uint32_t pso)
{
    if (c && c->sdev) {
        c->sdev->gm_pso = pso;
        c->sdev->gm_state = 1;
    }
}

/* the GPU path of GenerateMips over an RTVIEW chain (the allocation holds every level and slice compressed): 0 = recorded, -1 = refused (nothing recorded, the chain is left as it was) */
static int genmips_gpu(agx_d11_ctx *c, agx_d11_sdev *s, agx_d11_ident *id, const agx_d11_res *r, const agx_d11_view *v)
{
    agx_flist *l = &c->list;
    const uint32_t nm = r->mips, layers = r->array ? r->array : 1u;
    /* RTVGEN: GenerateMips fills the levels BELOW the view's most detailed mip from it (Wine test_generate_mips tests 7 / 9: base level 1 of a 7-level chain), over the view's slices of an array */
    const uint32_t lv0 = v->d.mip < nm ? v->d.mip : 0u;
    const uint32_t last = (v->d.nmips && v->d.nmips < nm - lv0) ? lv0 + v->d.nmips - 1u : nm - 1u;
    const uint32_t sl0 = (layers > 1u && v->d.nslices && v->d.first_slice < layers) ? v->d.first_slice : 0u;
    const uint32_t sl1 = (layers > 1u && v->d.nslices && sl0 + v->d.nslices < layers) ? sl0 + v->d.nslices : layers;
    agx_cd_sig sig;
    uint32_t lid, k, sl;
    int attempt;
    const int plain = agx_kmt_knob("AGXUMD_GENMIPS_PLAIN", "GenmipsPlain", 0) != 0;   /* GENMIPS4: the deciding run: the same dispatches over uncompressed states */

    if (r->dim != AGX_D11_DIM_TEX2D || r->samples > 1u || !agx_gen1_rt_format(r->dxgi_format) || !agx_fmt_get(r->dxgi_format)) {
        agx_skip_note(AGX_SK_GENMIPS_LEVEL);
        slog(s, "d3d11 genmips: skipped, the GPU path serves 2-D render-target formats (dim %u, format %u)", (unsigned)r->dim, (unsigned)r->dxgi_format);
        return -1;
    }
    if (strstr(agx_fmt_get(r->dxgi_format)->name, "INT")) {      /* RTVGEN: an integer format has no box filter: D3D leaves the chain as it was (Wine test 9, R8G8B8A8_UINT: levels stay 0) */
        slog(s, "d3d11 genmips: skipped, format %u is an integer format (nothing to generate)", (unsigned)r->dxgi_format);
        return 0;
    }
    if (last <= lv0)
        return 0;
    if (s->gm_state == 0) {
        char why[160];
        uint32_t pid = s->next_cpso++;

        why[0] = 0;
        if (agx_front_cpso_create(s->front, pid, agx_genmips_cs, sizeof agx_genmips_cs, why, sizeof why) == AGX_FRONT_OK) {
            s->gm_pso = pid;
            s->gm_state = 1;
            s->st.cpso_created++;
        } else {
            s->gm_state = -1;
            slog(s, "d3d11 genmips: the box-filter kernel was refused by the compiler (%s)", why);
        }
    }

    if (s->gm_state != 1 || gm_sig_build(&sig) != 0) {
        agx_skip_note(AGX_SK_GENMIPS_LEVEL);
        return -1;
    }
    for (k = lv0 + 1u; k <= last; k++) {                     /* refuse the whole chain before recording a dispatch of it */
        uint8_t a[32], b[32], w[32];

        if (agx_d11_genmips_states_ex(r->dxgi_format, r->width, r->height, layers, nm, 0, k, id->va, plain, a, b, w) != 0) {
            agx_skip_note(AGX_SK_GENMIPS_LEVEL);
            slog(s, "d3d11 genmips: level %u refused (format %u, %ux%u, %u slice(s)): the chain is left as it was", (unsigned)k, (unsigned)r->dxgi_format, (unsigned)r->width, (unsigned)r->height, (unsigned)layers);
            return -1;
        }
    }
    for (attempt = 0; attempt < 4; attempt++) {
        int first = 1;

        agx_d11_set_kind(c, AGX_D11_KIND_COMPUTE);             /* may flush (H4) */
        lid = c->list_id;
        if (id->use_list == lid && (id->use_bits & AGX_D11_U_GW))
            agx_flist_barrier(l, id->id, AGX_D11_ST_UAV, AGX_D11_ST_UAV);   /* the chain was written earlier in this list (the level 0 render) */
        touch_ident(c, id, AGX_D11_A_GR);
        if (c->list_id != lid)
            continue;
        touch_ident(c, id, AGX_D11_A_GW);
        if (c->list_id != lid)
            continue;
        for (k = lv0 + 1u; k <= last; k++)
            for (sl = sl0; sl < sl1; sl++) {
                agx_cd_desc d;
                uint32_t pw[4];
                const uint32_t sw = (r->width >> (k - 1u)) ? (r->width >> (k - 1u)) : 1u, sh = (r->height >> (k - 1u)) ? (r->height >> (k - 1u)) : 1u;
                const uint32_t dw = (r->width >> k) ? (r->width >> k) : 1u, dh = (r->height >> k) ? (r->height >> k) : 1u;
                uint8_t a[32], b[32], w[32];

                if (agx_d11_genmips_states_ex(r->dxgi_format, r->width, r->height, layers, nm, sl, k, id->va, plain, a, b, w) != 0)
                    return -1;
                if (!first)
                    agx_flist_barrier(l, id->id, AGX_D11_ST_UAV, AGX_D11_ST_UAV);   /* level k reads what the previous dispatch wrote (0x60001160 between the launches) */
                first = 0;
                agx_flist_set_compute_root_signature(l, GM_SIG_ID, &sig);
                agx_flist_set_compute_pipeline(l, s->gm_pso);
                pw[0] = sw; pw[1] = sh; pw[2] = dw; pw[3] = dh;
                agx_flist_set_compute_root_consts(l, 0, 0, 4, pw);
                memset(&d, 0, sizeof d);
                d.kind = AGX_CD_D_TEXTURE; d.cls = 0; d.va = id->va; d.size = id->size; d.ext = 1;
                memcpy(d.state, a, 32);
                agx_flist_set_compute_table(l, 1, &d, 1);
                memset(&d, 0, sizeof d);
                d.kind = AGX_CD_D_TEXTURE; d.cls = 1; d.va = id->va; d.size = id->size; d.ext = 1;
                memcpy(d.state, w, 32);
                memcpy(d.rstate, b, 32);
                d.has_rstate = 1;
                agx_flist_set_compute_table(l, 2, &d, 1);
                agx_flist_dispatch(l, (dw + 7u) / 8u, (dh + 7u) / 8u, 1);
                c->ops_since_flush++;
            }
        slog(s, "d3d11 genmips: GPU box-filter compute, %u level(s) x %u slice(s) of identity %u (GENMIPS%s)", (unsigned)(last - lv0), (unsigned)(sl1 - sl0), (unsigned)id->id, plain ? ", PLAIN states (AGXUMD_GENMIPS_PLAIN)" : "");
        agx_d11_rtview_raw_log(c->d11, (agx_d11_res *)r, "recorded");
        return 0;
    }
    return -1;
}

int agx_d11_genmips(agx_d11_ctx *c, agx_d11_view *v)
{
    agx_d11_sdev *s = c ? c->sdev : NULL;
    agx_d11_ident *id = agx_d11_view_ident(v);
    uint32_t nm, lv, prev, cur, lid;
    int attempt;

    if (!s || !id || !v->res)
        return -1;
    if ((memonly_view(v) || v->res->cur->l3d) && v->res->dim == AGX_D11_DIM_TEX3D && c->d11) {   /* GENMIPS3D: a CPU 2x2x2 box filter of the 3-D chain */
        const uint32_t nmm = v->res->mips ? v->res->mips : 1u;
        const uint32_t lv0 = v->d.mip < nmm ? v->d.mip : 0u;
        const uint32_t last = (v->d.nmips && v->d.nmips < nmm - lv0) ? lv0 + v->d.nmips - 1u : nmm - 1u;
        int rc3 = last > lv0 ? agx_d11_mem_genmips3d(c->d11, v->res, lv0, last) : 0;

        slog(s, "d3d11 genmips: CPU box filter of a 3-D chain, levels %u..%u (GENMIPS3D): %s", (unsigned)lv0, (unsigned)last, rc3 ? "refused" : "done");
        if (rc3 == 0)
            return 0;
    }
    if (memonly_view(v)) {                                   /* GG1: no GPU path for the shape: logged and skipped (phase 2 adds the GPU chain) */
        agx_skip_note_why(AGX_SK_GENMIPS_MEMONLY, v->res->cur->gpu_why ? v->res->cur->gpu_why : "no GPU path");
        slog(s, "d3d11 genmips: skipped, the view is over a MEMORY-ONLY resource (%s)", v->res->cur->gpu_why ? v->res->cur->gpu_why : "no GPU path");
        return -1;
    }
    nm = v->res->mips ? v->res->mips : 1u;
    if (nm < 2u)
        return 0;
    if (id->rtview)   /* GENMIPS: our own box-filter dispatches over the compressed chain (any slice count) */
        return genmips_gpu(c, s, id, v->res, v);
    if (v->res->array > 1u || v->res->samples > 1u) {
        agx_skip_note(AGX_SK_GENMIPS_ARRAY);
        slog(s, "d3d11 genmips: array / multisampled textures are not handled: skipped");
        return -1;
    }
    if (id->rtview) {                                        /* RTVFIX: the blit chain writes LINEAR levels at the linear chain offsets and reads level 0 with a one-level tag address; an RTVIEW allocation is the
                                                              * GPU-tiled compressed chain with one tag plane behind all levels (hardware fact): skipped, the chain is left as it was */
        agx_skip_note(AGX_SK_GENMIPS_RTV);
        slog(s, "d3d11 genmips: skipped, the texture is a compressed render-target chain of its own (AGX_GG_RTVIEW): the linear blit chain does not match its layout (RTVFIX.md)");
        return -1;
    }
    for (attempt = 0; attempt < 4; attempt++) {
        agx_d11_set_kind(c, AGX_D11_KIND_RENDER);
        lid = c->list_id;
        touch_ident(c, id, AGX_D11_A_GR);
        if (c->list_id != lid)
            continue;
        touch_ident(c, id, AGX_D11_A_GW);
        if (c->list_id != lid)
            continue;
        prev = id->id;
        for (lv = 1; lv < nm; lv++) {
            agx_srv src;
            agx_target dst;
            agx_rect sr, dr;

            cur = s->d11 ? s->d11->ident_counter++ : 0x70000000u + lv;     /* never reused: a distinct id for the core's own-attachment check */
            if (agx_d11_genmips_plan(id, lv, prev, cur, &src, &dst, &sr, &dr) != 0 || agx_flist_blit(&c->list, &src, &sr, &dst, &dr, 1) != 0) {
                agx_skip_note(AGX_SK_GENMIPS_LEVEL);
                slog(s, "d3d11 genmips: level %u refused (format %u): the chain is left as it was", (unsigned)lv, (unsigned)id->dxgi_format);
                return -1;
            }
            prev = cur;
            c->ops_since_flush++;
        }
        slog(s, "d3d11 genmips: GPU blit chain, %u levels of identity %u (N2.6 decision: blit passes with sub-identities, not the CPU filter)", (unsigned)(nm - 1u), (unsigned)id->id);
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------------------------------------ */
/* ClearView (D3D11.1) and ClearUnorderedAccessViewUint / Float (INTEGRATION.md 152)                  */
/* ------------------------------------------------------------------------------------------------ */

/* The CPU clear of a texture's rectangles (the op of the D3D12 UAV clear: linear, compressed and twiddled-in-place targets, run_uav_clear).  A PRE op: the tracker flushes first when the
 * list's GPU work used the identity (H2), so the clear lands after it.  The rectangles are clipped to the level; more than AGX_UCLR_MAX_RECTS go in several ops. */
static void cpu_clear_texture(agx_d11_ctx *ctx, agx_d11_ident *id, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, const uint8_t pat[16], uint32_t elem, const agx_rect *rects, uint32_t nrects)
{
    agx_uav_clear c;
    uint32_t done = 0;

    if (id->gpu_only) {     /* P9HANG round 20: no CPU view (VidMm rule 0x33bb): run_uav_clear could not lock it and the whole list failed (168: dwm's ClearView of its shared 1024x1024 UAV, class 3) */
        static unsigned logged;

        if (agx_d11_gpu_only_fill(ctx->d11, id, va, w, h, dxgi, pat, elem, rects, nrects) == 0) {
            if (logged++ < 16 && ctx->log)
                ctx->log("d3d11 clear: the GPU-only %ux%u texture (va 0x%llx, format %u, %u rectangles) is cleared by a copy pass", (unsigned)w, (unsigned)h, (unsigned long long)va, (unsigned)dxgi, (unsigned)nrects);
        } else if (ctx->log) {
            agx_skip_note(AGX_SK_CLEAR_GPUONLY);
            ctx->log("d3d11 clear: the GPU-only %ux%u texture (va 0x%llx, format %u) has no copy-pass clear: dropped (the list keeps running)", (unsigned)w, (unsigned)h, (unsigned long long)va, (unsigned)dxgi);
        }
        return;
    }
    memset(&c, 0, sizeof c);
    c.resource_id = id->id;
    c.va = va;
    c.width = w;
    c.height = h;
    c.pitch = id->pitch;
    c.layout = id->layout;
    c.dxgi_format = dxgi;
    c.mips = id->mips ? id->mips : 1u;
    c.linrt = id->linrt;
    c.elem_bytes = elem;
    memcpy(c.pattern, pat, 16);
    do {
        uint32_t n = nrects - done > AGX_UCLR_MAX_RECTS ? AGX_UCLR_MAX_RECTS : nrects - done;

        c.nrects = n;
        if (n)
            memcpy(c.rects, rects + done, n * sizeof c.rects[0]);
        agx_d11_uav_clear(ctx, id, &c);
        done += n;
    } while (done < nrects);
}

static int rects_cover(const agx_rect *r, uint32_t n, uint32_t w, uint32_t h)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        if (r[i].left <= 0 && r[i].top <= 0 && r[i].right >= (int32_t)w && r[i].bottom >= (int32_t)h)
            return 1;
    return 0;
}


/* GG1: the CPU clear of a view over a MEMORY-ONLY texture: every slice (or 3-D slice) of the view's mip level, `rects` in texels (NULL / 0 = the whole level).  `pat` / `elem` = the packed element.
 * 0 = filled, -1 = not possible (logged by the caller) */
static int memonly_fill_view(agx_d11_ctx *ctx, agx_d11_view *v, const uint8_t *pat, uint32_t elem, const agx_rect *rects, uint32_t nrects)
{
    const agx_d11_res *res = v->res;
    const uint32_t mip = v->d.mip == 0xffffu ? 0u : v->d.mip;
    uint32_t first = v->d.first_slice, n = v->d.nslices ? v->d.nslices : 1u, k;

    if (res->dim == AGX_D11_DIM_TEX3D) {                       /* a 3-D view's slices are depth slices of its level */
        for (k = 0; k < n; k++)
            if (agx_d11_mem_fill(ctx->d11, v->res, mip, 0, first + k, pat, elem, rects, nrects) != 0)
                return -1;
        return 0;
    }
    for (k = 0; k < n; k++)
        if (agx_d11_mem_fill(ctx->d11, v->res, mip, first + k, 0, pat, elem, rects, nrects) != 0)
            return -1;
    return 0;
}

/* ClearRenderTargetView / ClearView of an RTV / UAV (float colour) or ClearUnorderedAccessView over a MEMORY-ONLY texture.  Returns 1 = handled (filled, or skipped and logged), 0 = not a memory-only view */
int agx_d11_clear_memonly(agx_d11_ctx *ctx, agx_d11_view *v, int is_float, const uint32_t u[4], const float f[4], const agx_rect *rects, uint32_t nrects)
{
    uint8_t pat[16];
    uint32_t elem = 0, dxgi;
    const char *why = "";

    if (!ctx || !(memonly_view(v) || uavtex_view(v) || rtview_cpu_clear_view(v)))
        return 0;
    dxgi = v->d.format ? v->d.format : v->res->dxgi_format;
    if (v->d.kind == AGX_D11_VK_DSV) {
        why = "depth-stencil clears of a memory-only texture are not packed on the CPU";
    } else if (v->d.kind == AGX_D11_VK_UAV && !is_float) {
        static const float fz[4] = { 0, 0, 0, 0 };

        if (agx_uav_clear_pack(dxgi, 0, 0, u, fz, pat, &elem, &why) == 0 && memonly_fill_view(ctx, v, pat, elem, rects, nrects) == 0)
            return 1;
        if (!why[0])
            why = "the element size of the view differs from the resource's";
    } else if (v->d.kind == AGX_D11_VK_UAV && agx_uav_clear_pack(dxgi, 0, 1, (const uint32_t[4]){ 0, 0, 0, 0 }, f, pat, &elem, &why) == 0 &&
               memonly_fill_view(ctx, v, pat, elem, rects, nrects) == 0) {
        return 1;                                              /* GG5SPEC T.5: the float clear of a UAV texture with the UAV clear packs (R11G11B10_FLOAT, R16G16 UNORM / SNORM ...), every slice and mip of the view */
    } else {
        const agx_fmt *fm = agx_fmt_get(dxgi);
        agx_fmt srgbfm;

        if (fm && fm->pack == AGX_FMTP_NONE && (dxgi == 29u || dxgi == 91u || dxgi == 93u)) {
            srgbfm = *fm;                                      /* SRGBCLR: the sRGB 8-bit rows pack on the CPU (the static table is untouched) */
            srgbfm.pack = AGX_FMTP_SRGB8;
            srgbfm.nch = 4;
            srgbfm.bgr = dxgi != 29u;
            fm = &srgbfm;
        }
        elem = fm ? agx_fmt_pack_rgba(fm, f, pat) : 0;
        if (elem && memonly_fill_view(ctx, v, pat, elem, rects, nrects) == 0)
            return 1;
        why = elem ? "the element size of the view differs from the resource's" : "format has no trivial CPU pack";
    }
    agx_skip_note(AGX_SK_CLEAR_MEMONLY);
    if (ctx->log)
        ctx->log("d3d11 clear: a clear of a memory-only texture (fmt %u view kind %u, %ux%u) is skipped: %s", (unsigned)dxgi, (unsigned)v->d.kind, (unsigned)v->res->width, (unsigned)v->res->height, why);
    return 1;
}

int agx_d11_clear_view(agx_d11_ctx *ctx, agx_d11_view *v, const float color[4], const agx_rect *rects, uint32_t nrects)
{
    agx_d11_ident *id;
    const char *why = "";
    uint8_t pat[16];
    uint32_t elem = 0, zero[4] = { 0, 0, 0, 0 };

    if (!ctx || !v || v->magic != AGX_D11_VIEW_MAGIC || !v->res)
        return 0;                                          /* a null view: nothing to clear */
    id = agx_d11_view_ident(v);
    if (!id)
        return 0;
    if (memonly_view(v) || uavtex_view(v) || rtview_cpu_clear_view(v)) {
        (void)agx_d11_clear_memonly(ctx, v, 1, NULL, color, rects, nrects);
        return 0;
    }
    if (v->d.kind == AGX_D11_VK_RTV) {
        const agx_target *t = agx_d11_view_target(v);

        if (!t) {
            agx_skip_note(AGX_SK_CLEARVIEW_UNRES);
            if (ctx->log)
                ctx->log("d3d11 ClearView: the render target view cannot be resolved (refused, the clear is dropped)");
            return -1;
        }
        if (t->rtv.on && !(agx_gg_bits() & AGX_GG_GPUCLEAR)) {
            agx_skip_note(AGX_SK_CLEARVIEW_GPUCLEAR);
            if (ctx->log)
                ctx->log("d3d11 ClearView: a view of level %u slice %u needs AGX_GG_GPUCLEAR (the clear is dropped)", (unsigned)t->rtv.level, (unsigned)t->rtv.slice);
            return -1;
        }
        if (nrects == 0 || !rects || rects_cover(rects, nrects, t->width, t->height)) {
            agx_d11_clear_rtv(ctx, id, t, color);          /* the whole view: the GPU clear pass, as ClearRenderTargetView */
            return 0;
        }
        if (t->rtv.on) {                                   /* GG3V R.4: the CPU texel fill does not know a compressed subresource; the rectangle quads (one internal draw per rectangle) are not built yet */
            agx_skip_note(AGX_SK_CLEARVIEW_RECTS);
            if (ctx->log)
                ctx->log("d3d11 ClearView: %u partial rectangles of a view of level %u slice %u have no GPU path yet (the clear is dropped; AGX_GG_GPUCLEAR whole-view clears only)", (unsigned)nrects, (unsigned)t->rtv.level, (unsigned)t->rtv.slice);
            return -1;
        }
        {
            /* P9HANG round 23: A8_UNORM (65) is r8 storage holding alpha (round 21a): its rectangles clear as R8_UNORM with the colour's alpha (explorer 171: 26 dropped clears of the 704x704 /
             * 32x32 glyph surfaces); a GPU-only one keeps 65 for the copy-pass fill, whose A8 source / target pair moves that byte (round 22 blit_format) */
            const float a8[4] = { color[3], 0.0f, 0.0f, 0.0f };
            const uint32_t pf = t->dxgi_format == 65u ? 61u : t->dxgi_format;

            if (agx_uav_clear_pack(pf, 0, 1, zero, pf != t->dxgi_format ? a8 : color, pat, &elem, &why) != 0) {
                agx_skip_note(AGX_SK_CLEARVIEW_RECTFMT);
                if (ctx->log)
                    ctx->log("d3d11 ClearView: %u rectangles of a render target of format %u cannot be cleared on the CPU: %s (the clear is dropped)", (unsigned)nrects, (unsigned)t->dxgi_format, why);
                return -1;
            }
            cpu_clear_texture(ctx, id, t->gpu_va, t->width, t->height, id->gpu_only ? t->dxgi_format : pf, pat, elem, rects, nrects);
        }
        return 0;
    }
    if (v->d.kind == AGX_D11_VK_UAV && !v->d.is_buffer && v->d.mip == 0) {
        uint32_t dxgi = v->d.format ? v->d.format : v->res->dxgi_format, w = id->width ? id->width : v->res->width, h = id->height ? id->height : v->res->height;
        uint32_t s, slices = v->d.nslices > 1u && v->res->array > 1u ? v->d.nslices : 1u, slice_bytes = v->res->array > 1u && id->size ? (uint32_t)(id->size / v->res->array) : 0;

        if (agx_uav_clear_pack(dxgi, 0, 1, zero, color, pat, &elem, &why) != 0) {
            agx_skip_note(AGX_SK_CLEARVIEW_UAV);
            if (ctx->log)
                ctx->log("d3d11 ClearView: the unordered access view of format %u cannot be cleared: %s (the clear is dropped)", (unsigned)dxgi, why);
            return -1;
        }
        for (s = 0; s < slices; s++)
            cpu_clear_texture(ctx, id, id->va + (uint64_t)(v->d.first_slice + s) * slice_bytes, w, h, dxgi, pat, elem, rects, rects ? nrects : 0);
        return 0;
    }
    if (ctx->log)
        ctx->log("d3d11 ClearView: view kind %u (buffer, mip > 0, depth or video view) has no clear here: accepted, nothing cleared", (unsigned)v->d.kind);
    return 0;                                              /* D3D11.1: other views are undefined / unsupported for ClearView; never a device error */
}

int agx_d11_clear_uav(agx_d11_ctx *ctx, agx_d11_view *v, int is_float, const uint32_t u[4], const float f[4])
{
    agx_d11_ident *id;
    const char *why = "";
    uint8_t pat[16];
    uint32_t elem = 0, dxgi;
    static const float fz[4] = { 0, 0, 0, 0 };
    static const uint32_t uz[4] = { 0, 0, 0, 0 };

    if (!ctx || !v || v->magic != AGX_D11_VIEW_MAGIC || !v->res || v->d.kind != AGX_D11_VK_UAV)
        return 0;
    id = agx_d11_view_ident(v);
    if (!id)
        return 0;
    if (memonly_view(v) || uavtex_view(v)) {
        (void)agx_d11_clear_memonly(ctx, v, is_float, u, f, NULL, 0);
        return 0;
    }
    dxgi = v->d.format ? v->d.format : v->res->dxgi_format;
    if (agx_uav_clear_pack(dxgi, v->d.is_buffer && dxgi == 39, is_float, is_float ? uz : u, is_float ? f : fz, pat, &elem, &why) != 0) {
        agx_skip_note(AGX_SK_CLEARUAV_FMT);
        if (ctx->log)
            ctx->log("d3d11 ClearUnorderedAccessView%s: format %u: %s (the clear is dropped)", is_float ? "Float" : "Uint", (unsigned)dxgi, why);
        return -1;
    }
    if (v->d.is_buffer) {
        agx_uav_clear c;
        uint32_t eb = v->d.elem_bytes ? v->d.elem_bytes : elem;

        memset(&c, 0, sizeof c);
        c.resource_id = id->id;
        c.is_buffer = 1;
        c.va = id->va + (uint64_t)v->d.first_elem * eb;
        c.bytes = v->d.num_elem ? (uint64_t)v->d.num_elem * eb : (id->size > (uint64_t)v->d.first_elem * eb ? id->size - (uint64_t)v->d.first_elem * eb : 0);
        c.elem_bytes = elem;
        memcpy(c.pattern, pat, 16);
        agx_d11_uav_clear(ctx, id, &c);
        return 0;
    }
    if (v->d.mip != 0) {
        if (ctx->log)
            ctx->log("d3d11 ClearUnorderedAccessView: mip %u of a texture view is not cleared (only level 0)", (unsigned)v->d.mip);
        return -1;
    }
    {
        uint32_t s, w = id->width ? id->width : v->res->width, h = id->height ? id->height : v->res->height;
        uint32_t slices = v->d.nslices > 1u && v->res->array > 1u ? v->d.nslices : 1u, slice_bytes = v->res->array > 1u && id->size ? (uint32_t)(id->size / v->res->array) : 0;

        /* P9HANG round 19: a GPU-only texture (VidMm refused it CPU-visible: dwm's shared 1024x1024 compressed target, rule 0x33bb) cannot be cleared on the CPU (run_uav_clear cannot lock it, the
         * list failed with class 3 and dwm rebuilt its device).  A single-slice level 0 of a render-target format is cleared by the GPU instead: the clear pass of ClearRenderTargetView (load
         * action Clear of a zero-area draw, front null_draw_passes), as a GPU clear in a pass.  Uint on an 8-bit UNORM format: D3D11 writes the low 8 bits of each value, the pass takes v / 255. */
        if (id->gpu_only && v->res->array <= 1u) {
            const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);
            float c[4];
            int ok = rf != NULL;

            for (s = 0; s < 4; s++)
                c[s] = is_float ? f[s] : (float)(u[s] & 0xffu) / 255.0f;
            if (!is_float)
                ok = ok && (dxgi == 28 || dxgi == 87 || dxgi == 88);
            if (ok) {
                agx_target t;

                memset(&t, 0, sizeof t);
                t.gpu_va = id->va;
                t.size_bytes = id->size;
                t.width = w;
                t.height = h;
                t.pitch_bytes = id->pitch;
                t.format = agx_gen1_rt_abi(rf);
                t.dxgi_format = dxgi;
                t.resource_id = id->id;
                t.layout = id->layout;
                t.linrt = id->linrt;
                t.nocomp = id->nocomp;       /* TYPELESS2 */
                if (ctx->log)
                    ctx->log("d3d11 ClearUnorderedAccessView%s: the GPU-only %ux%u texture (va 0x%llx, format %u) is cleared by a GPU clear pass", is_float ? "Float" : "Uint", (unsigned)w, (unsigned)h,
                             (unsigned long long)id->va, (unsigned)dxgi);
                agx_d11_clear_rtv(ctx, id, &t, c);
                return 0;
            }
        }
        for (s = 0; s < slices; s++)
            cpu_clear_texture(ctx, id, id->va + (uint64_t)(v->d.first_slice + s) * slice_bytes, w, h, dxgi, pat, elem, NULL, 0);
    }
    return 0;
}
