// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_cfront.c - see agxumd_cfront.h */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_cfront.h"
#include "agxumd_gg.h"
#include "agxumd_gen1.h"

#define CF_MAX_PSO 64u

typedef struct cf_pso {
    uint32_t id;                       /* 0 = free */
    const agx_rtc_prog *prog;          /* the compiler cache's (lives with the front) or &own */
    agx_rtc_prog own;                  /* a registered copy (pso_add) */
    int owned;
} cf_pso;

typedef struct cf_slot {
    agx_kmt_alloc a;                   /* the CS buffer at AGX_CS_VA_BASE + i * AGX_CS_VA_STRIDE, mapped when first used, kept */
    uint64_t fence;                    /* of its last submission */
    int mapped;
    agx_kmt_alloc ta;                  /* the texture shadow of the slot (agx_cfront_set_reader), mapped when first used */
    int tmapped;
} cf_slot;

struct agx_cfront {
    agx_kmt *kmt;
    agx_rtc *rtc;
    agx_cfront_log_fn log;
    void *log_user;
    cf_pso pso[CF_MAX_PSO];
    cf_slot ring[AGX_CS_RING];
    uint32_t next, runs, chains;
    uint32_t hints;     /* PERF.md item 2: for the next run only */
    int (*rd)(void *u, uint64_t va, size_t len, void *out);
    void *rd_user;
    int (*wr)(void *u, uint64_t va, size_t len, const void *in);
    void *wr_user;
    uint32_t writebacks;
    int cpu_wrote;      /* INTEGRATION.md 029: the last run wrote CPU data into application memory (the RW texture write-back): the next run cleans every extent */
    agx_va_range sc[AGX_SUBMIT_MAX_RANGES];   /* PERF.md section 7: the range table for the next run (clean first) */
    uint32_t sc_nc, sc_ni;
    int sc_set, sc_sent;
};

void agx_cfront_set_reader(agx_cfront *c, int (*rd)(void *u, uint64_t va, size_t len, void *out), void *rd_user)
{
    if (c) {
        c->rd = rd;
        c->rd_user = rd_user;
    }
}

void agx_cfront_set_writer(agx_cfront *c, int (*wr)(void *u, uint64_t va, size_t len, const void *in), void *wr_user)
{
    if (c) {
        c->wr = wr;
        c->wr_user = wr_user;
    }
}

uint32_t agx_cfront_writebacks(const agx_cfront *c) { return c ? c->writebacks : 0; }

static void src_texture(const agx_dispatch *d, uint32_t i, agx_scene_texture *t)
{
    memset(t, 0, sizeof *t);
    t->gpu_va = d->tex_src[i].va; t->width = d->tex_src[i].w; t->height = d->tex_src[i].h; t->pitch_bytes = d->tex_src[i].pitch;
    t->dxgi_format = t->view_format = d->tex_src[i].fmt; t->layout = d->tex_src[i].layout; t->mip_levels = d->tex_src[i].levels; t->layers = d->tex_src[i].layers; t->nocomp = d->tex_src[i].nocomp;
}

static void setwhy(char *why, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (!why || !cap)
        return;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

agx_cfront *agx_cfront_create(agx_kmt *kmt, agx_rtc *rtc, agx_cfront_log_fn log, void *log_user)
{
    agx_cfront *c = (agx_cfront *)calloc(1, sizeof *c);

    if (!c)
        return NULL;
    c->kmt = kmt;
    c->rtc = rtc;
    c->log = log;
    c->log_user = log_user;
    return c;
}

static void pso_free(cf_pso *p)
{
    if (p->owned) {
        free(p->own.code);
        free(p->own.record);
    }
    memset(p, 0, sizeof *p);
}

void agx_cfront_destroy(agx_cfront *c)
{
    if (!c)
        return;
    for (uint32_t i = 0; i < CF_MAX_PSO; i++)
        pso_free(&c->pso[i]);
    for (uint32_t i = 0; i < AGX_CS_RING; i++) {
        if (c->ring[i].mapped)
            (void)agx_kmt_free(c->kmt, &c->ring[i].a);
        if (c->ring[i].tmapped)
            (void)agx_kmt_free(c->kmt, &c->ring[i].ta);
    }
    free(c);
}

static cf_pso *pso_slot(agx_cfront *c, uint32_t id)
{
    cf_pso *fr = NULL;

    for (uint32_t i = 0; i < CF_MAX_PSO; i++) {
        if (c->pso[i].id == id)
            return &c->pso[i];
        if (!fr && c->pso[i].id == 0)
            fr = &c->pso[i];
    }
    return fr;
}

static int check_prog(const agx_rtc_prog *p, char *why, size_t cap)
{
    if (!p->code || p->code_size == 0 || (p->code_size & 3) || p->code_size > AGX_CSB_CODE_MAX) {
        setwhy(why, cap, "kernel of %zu bytes (a compute kernel is 4-byte aligned and at most %u)", p->code_size, AGX_CSB_CODE_MAX);
        return -1;
    }
    if (p->local[0] == 0 || p->local[1] == 0 || p->local[2] == 0 || p->local[0] * p->local[1] * p->local[2] > AGX_CS_MAX_LOCAL) {
        setwhy(why, cap, "numthreads %u x %u x %u (1..%u threads per group)", p->local[0], p->local[1], p->local[2], AGX_CS_MAX_LOCAL);
        return -1;
    }
    if (p->nbuf > AGX_CS_MAX_SLOTS) {
        setwhy(why, cap, "the kernel uses %u buffer slots (at most %u)", p->nbuf, AGX_CS_MAX_SLOTS);
        return -1;
    }
    return 0;
}

int agx_cfront_pso_create(agx_cfront *c, uint32_t id, const void *dxil, size_t len, uint64_t hash, char *why, size_t whycap)
{
    return agx_cfront_pso_create_t(c, id, dxil, len, hash, NULL, why, whycap);
}

int agx_cfront_pso_create_t(agx_cfront *c, uint32_t id, const void *dxil, size_t len, uint64_t hash, const uint32_t *typed_fmt, char *why, size_t whycap)
{
    agx_rtc_key key;

    agx_rtc_cs_key(&key);
    if (typed_fmt)
        memcpy(key.typed_fmt, typed_fmt, sizeof key.typed_fmt);
    return agx_cfront_pso_create_key(c, id, dxil, len, hash, &key, why, whycap);
}

int agx_cfront_pso_create_key(agx_cfront *c, uint32_t id, const void *dxil, size_t len, uint64_t hash, const agx_rtc_key *key, char *why, size_t whycap)
{
    const agx_rtc_prog *p = NULL;
    cf_pso *s;

    if (!c || id == 0 || !dxil || !len) {
        setwhy(why, whycap, "bad arguments");
        return -1;
    }
    if (!c->rtc) {
        setwhy(why, whycap, "compute shaders need the runtime compiler (shader mode compile)");
        return -1;
    }
    if (agx_rtc_get(c->rtc, dxil, len, hash, key, &p, why, whycap) != 0)
        return -1;
    if (check_prog(p, why, whycap))
        return -1;
    s = pso_slot(c, id);
    if (!s) {
        setwhy(why, whycap, "more than %u compute pipelines", CF_MAX_PSO);
        return -1;
    }
    pso_free(s);
    s->id = id;
    s->prog = p;
    return 0;
}

int agx_cfront_pso_add(agx_cfront *c, uint32_t id, const agx_rtc_prog *prog, char *why, size_t whycap)
{
    cf_pso *s;

    if (!c || id == 0 || !prog) {
        setwhy(why, whycap, "bad arguments");
        return -1;
    }
    if (check_prog(prog, why, whycap))
        return -1;
    s = pso_slot(c, id);
    if (!s) {
        setwhy(why, whycap, "more than %u compute pipelines", CF_MAX_PSO);
        return -1;
    }
    pso_free(s);
    s->own = *prog;
    s->own.code = (uint8_t *)malloc(prog->code_size);
    s->own.record = NULL;
    s->own.record_size = 0;
    if (!s->own.code) {
        memset(s, 0, sizeof *s);
        setwhy(why, whycap, "out of memory");
        return -1;
    }
    memcpy(s->own.code, prog->code, prog->code_size);
    s->owned = 1;
    s->id = id;
    s->prog = &s->own;
    return 0;
}

void agx_cfront_pso_destroy(agx_cfront *c, uint32_t id)
{
    for (uint32_t i = 0; c && id && i < CF_MAX_PSO; i++)
        if (c->pso[i].id == id)
            pso_free(&c->pso[i]);
}

const agx_rtc_prog *agx_cfront_pso_find(const agx_cfront *c, uint32_t id)
{
    for (uint32_t i = 0; c && id && i < CF_MAX_PSO; i++)
        if (c->pso[i].id == id)
            return c->pso[i].prog;
    return NULL;
}

uint32_t agx_cfront_runs(const agx_cfront *c) { return c ? c->runs : 0; }

void agx_cfront_set_hints(agx_cfront *c, uint32_t hints)
{
    if (c)
        c->hints = hints & AGX_SUBMIT_FLAGS_CACHE_HINTS;
}

void agx_cfront_set_ranges(agx_cfront *c, const agx_va_range *clean, uint32_t nclean, const agx_va_range *inval, uint32_t ninval)
{
    if (!c)
        return;
    c->sc_set = 0;
    if ((uint64_t)nclean + ninval > AGX_SUBMIT_MAX_RANGES || (nclean && !clean) || (ninval && !inval))
        return;
    if (nclean)
        memcpy(c->sc, clean, nclean * sizeof c->sc[0]);
    if (ninval)
        memcpy(c->sc + nclean, inval, ninval * sizeof c->sc[0]);
    c->sc_nc = nclean;
    c->sc_ni = ninval;
    c->sc_set = 1;
}

void agx_cfront_clear_ranges(agx_cfront *c)
{
    if (c)
        c->sc_set = 0;
}

int agx_cfront_ranges_sent(const agx_cfront *c) { return c ? c->sc_sent : 0; }

/* PERF.md section 7: the table set for this run onto the built compute blob (cap bytes of buf); 0, or -1 (the caller refuses the run: the front then sends no table) */
static int cf_apply_ranges(agx_cfront *c, uint8_t *buf, size_t cap, size_t *len)
{
    size_t nl = 0;

    c->sc_sent = 0;
    if (!c->sc_set)
        return 0;
    c->sc_set = 0;
    if (agx_submit_add_ranges(buf, cap, *len, c->sc, c->sc_nc, c->sc + c->sc_nc, c->sc_ni, &nl) != 0)
        return -1;
    *len = nl;
    c->sc_sent = 1;
    return 0;
}

/* INTEGRATION.md 035: AGXUMD_CSDUMP=<dir>: after the job, before the write-back, the whole texture shadow, the CS buffer and the GPU VA of each entry (where does the image store go) */
#ifdef _MSC_VER
/* declared here, not via <windows.h>: this file is in the portable set (tests/agxumd_host/check_portable_core.sh) */
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char *name, char *buf, unsigned long size);
static const char *cs_getenv(const char *n) { static char v[2][512]; static int k; char *b = v[k++ & 1]; return GetEnvironmentVariableA(n, b, 512) > 0 ? b : NULL; }
static FILE *cs_fopen(const char *p, const char *m) { FILE *f = NULL; return fopen_s(&f, p, m) == 0 ? f : NULL; }
#else
#define cs_fopen fopen
#define cs_getenv getenv
#endif
static void fill_desc(agx_cs_desc *cd, const agx_dispatch *d, const agx_rtc_prog *p, uint64_t cs_va)
{
    cd->cs_va = cs_va;
    cd->code = p->code;
    cd->code_size = p->code_size;
    cd->nslots = d->nslots;
    for (uint32_t k = 0; k < AGX_CS_MAX_SLOTS; k++) {
        cd->slot[k] = d->slot[k];
        cd->cbv_words[k] = d->cbv_words[k];
        memcpy(cd->cbv_data[k], d->cbv_data[k], sizeof cd->cbv_data[k]);
    }
    memcpy(cd->groups, d->groups, sizeof cd->groups);
    memcpy(cd->local, p->local, sizeof cd->local);
    cd->tgmem_bytes = p->tgmem_bytes;
    cd->frame_words = p->frame_words;
    cd->pairs = d->pairs; cd->ntex = d->ntex; cd->nsmp = d->nsmp; cd->load_sampler = d->load_sampler;
    memcpy(cd->tex_state, d->tex_state, sizeof cd->tex_state);
    memcpy(cd->img_state, d->img_state, sizeof cd->img_state);
    memcpy(cd->smp_state, d->smp_state, sizeof cd->smp_state);
    {   /* SECS0: the security probe knobs (agx_cs_secprobe_apply); both unset = nothing changes */
        const char *s0 = cs_getenv("AGXUMD_SECPROBE_SLOT0"), *s1 = cs_getenv("AGXUMD_SECPROBE_SLOT1"); /* cs_getenv rotates two buffers: both stay valid */

        if (s0 != NULL || s1 != NULL)
            (void)agx_cs_secprobe_apply(cd, s0, s1);
    }
}

static void csdump(agx_cfront *c, cf_slot *s, const uint32_t *img_off, const uint32_t *img_bytes, uint32_t imask, const void *tcpu)
{
    const char *dir = cs_getenv("AGXUMD_CSDUMP");
    char path[512];
    FILE *f;
    void *cs = NULL;

    if (!dir || !*dir)
        return;
    snprintf(path, sizeof path, "%s\\shadow_%u.bin", dir, c->runs);
    if ((f = cs_fopen(path, "wb")) != NULL) {
        fwrite(tcpu, 1, AGX_CS_TEX_BYTES, f);
        fclose(f);
    }
    if (agx_kmt_lock(c->kmt, &s->a, &cs) == AGX_KMT_OK && cs) {
        snprintf(path, sizeof path, "%s\\cs_%u.bin", dir, c->runs);
        if ((f = cs_fopen(path, "wb")) != NULL) {
            fwrite(cs, 1, AGX_CS_BYTES, f);
            fclose(f);
        }
        (void)agx_kmt_unlock(c->kmt, &s->a);
    }
    snprintf(path, sizeof path, "%s\\vas_%u.txt", dir, c->runs);
    if ((f = cs_fopen(path, "w")) != NULL) {
        fprintf(f, "cs_buffer_va 0x%llx size 0x%x\nshadow_va 0x%llx size 0x%x\n", (unsigned long long)s->a.gpu_va, AGX_CS_BYTES, (unsigned long long)s->ta.gpu_va, AGX_CS_TEX_BYTES);
        fprintf(f, "cs offsets: CDM 0x%x USC 0x%x TABLE 0x%x TEXSTATE 0x%x IMGSTATE 0x%x SMPSTATE 0x%x CODE 0x%x\n", AGX_CSB_CDM, AGX_CSB_USC, AGX_CSB_TABLE, AGX_CSB_TEXSTATE, AGX_CSB_IMGSTATE, AGX_CSB_SMPSTATE, AGX_CSB_CODE);
        for (uint32_t i = 0; i < 8; i++)
            if (imask >> i & 1u)
                fprintf(f, "img %u: shadow offset 0x%x va 0x%llx bytes 0x%x\n", i, img_off[i], (unsigned long long)(s->ta.gpu_va + img_off[i]), img_bytes[i]);
        fclose(f);
    }
}

/* LEDGER1.md (AGX_GG_LEDGER1): the CS buffers are mapped at their fixed VAs all at once, at the first dispatch, so no allocation that VidMm places later can take a ring slot's VA
 * (P190 test_ps_cs_uav_binding: a staging texture got slot 1's VA between the first and the second dispatch, and every later dispatch of that slot failed). Without the bit a slot is mapped at its first use. */
static int ring_map_all(agx_cfront *c, char *why, size_t whycap)
{
    uint32_t j;

    for (j = 0; j < AGX_CS_RING; j++) {
        cf_slot *s = &c->ring[j];
        int rc;

        if (s->mapped)
            continue;
        rc = agx_kmt_alloc_buffer_at(c->kmt, AGX_CS_VA_BASE + (uint64_t)j * AGX_CS_VA_STRIDE, AGX_CS_BYTES, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &s->a);
        if (rc != AGX_KMT_OK) {
            setwhy(why, whycap, "the CS buffer could not be mapped at its VA (%d)", rc);
            return -1;
        }
        s->mapped = 1;
    }
    return 0;
}

int agx_cfront_run(agx_cfront *c, agx_kmt_ctx *ctx, const agx_dispatch *d, uint64_t *fence, char *why, size_t whycap)
{
    const agx_rtc_prog *p = agx_cfront_pso_find(c, d->pso_id);
    cf_slot *s;
    agx_cs_desc *cd;
    agx_cmd_compute rec;
    uint8_t blob[AGX_SUBMIT_COMPUTE_SIZE + AGX_SUBMIT_RANGES_BYTES(AGX_SUBMIT_MAX_RANGES)];
    size_t blen = 0;
    void *cpu = NULL;
    agx_kmt_submit_args sa;
    int rc;
    uint32_t rec_tex_extent = 0, img_off[8] = { 0 }, img_bytes[8] = { 0 }, img_t0[8] = { 0 }, img_ws[8][2];

    if (!p) {
        setwhy(why, whycap, "compute pipeline %u is unknown", d->pso_id);
        return -1;
    }
    s = &c->ring[c->next % AGX_CS_RING];
    if (ring_map_all(c, why, whycap) != 0)
        return -1;
    if (s->mapped && s->fence != 0 && agx_kmt_completed_fence(c->kmt) < s->fence) {
        setwhy(why, whycap, "the CS buffer ring is full: the dispatch %u submissions back is not complete (fence %llu, completed %llu)", AGX_CS_RING,
               (unsigned long long)s->fence, (unsigned long long)agx_kmt_completed_fence(c->kmt));   /* AGX UNRESOLVED(pass-memory-lifetime) */
        return -1;
    }
    if (!s->mapped) {
        rc = agx_kmt_alloc_buffer_at(c->kmt, AGX_CS_VA_BASE + (uint64_t)(c->next % AGX_CS_RING) * AGX_CS_VA_STRIDE, AGX_CS_BYTES, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &s->a);
        if (rc != AGX_KMT_OK) {
            setwhy(why, whycap, "the CS buffer could not be mapped at its VA (%d)", rc);
            return -1;
        }
        s->mapped = 1;
    }
    cd = (agx_cs_desc *)calloc(1, sizeof *cd);
    if (!cd) {
        setwhy(why, whycap, "out of memory");
        return -1;
    }
    fill_desc(cd, d, p, s->a.gpu_va);
    {   /* IMGSTORE.md experiment: AGXUMD_CS_IMGBAR=1 sets CDM barrier bit 12 (0x60001160, Apple's word for image-writing kernels) when the dispatch writes a RW texture, =2 on every
         * dispatch; unset / 0 = the old 0x60000160 */
        const char *ib = cs_getenv("AGXUMD_CS_IMGBAR");

        if (ib && (ib[0] == '2' || (ib[0] == '1' && d->img_src_mask)))
            cd->barrier_or = AGX_CS_BARRIER_IMG_WRITE;
        if (cd->barrier_or && c->log)
            c->log(c->log_user, "compute dispatch: AGXUMD_CS_IMGBAR: CDM barrier word 0x60001160 (bit 12, image write)");
        /* IMGSTORE.md 6: the LDSHDR sizes instruction.  Byte 1 = the program's uniform staging size, ustage_end >> 3 (agx3c_result.ustage_end = highest staged word + 1): the value
         * Apple writes in every M5 compute capture (c_tex_read 0, c_tex3d / c2_twr_* 1, g_k_tex 2, c_tex_write 3, c2_tmip_write 4); 0 for kernels without staging or with coordinate
         * windows inside U0..U3 only (the old value).  A dispatch that writes a RW texture and reads none clears the sampler field (Apple's image-only `07 01 00 0d`).  The first user
         * context image store that landed (M2-PREP 77) had exactly these bytes.  AGXUMD_CS_IMGSZ=0 gives the csw3 block (byte 1 = 0, sampler field kept); 1..3 the csw3 experiment
         * (bit 0 = byte 1 = the number of RW textures, bit 1 = sampler field 0 when no SRV texture). */
        ib = cs_getenv("AGXUMD_CS_IMGSZ");
        if (ib && ib[0] >= '1' && ib[0] <= '3') {
            if (d->img_src_mask) {
                const unsigned m = (unsigned)(ib[0] - '0');
                unsigned n = 0;

                for (uint32_t i = 0; i < 8; i++)
                    n += d->img_src_mask >> i & 1u;
                cd->sizes_img_on = 1;
                cd->sizes_b1 = (m & 1u) ? (uint8_t)n : 0;
                cd->sizes_smp0 = (m & 2u) && !d->tex_src_mask;
            }
        } else if (!ib || ib[0] != '0') {
            agx_cs_set_sizes(cd, p->ustage_end, d->img_src_mask && !d->tex_src_mask);
        }
        if (cd->sizes_img_on && c->log) {
            char ln[160];

            snprintf(ln, sizeof ln, "compute dispatch: LDSHDR sizes byte 1 = %u (staging words %u), sampler field %s%s", cd->sizes_b1, p->ustage_end, cd->sizes_smp0 ? "0" : "kept",
                     ib ? " (AGXUMD_CS_IMGSZ)" : "");
            c->log(c->log_user, ln);
        }
    }
    if (d->img_inplace)
        cd->barrier_or |= AGX_CS_BARRIER_IMG_WRITE;     /* GENMIPS: Apple's word between the dispatches of a command that writes an image (g6_genmips: 0x60001160) */
    if (d->img_src_mask && !c->wr) {
        free(cd);
        setwhy(why, whycap, "the dispatch writes a RW texture and the compute side has no writer of application memory");
        return -1;
    }
    for (uint32_t i = 0; i < 8; i++)          /* a RW texture and another view of the same allocation in one dispatch: the write-back would not reach the other's shadow copy */
        for (uint32_t j = 0; j < 8; j++)
            if (i != j && (d->img_src_mask >> i & 1u) && ((d->tex_src_mask | d->img_src_mask) >> j & 1u) && d->tex_src[i].va == d->tex_src[j].va) {
                free(cd);
                setwhy(why, whycap, "texture elements %u and %u of the dispatch are views of one allocation and %u is a RW texture (aliasing through two shadow copies is not served)", i, j, i);
                return -1;
            }
    if (d->tex_src_mask | d->img_src_mask) {           /* SRV / RW textures: their linear rows swizzled into the slot's shadow (generator v1's port), the states for that memory */
        uint32_t toff = 0;
        void *tcpu = NULL;

        if (!c->rd) {
            free(cd);
            setwhy(why, whycap, "the dispatch reads a texture and the compute side has no reader of application memory");
            return -1;
        }
        if (!s->tmapped) {
            rc = agx_kmt_alloc_buffer_at(c->kmt, AGX_CS_TEX_VA_BASE + (uint64_t)(c->next % AGX_CS_RING) * AGX_CS_TEX_STRIDE, AGX_CS_TEX_BYTES, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &s->ta);
            if (rc != AGX_KMT_OK) {
                free(cd);
                setwhy(why, whycap, "the texture shadow could not be mapped at its VA (%d)", rc);
                return -1;
            }
            s->tmapped = 1;
        }
        if (agx_kmt_lock(c->kmt, &s->ta, &tcpu) != AGX_KMT_OK || !tcpu) {
            free(cd);
            setwhy(why, whycap, "the texture shadow could not be locked");
            return -1;
        }
        for (uint32_t i = 0; i < 8; i++) {
            agx_scene_texture t;
            agx_gen1_tex_image ti;
            char twhy[300];

            if (d->img_src_mask >> i & 1u) {           /* INTEGRATION.md 026: a RW texture: uncompressed image, texture + image state, written back below */
                agx_gen1_img_image ii;

                src_texture(d, i, &t);
                toff = (toff + 0x3fffu) & ~0x3fffu;   /* NV12 N4: the 16 KiB tiles of an NPOT image sit on a tile boundary like Apple's allocation */
                if (agx_gen1_img_build(&t, c->rd_user, c->rd, s->ta.gpu_va + toff, &ii, twhy, sizeof twhy) != 0 || toff + ii.bytes > AGX_CS_TEX_BYTES) {
                    if (ii.mem && toff + ii.bytes > AGX_CS_TEX_BYTES)
                        snprintf(twhy, sizeof twhy, "%u bytes in the GPU layout do not fit the slot's texture shadow (0x%x)", ii.bytes, AGX_CS_TEX_BYTES);
                    free(ii.mem);
                    (void)agx_kmt_unlock(c->kmt, &s->ta);
                    free(cd);
                    setwhy(why, whycap, "RW texture %u of the dispatch: %s", i, twhy);
                    return -1;
                }
                if (!cs_getenv("AGXUMD_CSNOUPLOAD"))   /* INTEGRATION.md 035 experiment: leave the shadow zero (no dirty CPU lines) */
                    memcpy((uint8_t *)tcpu + toff, ii.mem, ii.bytes);
                memcpy(cd->tex_state[i], ii.rstate, 32);
                memcpy(cd->img_state[i], ii.wstate, 32);
                memcpy(img_ws[i], ii.wstate, 8);
                if (ii.bytes >= 4)
                    memcpy(&img_t0[i], ii.mem, 4);
                img_off[i] = toff;
                img_bytes[i] = ii.bytes;
                toff += ii.bytes;
                free(ii.mem);
                continue;
            }
            if (!(d->tex_src_mask >> i & 1u))
                continue;
            src_texture(d, i, &t);
            toff = (toff + 0xfffu) & ~0xfffu;
            if (agx_gen1_tex_build(&t, c->rd_user, c->rd, s->ta.gpu_va + toff, &ti, twhy, sizeof twhy) != 0 || toff + ti.bytes > AGX_CS_TEX_BYTES) {
                if (ti.mem && toff + ti.bytes > AGX_CS_TEX_BYTES)
                    snprintf(twhy, sizeof twhy, "%u bytes in the GPU layout do not fit the slot's texture shadow (0x%x)", ti.bytes, AGX_CS_TEX_BYTES);
                free(ti.mem);
                (void)agx_kmt_unlock(c->kmt, &s->ta);
                free(cd);
                setwhy(why, whycap, "texture %u of the dispatch: %s", i, twhy);
                return -1;
            }
            if (ti.bytes)
                memcpy((uint8_t *)tcpu + toff, ti.mem, ti.bytes);
            memcpy(cd->tex_state[i], ti.state, 32);
            toff += ti.bytes;
            free(ti.mem);
        }
        (void)agx_kmt_unlock(c->kmt, &s->ta);
        rec_tex_extent = toff;
    }
    if (agx_kmt_lock(c->kmt, &s->a, &cpu) != AGX_KMT_OK || !cpu) {
        free(cd);
        setwhy(why, whycap, "the CS buffer could not be locked");
        return -1;
    }
    if (cd->pairs && c->log) {      /* INTEGRATION.md 013: the gate checks this line (cstexread: field 1 = Apple's c_tex_read) */
        char ln[160];

        snprintf(ln, sizeof ln, "compute dispatch: descriptor pairs 0x%x, %u sampler element(s), Load sampler %u: state-block sampler field %u", cd->pairs, cd->nsmp, cd->load_sampler,
                 agx_cs_sampler_field(cd->pairs, cd->nsmp, cd->load_sampler));
        c->log(c->log_user, ln);
    }
    agx_cs_code_cap = AGX_CSB_CODE_MAX;
    rc = agx_cs_build(cd, (uint8_t *)cpu, &rec);
    if (rc == AGX_CS_OK && d->img_inplace)
        rec.flags |= AGX_CMD_COMPUTE_F_CMPR;           /* RTVSUB: GENMIPS' in-place image kernel: Apple's user word 0x2f of the compressed chain kernels */
    (void)agx_kmt_unlock(c->kmt, &s->a);
    free(cd);
    if (rc != AGX_CS_OK) {
        setwhy(why, whycap, "the CS buffer builder refused the dispatch (%d)", rc);
        return -1;
    }
    rec.ndata = d->ndata;
    for (uint32_t i = 0; i < d->ndata && i < AGX_CS_MAX_DATA; i++)
        rec.data[i] = d->data[i];
    if (rec_tex_extent && rec.ndata < AGX_CS_MAX_DATA) {      /* the shadow is memory the kernel reads: its extent goes to the KMD with the buffers */
        rec.data[rec.ndata].va = s->ta.gpu_va;
        rec.data[rec.ndata].size = rec_tex_extent;
        rec.ndata++;
    }
    if (agx_submit_build_compute(blob, sizeof blob, AGX_UMD_USC_EXEC_BASE, &rec, &blen) != 0) {
        setwhy(why, whycap, "the compute blob could not be built");
        return -1;
    }
    {
        uint32_t h = c->hints;

        c->hints = 0;
        if (rec_tex_extent || c->cpu_wrote)
            h &= ~AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS; /* the shadow was written by the CPU just now, or the previous run's write-back wrote the texture's rows */
        if (d->img_src_mask)
            h &= ~AGX_SUBMIT_FLAGS_NO_CPU_READ;         /* INTEGRATION.md 029: the write-back below reads the shadow the GPU wrote: the invalidate after the job is needed */
        c->cpu_wrote = 0;
        if (h && agx_submit_set_cache_hints(blob, blen, h) != 0) {
            setwhy(why, whycap, "the cache hints could not be set on the compute blob");
            return -1;
        }
    }
    if (cf_apply_ranges(c, blob, sizeof blob, &blen) != 0) {
        setwhy(why, whycap, "the cache range table could not be added to the compute blob");
        return -1;
    }
    sa.dma_va = s->a.gpu_va;
    sa.dma_length = 0x30;
    sa.priv = blob;
    sa.priv_size = (uint32_t)blen;
    if (agx_kmt_submit(c->kmt, ctx, &sa, fence) != AGX_KMT_OK) {
        setwhy(why, whycap, "the kernel refused the compute submission");
        return -1;
    }
    s->fence = *fence;
    c->next++;
    c->runs++;
    if (d->img_src_mask) {
        /* INTEGRATION.md 026: the RW textures back into their linear rows (the copies and readbacks of the list read those).  agx_kmt_submit returns after the completion wait
         * (AGX_KMT_SUBMIT_SYNC); a fence that is not complete here would make the write-back read a half-written image: refused with the reason instead */
        void *tcpu = NULL;

        if (agx_kmt_completed_fence(c->kmt) < *fence) {
            setwhy(why, whycap, "the dispatch with a RW texture is not complete after its submission (fence %llu, completed %llu): the write-back needs the finished image",
                   (unsigned long long)*fence, (unsigned long long)agx_kmt_completed_fence(c->kmt));
            return -1;
        }
        if (agx_kmt_lock(c->kmt, &s->ta, &tcpu) != AGX_KMT_OK || !tcpu) {
            setwhy(why, whycap, "the texture shadow could not be locked for the write-back");
            return -1;
        }
        csdump(c, s, img_off, img_bytes, d->img_src_mask, tcpu);
        for (uint32_t i = 0; i < 8; i++) {
            agx_scene_texture t;
            char twhy[300];

            if (!(d->img_src_mask >> i & 1u))
                continue;
            src_texture(d, i, &t);
            if (c->log) {   /* INTEGRATION.md 029 (csimgwrite on the M5: every texel kept its initial value): what the GPU left at the image, against what the CPU put there */
                char ln[300];
                uint32_t now = 0;

                if (img_bytes[i] >= 4)
                    memcpy(&now, (const uint8_t *)tcpu + img_off[i], 4);
                snprintf(ln, sizeof ln, "compute: RW texture %u: image at 0x%llx +0x%x, write state %08x %08x, first texel 0x%08x before the job, 0x%08x after it%s", i,
                         (unsigned long long)(s->ta.gpu_va + img_off[i]), img_bytes[i], img_ws[i][0], img_ws[i][1], img_t0[i], now, now == img_t0[i] ? " (unchanged: the store did not land there)" : "");
                c->log(c->log_user, ln);
            }
            if (agx_gen1_img_writeback(&t, (const uint8_t *)tcpu + img_off[i], img_bytes[i], c->wr_user, c->wr, twhy, sizeof twhy) != 0) {
                (void)agx_kmt_unlock(c->kmt, &s->ta);
                setwhy(why, whycap, "RW texture %u: write-back: %s", i, twhy);
                return -1;
            }
            c->writebacks++;
            c->cpu_wrote = 1;
        }
        (void)agx_kmt_unlock(c->kmt, &s->ta);
    }
    return 0;
}

uint32_t agx_cfront_chains(const agx_cfront *c) { return c ? c->chains : 0; }

int agx_cfront_run_chain(agx_cfront *c, agx_kmt_ctx *ctx, const agx_dispatch *const *d, uint32_t n, uint32_t barrier, uint64_t *fence, char *why, size_t whycap)
{
    agx_cmd_compute rec[AGX_CS_CHAIN_MAX];
    uint8_t launch[AGX_CS_CHAIN_MAX][AGX_CS_LAUNCH_BYTES];
    uint8_t blob[AGX_SUBMIT_COMPUTE_SIZE_N(AGX_CS_CHAIN_MAX) + AGX_SUBMIT_RANGES_BYTES(AGX_SUBMIT_MAX_RANGES)];
    const agx_rtc_prog *p[AGX_CS_CHAIN_MAX];
    agx_cs_desc *cd;
    agx_kmt_submit_args sa;
    size_t blen = 0;
    uint32_t h, i;
    int img = 0;

    if (!c || !ctx || !d || !fence || n < 2 || n > AGX_CS_CHAIN_MAX) {
        setwhy(why, whycap, "bad arguments (a chain is 2..%u dispatches)", AGX_CS_CHAIN_MAX);
        return -1;
    }
    if (ring_map_all(c, why, whycap) != 0)
        return -1;
    for (i = 0; i < n; i++) {
        cf_slot *s = &c->ring[(c->next + i) % AGX_CS_RING];

        p[i] = agx_cfront_pso_find(c, d[i]->pso_id);
        if (!p[i]) {
            setwhy(why, whycap, "compute pipeline %u is unknown", d[i]->pso_id);
            return -1;
        }
        if (d[i]->tex_src_mask | d[i]->img_src_mask) {
            setwhy(why, whycap, "dispatch %u of the chain reads or writes a texture (it runs alone)", i);
            return -1;
        }
        if (s->mapped && s->fence != 0 && agx_kmt_completed_fence(c->kmt) < s->fence) {
            setwhy(why, whycap, "the CS buffer ring is full: the dispatch %u submissions back is not complete (fence %llu, completed %llu)", AGX_CS_RING,
                   (unsigned long long)s->fence, (unsigned long long)agx_kmt_completed_fence(c->kmt));
            return -1;
        }
        if (!s->mapped) {
            int rc = agx_kmt_alloc_buffer_at(c->kmt, AGX_CS_VA_BASE + (uint64_t)((c->next + i) % AGX_CS_RING) * AGX_CS_VA_STRIDE, AGX_CS_BYTES, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &s->a);

            if (rc != AGX_KMT_OK) {
                setwhy(why, whycap, "the CS buffer could not be mapped at its VA (%d)", rc);
                return -1;
            }
            s->mapped = 1;
        }
    }
    cd = (agx_cs_desc *)calloc(1, sizeof *cd);
    if (!cd) {
        setwhy(why, whycap, "out of memory");
        return -1;
    }
    for (i = 0; i < n; i++)
        img |= d[i]->img_inplace != 0;   /* GENMIPS4: a chain of in-place image dispatches goes out in Apple's generateMipmaps stream shape */
    for (i = n; i-- > 0;) {   /* the last one first: the first CS buffer gets the chain stream over its own launch, with the launch words of the others already known */
        cf_slot *s = &c->ring[(c->next + i) % AGX_CS_RING];
        void *cpu = NULL;
        int rc;

        memset(cd, 0, sizeof *cd);
        fill_desc(cd, d[i], p[i], s->a.gpu_va);
        if (d[i]->img_inplace)       /* GENMIPS4: the single-dispatch path sets the LDSHDR sizes byte (IMGSTORE.md 6: the change that made the first image store land) for every dispatch; the chain never did */
        {
            agx_cs_set_sizes(cd, p[i]->ustage_end, 0);
            if (cd->sizes_img_on && c->log) {
                char ln[160];

                snprintf(ln, sizeof ln, "compute chain dispatch %u: LDSHDR sizes byte 1 = %u (staging words %u), Apple's generateMipmaps stream", i, cd->sizes_b1, p[i]->ustage_end);
                c->log(c->log_user, ln);
            }
        }
        if (agx_kmt_lock(c->kmt, &s->a, &cpu) != AGX_KMT_OK || !cpu) {
            free(cd);
            setwhy(why, whycap, "the CS buffer of chain dispatch %u could not be locked", i);
            return -1;
        }
        agx_cs_code_cap = AGX_CSB_CODE_MAX;
        rc = agx_cs_build(cd, (uint8_t *)cpu, &rec[i]);
        if (rc == AGX_CS_OK) {
            memcpy(launch[i], cpu, AGX_CS_LAUNCH_BYTES);
            if (i == 0 && (img ? agx_cs_chain_stream_img((uint8_t *)cpu, (const uint8_t (*)[AGX_CS_LAUNCH_BYTES])launch, n) : agx_cs_chain_stream((uint8_t *)cpu, (const uint8_t (*)[AGX_CS_LAUNCH_BYTES])launch, n, barrier)) < 0)
                rc = AGX_CS_E_ARG;
        }
        (void)agx_kmt_unlock(c->kmt, &s->a);
        if (rc != AGX_CS_OK) {
            free(cd);
            setwhy(why, whycap, "the CS buffer builder refused chain dispatch %u (%d; code %u bytes)", i, rc, (unsigned)p[i]->code_size);
            return -1;
        }
        rec[i].ndata = d[i]->ndata;
        for (uint32_t k = 0; k < d[i]->ndata && k < AGX_CS_MAX_DATA; k++)
            rec[i].data[k] = d[i]->data[k];
    }
    for (i = 0; i < n; i++)
        if (d[i]->img_inplace)
            rec[0].flags |= AGX_CMD_COMPUTE_F_CMPR;      /* RTVSUB: the chain is one job taken from record 0 (agx_cs_build clears the record, record 0 is built last) */
    free(cd);
    if (agx_submit_build_compute_chain(blob, sizeof blob, AGX_UMD_USC_EXEC_BASE, rec, n, &blen) != 0) {
        setwhy(why, whycap, "the compute chain blob could not be built");
        return -1;
    }
    h = c->hints;
    c->hints = 0;
    if (c->cpu_wrote)
        h &= ~AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS;   /* the previous run's write-back wrote a texture's rows */
    c->cpu_wrote = 0;
    if (h && agx_submit_set_cache_hints(blob, blen, h) != 0) {
        setwhy(why, whycap, "the cache hints could not be set on the chain blob");
        return -1;
    }
    if (cf_apply_ranges(c, blob, sizeof blob, &blen) != 0) {
        setwhy(why, whycap, "the cache range table could not be added to the chain blob");
        return -1;
    }
    sa.dma_va = rec[0].cs.va;
    sa.dma_length = 0x30;
    sa.priv = blob;
    sa.priv_size = (uint32_t)blen;
    if (agx_kmt_submit(c->kmt, ctx, &sa, fence) != AGX_KMT_OK) {
        setwhy(why, whycap, "the kernel refused the compute chain submission");
        return -1;
    }
    for (i = 0; i < n; i++)
        c->ring[(c->next + i) % AGX_CS_RING].fence = *fence;
    c->next += n;
    c->runs += n;
    c->chains++;
    return 0;
}
