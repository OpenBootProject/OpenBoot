/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The render job of agxsys from files: see agx_rndjob.h. */
#include <string.h>
#include "agx_rndjob.h"
#include "agx_fbc.h"
#include "agx_fbc_view.h"
#include "agx_gpu_light.h"
#include "agx_render_replay.h"

#define FBC_MAXDIM 512u
#define FBC_MAXPIX (512u * 512u) /* round 13: the 512x512 dwm replay (was 65536) */

static uint32_t ld32(const uint8_t *b, size_t o)
{
    return (uint32_t)b[o] | (uint32_t)b[o + 1] << 8 | (uint32_t)b[o + 2] << 16 | (uint32_t)b[o + 3] << 24;
}

static uint64_t ld64(const uint8_t *b, size_t o)
{
    return (uint64_t)ld32(b, o) | (uint64_t)ld32(b, o + 4) << 32;
}

agx_status agx_rj_parse_crc(const char *txt, size_t n, uint32_t *crc)
{
    uint32_t v = 0;

    if (txt == NULL || n < 8)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 8; i++) {
        char c = txt[i];
        unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;

        if (d > 15)
            return AGX_EINVAL;
        v = v << 4 | d;
    }
    *crc = v;
    return AGX_OK;
}

#define RPL_HDR 0x40u
#define RPL_FLAG_SUBMIT 1u

const char *agx_rj_check_rpl(const void *rpl, size_t len, uint32_t want_crc, uint32_t *got, uint32_t *off, uint32_t *alen)
{
    const uint8_t *b = rpl;
    struct agx_rpl r;
    uint32_t c, o, n;

    if (rpl == NULL || len < RPL_HDR || len > AGX_RJ_MAX_FILE)
        return "size";
    c = agx_fbv_crc32(0, rpl, len);
    if (got)
        *got = c;
    if (c != want_crc)
        return "crc";
    if (agx_rpl_open(&r, rpl, len) != AGX_OK)
        return "magic";
    if (!(ld32(b, 0xc) & RPL_FLAG_SUBMIT))
        return "not-submission";
    o = ld32(b, 0x2c);
    n = ld32(b, 0x30);
    if (o < RPL_HDR || n == 0 || n > 0x10000u || (n & 7) || (uint64_t)o + n > len)
        return "abi-bounds";
    if (off)
        *off = o;
    if (alen)
        *alen = n;
    return NULL;
}

#define EXP_HDR 0x40u
#define EXP_DESC 0x80u
#define EXP_MAXT 8u
#define EXP_H_PIXELS 1u
#define EXP_F_PREIMG 1u

static int name_is_colour(const char *n)
{
    return n[0] == 'c' && n[1] == 'o' && n[2] == 'l' && n[3] == 'o' && n[4] == 'r';
}

const char *agx_rj_exp_open(const void *exp, size_t len, struct agx_rj_target *t)
{
    const uint8_t *b = exp;
    uint32_t n, total;
    int pick = -1;

    if (exp == NULL || len < EXP_HDR + EXP_DESC || len > AGX_RJ_MAX_FILE)
        return "size";
    if (memcmp(b, "AGXEXP02", 8) != 0)
        return "magic";
    if (ld32(b, 8) != 2)
        return "version";
    n = ld32(b, 0xc);
    total = ld32(b, 0x10);
    if (n < 1 || n > EXP_MAXT || total < EXP_HDR + n * EXP_DESC || total > len)
        return "bounds";
    if (agx_fbv_crc32(0, b + EXP_HDR, total - EXP_HDR) != ld32(b, 0x14))
        return "crc";
    if (!(ld32(b, 0x18) & EXP_H_PIXELS))
        return "byte-compare-only";
    for (uint32_t i = 0; i < n && pick < 0; i++) {
        char nm[17];

        memcpy(nm, b + EXP_HDR + i * EXP_DESC + 0x58, 16);
        nm[16] = 0;
        if (name_is_colour(nm) && nm[5] >= '0' && nm[5] <= '9')
            pick = (int)i;
    }
    if (pick < 0)
        return "no-colour-target";
    memset(t, 0, sizeof *t);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *d = b + EXP_HDR + i * EXP_DESC;
        uint32_t nrun = ld32(d, 0x20), flags = ld32(d, 0x24), len32 = ld32(d, 8), doff = ld32(d, 0xc);
        struct agx_rj_pre *p = &t->all[i];

        if (nrun > AGX_RJ_EXP_RUNS || len32 == 0 || (uint64_t)doff + len32 > total)
            return "bounds";
        p->gpu = ld64(d, 0);
        p->len = len32;
        p->nrun = nrun;
        for (uint32_t k = 0; k < nrun; k++) {
            p->run[k][0] = ld32(d, 0x28 + 12 * k);
            p->run[k][1] = ld32(d, 0x2c + 12 * k);
            p->run[k][2] = ld32(d, 0x30 + 12 * k);
            if ((uint64_t)p->run[k][0] + p->run[k][1] > len32)
                return "bounds";
        }
        if (flags & EXP_F_PREIMG) {
            uint32_t po = ld32(d, 0x68);

            if (po < EXP_HDR || (uint64_t)po + len32 > total)
                return "bounds";
            p->img = b + po;
        }
    }
    t->nall = n;
    {
        const uint8_t *d = b + EXP_HDR + (uint32_t)pick * EXP_DESC;
        const struct agx_rj_pre *p = &t->all[pick];

        t->gpu = p->gpu;
        t->len = p->len;
        t->w = ld32(d, 0x10);
        t->h = ld32(d, 0x14);
        t->fmt = ld32(d, 0x18);
        t->samples = ld32(d, 0x1c);
        t->nrun = p->nrun;
        for (unsigned k = 0; k < p->nrun; k++)
            for (unsigned j = 0; j < 3; j++)
                t->run[k][j] = p->run[k][j];
        t->pre = p->img;
        t->index = (unsigned)pick;
        memcpy(t->name, d + 0x58, 16);
        t->name[16] = 0;
    }
    return NULL;
}

const char *agx_rj_check_picture(const struct agx_rj_target *t, const void *rgba, size_t rgba_len, const void *mask, size_t mask_len)
{
    struct agx_rgba r;

    if (t->w < 1 || t->h < 1 || t->w > FBC_MAXDIM || t->h > FBC_MAXDIM || t->w * t->h > FBC_MAXPIX)
        return "target-size";
    if (rgba == NULL || rgba_len > AGX_RJ_MAX_FILE || agx_rgba_open(&r, rgba, rgba_len) != AGX_OK)
        return "rgba";
    if (r.w != t->w || r.h != t->h)
        return "rgba-size";
    if (mask != NULL && (mask_len > AGX_RJ_MAX_FILE || agx_msk_open(mask, mask_len, t->w, t->h) != AGX_OK))
        return "mask";
    return NULL;
}

agx_status agx_rj_pixel_verdict(agx_os *os, const struct agx_rj_target *t, const uint8_t *rt, const void *rgba, size_t rgba_len, const void *mask, size_t mask_len, struct agx_rj_verdict *v,
                                const char **why)
{
    struct agx_fbc_surf sf = {0};
    struct agx_fbc_stats st;
    struct agx_rgba ex;
    struct agx_fbv_mres m;
    uint64_t pa;
    uint8_t *buf, *out, *px;
    size_t out_max, px_bytes, total;
    int fmt = agx_fbc_fmt_from_mtl(t->fmt);
    agx_status rc;
    const char *w = NULL;
    const uint8_t *mk = NULL;

    memset(v, 0, sizeof *v);
    if (why)
        *why = NULL;
    if (fmt < 0)
        fmt = AGX_FBC_RGBA8;
    if (agx_rj_check_picture(t, rgba, rgba_len, mask, mask_len) != NULL || agx_rgba_open(&ex, rgba, rgba_len) != AGX_OK) {
        if (why)
            *why = "picture";
        return AGX_EINVAL;
    }
    rc = agx_fbc_layout(&sf, t->w, t->h, (unsigned)fmt, 1, 1);
    if (rc != AGX_OK || (uint64_t)sf.data_bytes + sf.tag_bytes > t->len) {
        if (why)
            *why = "layout";
        return AGX_EINVAL;
    }
    out_max = (size_t)t->w * t->h * sf.bpp;
    px_bytes = (size_t)t->w * t->h * 4;
    total = out_max + px_bytes;
    buf = agx_alloc_coherent(os, total, 64, &pa);
    if (buf == NULL)
        return AGX_ENOMEM;
    out = buf;
    px = buf + out_max;
    rc = agx_fbc_decode(&sf, rt, sf.data_bytes, rt + sf.data_bytes, sf.tag_bytes, out, out_max, &st);
    if (rc == AGX_OK)
        rc = agx_fbc_to_rgba8((unsigned)fmt, out, out_max, t->w, t->h, px, px_bytes);
    if (rc != AGX_OK) {
        w = "decode";
        agx_free_coherent(os, buf, total);
        if (why)
            *why = w;
        return AGX_EINVAL;
    }
    if (mask != NULL)
        mk = (const uint8_t *)mask + AGX_MSK_HDR;
    agx_fbv_compare_mask(px, t->w, t->h, &ex, mk, &m);
    agx_free_coherent(os, buf, total);
    v->w = t->w;
    v->h = t->h;
    for (unsigned i = 0; i < 4; i++) {
        v->n[i] = m.n[i];
        v->bad[i] = m.bad[i];
    }
    v->first_x = m.first_x;
    v->first_y = m.first_y;
    v->first_got = m.first_got;
    v->first_exp = m.first_exp;
    v->pass = m.pass != 0 && !m.size_mismatch;
    v->has_mask = mask != NULL;
    return AGX_OK;
}

void agx_rj_log_verdict(agx_os *os, const struct agx_rj_verdict *v)
{
    agx_log(os, "agxsys: render pixel verdict %s %ux%u: exact %u (%u differ) edge %u (%u differ, not required) approx %u (%u beyond) undefined %u skipped%s\n", v->pass ? "PASS" : "FAIL", (unsigned)v->w,
            (unsigned)v->h, (unsigned)v->n[0], (unsigned)v->bad[0], (unsigned)v->n[1], (unsigned)v->bad[1], (unsigned)v->n[2], (unsigned)v->bad[2], (unsigned)v->n[3], v->has_mask ? "" : " (no mask)");
    if (!v->pass)
        agx_log(os, "agxsys: render first differing required pixel (%u,%u) got 0x%08x expected 0x%08x\n", (unsigned)v->first_x, (unsigned)v->first_y, (unsigned)v->first_got, (unsigned)v->first_exp);
}

#ifndef AGX_RENDER_OFF
static agx_status fail(struct agx_rj_res *res, enum agx_rj_stage stage, agx_status st, const char *why)
{
    res->stage = stage;
    res->st = st;
    res->why = why;
    return st;
}

agx_status agx_rj_run(struct agx_gpu *g, const struct agx_rj_files *f, uint32_t ms, struct agx_rj_res *res)
{
    const agx_submit_limits lim = {0, 1ull << 41, AGX_UMD_USC_EXEC_BASE, AGX_SUBMIT_MAX_PASSES, AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES), AGX_SUBMIT_LIM_REPLAY}; /* round 13: macOS words verbatim */
    agx_os *os = g->dev.os;
    const char *why;
    struct agx_rnd_pre pre[AGX_RPL_MAXPRE];
    unsigned npre = 0;
    enum agx_gpu_job_outcome oc = AGX_GPU_JOB_HUNG;
    int64_t so;
    agx_status st;
    uint64_t grown0;

    memset(res, 0, sizeof *res);
    res->stage = AGX_RJ_CHECK;
    if (!f->have_crc)
        return fail(res, AGX_RJ_CHECK, AGX_EINVAL, "no-crc");
    why = agx_rj_check_rpl(f->rpl, f->rpl_len, f->crc, &res->crc, &res->abi_off, &res->abi_len);
    if (why == NULL)
        why = agx_rj_exp_open(f->exp, f->exp_len, &res->tgt);
    if (why == NULL)
        why = agx_rj_check_picture(&res->tgt, f->rgba, f->rgba_len, f->mask, f->mask_len);
    if (why != NULL) {
        agx_log(os, "agxsys: render refused before anything was staged: %s (container %u bytes crc 0x%08x want 0x%08x)\n", why, (unsigned)f->rpl_len, (unsigned)res->crc, (unsigned)f->crc);
        return fail(res, AGX_RJ_CHECK, AGX_EINVAL, why);
    }
    agx_log(os, "agxsys: render container ok: %u bytes crc 0x%08x, ABI blob %u bytes at 0x%x, target %s %ux%u fmt %u len 0x%x at VA 0x%llx, %u pre-pass run(s)%s\n", (unsigned)f->rpl_len,
            (unsigned)res->crc, (unsigned)res->abi_len, (unsigned)res->abi_off, res->tgt.name, (unsigned)res->tgt.w, (unsigned)res->tgt.h, (unsigned)res->tgt.fmt, (unsigned)res->tgt.len,
            (unsigned long long)res->tgt.gpu, (unsigned)res->tgt.nrun, res->tgt.pre ? " + full image" : "");
    st = agx_gpu_light_render_prepare(g, ms, "render job", &oc);
    if (st != AGX_OK) {
        agx_log(os, "agxsys: render not started: prepare status %d\n", (int)st);
        return fail(res, AGX_RJ_PREPARE, st, NULL);
    }
    st = agx_gpu_render_stage(g, f->rpl, f->rpl_len, 1);
    if (st != AGX_OK) {
        agx_log(os, "agxsys: render not started: staging the container: status %d\n", (int)st);
        return fail(res, AGX_RJ_STAGE, st, NULL);
    }
    so = agx_gpu_render_stage_off(g, res->tgt.gpu, res->tgt.len);
    if (so < 0) {
        agx_log(os, "agxsys: render not started: the target VA 0x%llx is in no container segment\n", (unsigned long long)res->tgt.gpu);
        return fail(res, AGX_RJ_STAGE, AGX_EINVAL, "target-not-staged");
    }
    for (unsigned i = 0; i < res->tgt.nall && npre < AGX_RPL_MAXPRE; i++) {
        const struct agx_rj_pre *p = &res->tgt.all[i];
        int64_t o = agx_gpu_render_stage_off(g, p->gpu, p->len);

        if (o < 0) {
            agx_log(os, "agxsys: render: target %u (VA 0x%llx) is in no container segment: not prefilled\n", i, (unsigned long long)p->gpu);
            continue;
        }
        memset(&pre[npre], 0, sizeof pre[npre]);
        pre[npre].off = (uint32_t)o;
        pre[npre].len = p->len;
        pre[npre].nrun = p->nrun;
        pre[npre].img = p->img;
        for (unsigned k = 0; k < p->nrun; k++)
            for (unsigned j = 0; j < 3; j++)
                pre[npre].run[k][j] = p->run[k][j];
        npre++;
    }
    st = agx_gpu_render_pre_set(g, pre, npre);
    if (st != AGX_OK) {
        agx_log(os, "agxsys: render not started: the pre-pass images could not be installed: status %d\n", (int)st);
        return fail(res, AGX_RJ_STAGE, st, NULL);
    }
    grown0 = g->fwr.memreqs;
    st = agx_gpu_submit_render(g, (const uint8_t *)f->rpl + res->abi_off, res->abi_len, &lim, ms, &res->sub);
    agx_log(os, "agxsys: render submission: status %d, why %d, %u of %u pass(es), %u ms, partial renders %u rec %u%s%s, growth req %u, blob %d, latched %d\n", (int)st, (int)res->sub.why,
            res->sub.passes_done, res->sub.passes, (unsigned)res->sub.job.steps, (unsigned)res->sub.partial_renders, res->sub.recoveries, res->sub.grow_refused ? ", growth refused" : "",
            res->sub.grow_rerun ? ", re-run with growth off" : "", (unsigned)(g->fwr.memreqs - grown0), (int)res->sub.vstatus, (int)g->partial_latched);
    if (st != AGX_OK)
        return fail(res, AGX_RJ_SUBMIT, st, NULL);
    agx_dcache_inval(os, (const uint8_t *)g->rnd.rpl.stage + so, res->tgt.len); /* the GPU wrote the target; the staging memory is cached CPU memory in the driver (agx_os_wdm.c) */
    st = agx_rj_pixel_verdict(os, &res->tgt, (const uint8_t *)g->rnd.rpl.stage + so, f->rgba, f->rgba_len, f->mask, f->mask_len, &res->v, &why);
    if (st != AGX_OK) {
        agx_log(os, "agxsys: render judged nothing: %s (status %d)\n", why ? why : "?", (int)st);
        return fail(res, AGX_RJ_JUDGE, st, why);
    }
    agx_rj_log_verdict(os, &res->v);
    res->stage = AGX_RJ_DONE;
    res->st = AGX_OK;
    return AGX_OK;
}
#endif
