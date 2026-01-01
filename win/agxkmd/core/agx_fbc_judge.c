/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_fbc_judge.h. Moved from openboot/src/agx_fbc_cmd.c (colour_verdict / depth_verdict, the decode-and-compare half; the file reads stay there): same steps, same lines. */
#include "agx_fbc_judge.h"
#include "agx_fbc.h"

int agx_fbj_size_ok(agx_os *os, const char *pfx, const char *set, const struct agx_fbj_tgt *t)
{
    if (t->w < 1 || t->h < 1 || t->w > AGX_FBJ_MAXDIM || t->h > AGX_FBJ_MAXDIM || t->w * t->h > AGX_FBJ_MAXPIX) {
        agx_log(os, "%sagxfw render tri: %s pixels: FAIL: target %u %s %ux%u is beyond the picture decoder (at most %ux%u, %u pixels)\n", pfx, set, t->idx, t->name, (unsigned)t->w,
                (unsigned)t->h, AGX_FBJ_MAXDIM, AGX_FBJ_MAXDIM, AGX_FBJ_MAXPIX);
        return 0;
    }
    return 1;
}

static void first_line(agx_os *os, const char *pfx, const char *set, const struct agx_fbv_mres *m)
{
    if (!m->pass)
        agx_log(os, "%sagxfw render tri: %s pixels: first differing required pixel (%u,%u) got 0x%08x expected 0x%08x\n", pfx, set, (unsigned)m->first_x, (unsigned)m->first_y,
                (unsigned)m->first_got, (unsigned)m->first_exp);
}

int agx_fbj_colour(agx_os *os, const char *pfx, const char *set, const struct agx_fbj_tgt *t, const uint8_t *rt, uint32_t rt_bytes, const struct agx_rgba *ex, const uint8_t *mask,
                   const struct agx_fbj_work *wk, struct agx_fbv_mres *mres)
{
    struct agx_fbc_surf sf = {0};
    struct agx_fbc_stats st;
    struct agx_fbv_mres local, *m = mres ? mres : &local;
    const uint32_t w = t->w, h = t->h;
    int fmt = agx_fbc_fmt_from_mtl(t->fmt); /* the target's own format (bgra8 / rgb10a2 / srgb ... decode to the RGBA8 view the .rgba holds); unknown: RGBA8 */
    agx_status rc;

    if (fmt < 0)
        fmt = AGX_FBC_RGBA8;
    rc = agx_fbc_layout(&sf, w, h, (unsigned)fmt, 1, 1);
    if (rc != AGX_OK || (uint64_t)w * h * sf.bpp > wk->out_len || (uint64_t)sf.data_bytes + sf.tag_bytes > rt_bytes) {
        agx_log(os, "%sagxfw render tri: %s pixels: FAIL: %ux%u does not fit the target (layout status %d, %u + %u bytes of %u)\n", pfx, set, (unsigned)w, (unsigned)h, (int)rc,
                (unsigned)sf.data_bytes, (unsigned)sf.tag_bytes, (unsigned)rt_bytes);
        return 0;
    }
    rc = agx_fbc_decode(&sf, rt, sf.data_bytes, rt + sf.data_bytes, sf.tag_bytes, wk->out, wk->out_len, &st);
    if (rc == AGX_OK)
        rc = agx_fbc_to_rgba8((unsigned)fmt, wk->out, (size_t)w * h * sf.bpp, w, h, wk->rgba, (size_t)w * h * 4);
    if (rc != AGX_OK) {
        agx_log(os, "%sagxfw render tri: %s pixels: FAIL: decode refused (status %d)\n", pfx, set, (int)rc);
        return 0;
    }
    agx_fbv_compare_mask(wk->rgba, w, h, ex, mask, m);
    agx_log(os, "%sagxfw render tri: %s pixels %ux%u: target %u %s fmt %u: exact %u (%u differ), edge %u (%u differ, not required), approx %u (%u beyond %d codes), undefined %u skipped%s; %s: %s\n",
            pfx, set, (unsigned)w, (unsigned)h, t->idx, t->name, (unsigned)t->fmt, (unsigned)m->n[0], (unsigned)m->bad[0], (unsigned)m->n[1], (unsigned)m->bad[1], (unsigned)m->n[2],
            (unsigned)m->bad[2], AGX_FBV_APPROX, (unsigned)m->n[3], mask ? "" : " (no .mask file: every pixel exact)", m->pass ? "every required pixel equal" : "a required pixel differs",
            m->pass ? "PASS" : "FAIL");
    first_line(os, pfx, set, m);
    return m->pass ? 1 : 0;
}

int agx_fbj_depth(agx_os *os, const char *pfx, const char *set, const struct agx_fbj_tgt *t, const uint8_t *rt, uint32_t rt_bytes, const uint8_t *exp, const uint8_t *mask,
                  const struct agx_fbj_work *wk, struct agx_fbv_mres *mres)
{
    struct agx_fbc_surf sf = {0};
    struct agx_fbc_stats st;
    struct agx_fbv_mres local, *m = mres ? mres : &local;
    const uint32_t w = t->w, h = t->h;
    agx_status rc;

    rc = agx_fbc_layout(&sf, w, h, AGX_FBC_DEPTH32F, 1, 1);
    if (rc != AGX_OK || (uint64_t)w * h * sf.bpp > wk->out_len || (uint64_t)sf.data_bytes + sf.tag_bytes > rt_bytes) {
        agx_log(os, "%sagxfw render tri: %s pixels: FAIL: %ux%u does not fit the depth target (layout status %d, %u + %u bytes of %u)\n", pfx, set, (unsigned)w, (unsigned)h, (int)rc,
                (unsigned)sf.data_bytes, (unsigned)sf.tag_bytes, (unsigned)rt_bytes);
        return 0;
    }
    rc = agx_fbc_decode(&sf, rt, sf.data_bytes, rt + sf.data_bytes, sf.tag_bytes, wk->out, wk->out_len, &st);
    if (rc != AGX_OK) {
        agx_log(os, "%sagxfw render tri: %s pixels: FAIL: decode refused (status %d)\n", pfx, set, (int)rc);
        return 0;
    }
    agx_fbv_compare_mask_w32(wk->out, exp, w, h, mask, m);
    agx_log(os, "%sagxfw render tri: %s pixels %ux%u: target %u %s fmt %u (depth plane): exact %u (%u differ), edge %u (%u differ, not required), approx %u (%u beyond %u ulps), undefined %u skipped%s; %s: %s\n",
            pfx, set, (unsigned)w, (unsigned)h, t->idx, t->name, (unsigned)t->fmt, (unsigned)m->n[0], (unsigned)m->bad[0], (unsigned)m->n[1], (unsigned)m->bad[1], (unsigned)m->n[2],
            (unsigned)m->bad[2], AGX_FBV_DEPTH_ULPS, (unsigned)m->n[3], mask ? "" : " (no .depth.mask file: every pixel exact)",
            m->pass ? "every required pixel equal" : "a required pixel differs", m->pass ? "PASS" : "FAIL");
    first_line(os, pfx, set, m);
    return m->pass ? 1 : 0;
}
