// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the D3D11 video decoder core (AVDDDI: win/gpu/agxumd/agxumd_vdec11.[ch]) and of the decoder NV12 array (agxumd_d11res.c, planar 3), on the fake kmt.
 *
 * The D3D11 call sequence of the DDI (Begin / buffers / translate / End) is driven with the recorded DXVA buffers of `make vdecdata` (H.264, 9 streams, ~700 frames; tools/avd/dxva_pack.py) and of
 * `make hevcdata` (HEVC Main, 13 streams, 104 pictures; tools/avd/hevc_dxva.py).  The job the decoder hands to the fake kmt is compared byte for byte with the job the direct translator calls build for the
 * same inputs (those are byte-exact against h264_fp.py / hevc_fp.py in test_vdec / test_avd_hevc): the H.264 reference is the D3D12 path (agx_vdec_h264_frame + agx_vdec_h264_job); the HEVC reference
 * re-assembles the job of agx_avd_abi.h section 1c from avd_hevc_build_fp + avd_hevc_resolve with the slots and IRAP flags of hevc_fp.py (the files' surface map), so the decoder's own slot choice and its
 * per-surface IRAP record are checked against the Python's as well.  The KMD's completion is played by the test's sleep hook (it writes the status record the job names). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_vdec11.h"
#include "agxumd_vdec.h"
#include "agxumd_avd_hevc.h"
#include "agxumd_avd_job.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_d11res.h"
#include "agxumd_d11ctx.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_gg.h"
#include "agxumd_video.h"

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (uint8_t *)malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (b) { b[n] = 0; *len = (size_t)n; }
    return b;
}

/* ------------------------------------------------------------------ the fake KMD completion */
typedef struct tenv {
    agx_kmt *k;
    uint64_t clock;
    int complete;                  /* sleep() completes the last job (writes its status record) */
    uint32_t sleeps, nstatus;
    uint32_t ack;                  /* status written: 0 = OK, else the agx_avd_st value */
    uint64_t out_va;               /* when non-zero, the "AVD" writes this pattern into the output before the status */
    uint32_t out_bytes;
    uint8_t out_fill;
} tenv;
static tenv g_t;

static uint64_t t_now(void) { g_t.clock += 1000; return g_t.clock; }

static void t_sleep(uint32_t ms)
{
    const agx_fake_submit *s;
    struct agx_avd_job j;
    uint8_t cmd[AGX_AVD_JOB_HDR_BYTES + 64];
    uint64_t status_va, cookie;
    struct agx_avd_status *st;

    (void)ms;
    g_t.sleeps++;
    if (!g_t.complete || agx_kmt_fake_submit_count(g_t.k) == 0)
        return;
    s = agx_kmt_fake_submit_at(g_t.k, agx_kmt_fake_submit_count(g_t.k) - 1);
    memcpy(cmd, s->priv, sizeof cmd);
    memcpy(&j, cmd, sizeof j);
    memcpy(&status_va, cmd + AGX_AVD_JOB_HDR_BYTES + 32, 8);      /* agx_avd_h264 / agx_avd_hevc: status_va at +32 */
    memcpy(&cookie, cmd + AGX_AVD_JOB_HDR_BYTES + 40, 8);
    if (g_t.out_va) {
        uint8_t *o = (uint8_t *)agx_kmt_fake_mem_at(g_t.k, g_t.out_va, g_t.out_bytes);

        if (o)
            memset(o, g_t.out_fill, g_t.out_bytes);
    }
    st = (struct agx_avd_status *)agx_kmt_fake_mem_at(g_t.k, status_va, sizeof *st);
    if (!st)
        return;
    memset(st, 0, sizeof *st);
    st->fence = 1;
    st->status = g_t.ack;
    st->cookie = cookie;
    st->magic = AGX_AVD_STATUS_MAGIC;
    g_t.nstatus++;
}

static void t_env(agx_kmt *k)
{
    agx_vd11_env e;

    memset(&g_t, 0, sizeof g_t);
    g_t.k = k;
    g_t.complete = 1;
    e.now_ms = t_now; e.sleep_ms = t_sleep; e.log = NULL;
    agx_vd11_set_env(&e);
}

/* ------------------------------------------------------------------ H.264 */
static const char *vdir(void)
{
    const char *d = getenv("AGXUMD_VDEC_DIR");

    return d && *d ? d : "build/vdec";
}

static int kv(const char *txt, const char *key, unsigned *v1, unsigned *v2)
{
    char pat[32];
    const char *p;

    snprintf(pat, sizeof pat, "%s ", key);
    for (p = txt; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (strncmp(p, pat, strlen(pat)) == 0)
            return sscanf(p + strlen(pat), "%u %u", v1, v2 ? v2 : v1);
    return 0;
}

#define ARR 77u        /* the array id */

static void mk_surf(agx_vd11_surf *s, uint32_t slice, uint32_t W, uint32_t H)
{
    const uint32_t pitch = agx_vdec_nv12_pitch(W);

    memset(s, 0, sizeof *s);
    s->id = ARR; s->slice = slice; s->width = W; s->height = H; s->pitch = pitch;
    s->uv_off = agx_vdec_nv12_uv_offset(pitch, H);
    s->bytes = agx_vdec_nv12_bytes(pitch, H);
    s->va = 0x7100000000ull + (uint64_t)slice * ((s->bytes + 0x3fffu) & ~0x3fffull);
}

/* one stream through the decoder; the job of every frame is compared with the direct path.  Returns the frames done, -1 without data; *bad counts the mismatches */
static int h264_stream(const char *name, int *bad)
{
    char sdir[400], p[512];
    size_t n_ = 0;
    uint8_t *t;
    int n, i, done = 0;
    agx_kmt *k;
    agx_vd11_reg reg = {0};
    agx_vd11_dec *d;
    const char *why = NULL;
    agx_vdec_heap ref;
    agx_vdec_frame *fr = (agx_vdec_frame *)malloc(sizeof *fr);
    static uint8_t exp[AGXUMD_AVD_JOB_PRIV_MAX];
    uint32_t W = 0, H = 0;
    uint32_t res_[160], sub_[160];

    snprintf(sdir, sizeof sdir, "%s/%s", vdir(), name);
    snprintf(p, sizeof p, "%s/frames.txt", sdir);
    t = slurp(p, &n_);
    if (!t) { free(fr); return -1; }
    n = atoi((char *)t);
    free(t);
    snprintf(p, sizeof p, "%s/f000/frame.txt", sdir);
    t = slurp(p, &n_);
    if (!t) { free(fr); return -1; }
    {
        unsigned d1 = 0, d2 = 0;

        kv((char *)t, "dim", &d1, &d2);
        W = d1; H = d2;
    }
    free(t);
    k = agx_kmt_fake_open();
    t_env(k);
    d = agx_vd11_create(&reg, k, AGX_VD11_H264, W, H, &why);
    if (!d) { fprintf(stderr, "%s: create: %s\n", name, why); free(fr); agx_kmt_close(k); (*bad)++; return 0; }
    ref = *(const agx_vdec_heap *)agx_vd11_h264_heap(d);
    for (i = 0; i < 160; i++) { res_[i] = ARR; sub_[i] = (uint32_t)i; }
    for (i = 0; i < n; i++) {
        uint8_t *pp = NULL, *qm = NULL, *sl = NULL, *bs = NULL, *txt = NULL;
        size_t npp, nqm, nsl, nbs, ntxt;
        unsigned out = 0, slot = 0;
        agx_vd11_surf s;
        agx_vd11_stats st;
        const agx_fake_submit *sub;
        agx_vdec_frame_in in;
        uint32_t len = 0, nr;
        int rc;

#define LD(var, nm) snprintf(p, sizeof p, "%s/f%03d/" nm, sdir, i); var = slurp(p, &n##var); if (!var) { (*bad)++; goto out; }
        LD(pp, "pp.bin") LD(qm, "qm.bin") LD(sl, "sl.bin") LD(bs, "bs.bin") LD(txt, "frame.txt")
#undef LD
        kv((char *)txt, "out", &out, NULL);
        kv((char *)txt, "slot", &slot, NULL);
        mk_surf(&s, out, W, H);
        rc = agx_vd11_begin(d, &s, &why);
        if (rc == 0) rc = agx_vd11_buffer(d, AGX_VD11_BUF_PICTURE_PARAMETERS, pp, (uint32_t)npp, &why);
        if (rc == 0) rc = agx_vd11_buffer(d, AGX_VD11_BUF_INVERSE_QUANTIZATION_MATRIX, qm, (uint32_t)nqm, &why);
        if (rc == 0) rc = agx_vd11_buffer(d, AGX_VD11_BUF_SLICE_CONTROL, sl, (uint32_t)nsl, &why);
        if (rc == 0) rc = agx_vd11_buffer(d, AGX_VD11_BUF_BITSTREAM, bs, (uint32_t)nbs, &why);
        if (rc == 0) rc = agx_vd11_translate(d, &why);
        if (rc == 0) rc = agx_vd11_end(d, &why);
        if (rc != 0) { fprintf(stderr, "%s f%03d: decoder: %s\n", name, i, why ? why : "?"); (*bad)++; free(pp); free(qm); free(sl); free(bs); free(txt); goto out; }
        agx_vd11_stats_get(d, &st);
        sub = agx_kmt_fake_submit_at(k, 0);
        /* the reference: the D3D12 path's calls with the decoder's own VAs */
        memset(&in, 0, sizeof in);
        in.pp = (const agx_dxva_pp_h264 *)pp; in.qm = (const agx_dxva_qm_h264 *)qm; in.sl = (const agx_dxva_slice_h264_short *)sl;
        in.nsl = (uint32_t)(nsl / sizeof(agx_dxva_slice_h264_short));
        in.bs = bs; in.bs_len = nbs; in.bs_va = st.bs_va;
        in.nref_tex = 160; in.ref_res_id = res_; in.ref_subres = sub_;
        in.out_res_id = ARR; in.out_subres = out;
        in.out_va = s.va; in.out_pitch = s.pitch; in.out_chroma_off = s.uv_off; in.out_len = s.bytes; in.out_width = W; in.out_height = H;
        ref.va = st.heap_va;
        if (agx_vdec_h264_frame(&ref, &in, fr, &why) != 0 || agx_vdec_h264_job(fr, &in, i == 0 ? 1u : 0u, st.status_va, (uint64_t)(i + 1), exp, AGXUMD_AVD_JOB_PRIV_MAX, &len, &why) != 0) {
            fprintf(stderr, "%s f%03d: reference: %s\n", name, i, why); (*bad)++;
        } else if (!sub || sub->priv_size != len || memcmp(sub->priv, exp, len) != 0) {
            fprintf(stderr, "%s f%03d: the job differs from the direct path (len %u vs %u)\n", name, i, sub ? sub->priv_size : 0, len); (*bad)++;
        } else if (st.last_slot != slot || fr->pic.cur_slot != slot) {
            fprintf(stderr, "%s f%03d: slot %u, h264_fp %u\n", name, i, st.last_slot, slot); (*bad)++;
        }
        nr = agx_vd11_reg_wait(&reg, ARR, out) == 0 ? 0u : 1u;
        if (nr) { fprintf(stderr, "%s f%03d: the wait failed\n", name, i); (*bad)++; }
        agx_kmt_fake_reset_submits(k);
        free(pp); free(qm); free(sl); free(bs); free(txt);
        done++;
        if (*bad)
            break;
    }
out:
    {
        agx_vd11_stats st;

        agx_vd11_stats_get(d, &st);
        if (!*bad && (st.jobs != (uint32_t)done || st.done != (uint32_t)done || st.failed || st.timeouts)) { fprintf(stderr, "%s: stats jobs %u done %u failed %u timeouts %u of %d\n", name, st.jobs, st.done, st.failed, st.timeouts, done); (*bad)++; }
    }
    agx_vd11_destroy(d);
    agx_kmt_close(k);
    free(fr);
    return done;
}

TEST(vdec11_h264_every_frame_through_the_d3d11_sequence_equals_the_direct_job)
{
    static const char *const names[] = {"caba2", "caba3", "caba1d", "caba1", "caba2e", "caba3c", "mods", "cavlc", "slices"};
    int total = 0, bad = 0;

    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        const int n = h264_stream(names[i], &bad);

        if (n < 0) {
            if (i == 0) { agx_skip("no build/vdec data (make vdecdata)"); return; }
            fprintf(stderr, "stream %s: no data\n", names[i]);
            bad++;
            continue;
        }
        total += n;
    }
    printf("  vdec11 h264: %d frames, %d mismatches\n", total, bad);
    CHECK_EQ(bad, 0);
    CHECK(total >= 700);
}

/* ------------------------------------------------------------------ HEVC */
static const char *hdir(void)
{
    const char *d = getenv("AGXUMD_HEVC_DIR");

    return d && *d ? d : "build/hevc";
}

static const uint8_t *blob(const uint8_t **p, const uint8_t *end, uint32_t *n)
{
    const uint8_t *b;

    if (end - *p < 4)
        return NULL;
    *n = (uint32_t)((*p)[0] | (*p)[1] << 8 | (*p)[2] << 16 | (uint32_t)(*p)[3] << 24);
    *p += 4;
    if ((size_t)(end - *p) < *n)
        return NULL;
    b = *p;
    *p += *n;
    return b;
}

typedef struct hmap { const uint8_t *map; } hmap;
static int h_map(void *user, unsigned idx, avd_hevc_surf *o)
{
    const hmap *m = (const hmap *)user;

    if (idx >= 128 || m->map[2 * idx] == 0xff)
        return -1;
    o->slot = m->map[2 * idx];
    o->irap = m->map[2 * idx + 1];
    return 0;
}

typedef struct hctx { const agx_vd11_dec *d; const agx_vd11_surf *s; uint64_t bs_va; uint32_t ref_chroma; uint64_t slice_off[AVD_HEVC_MAX_SLICES]; } hctx;
static uint64_t h_buf(void *u, unsigned buf, unsigned idx) { const hctx *c = (const hctx *)u; return agx_vd11_hevc_buf_va(c->d, c->s, c->bs_va, buf, idx); }
static uint64_t h_add(void *u, unsigned add, unsigned idx)
{
    const hctx *c = (const hctx *)u;

    switch (add) {
    case AVD_HEVC_ADD_REF_CHROMA: return c->ref_chroma;
    case AVD_HEVC_ADD_OUT_CHROMA: return c->s->uv_off;
    case AVD_HEVC_ADD_SLICE: return c->slice_off[idx];
    default: return 0;
    }
}

/* the expected job of section 1c from the direct translator calls */
static int hevc_expect(const agx_vd11_dec *d, const agx_vd11_surf *s, uint64_t bs_va, uint64_t status_va, uint64_t cookie, uint32_t flags, const agx_dxva_pp_hevc *pp,
                       const uint8_t *sl, uint32_t nsl, const uint8_t *bs, uint32_t nbs, const uint8_t *map, uint8_t *out, uint32_t *len, const char **why)
{
    static avd_hevc_fp fp;
    static avd_hevc_slice hs[AVD_HEVC_MAX_SLICES];
    avd_hevc_facts f;
    avd_hevc_pic pic;
    avd_hevc_sizes z;
    hmap hm = {map};
    hctx c;
    avd_hevc_va_ops ops;
    const avd_hevc_slice *prev = NULL;
    struct agx_avd_job j;
    struct agx_avd_hevc b;
    struct agx_avd_range r;
    uint32_t k, o = 0, n, head;

    if (avd_hevc_facts_from_dxva(pp, &f, why) != 0 || avd_hevc_pic_from_dxva(pp, h_map, &hm, &pic, why) != 0)
        return -1;
    avd_hevc_sizes_of(&f, &z);
    memset(&c, 0, sizeof c);
    c.d = d; c.s = s; c.bs_va = bs_va; c.ref_chroma = z.ref_chroma_off;
    for (k = 0; k < nsl; k++) {
        agx_dxva_slice_hevc_short x;
        size_t noff, nlen;

        memcpy(&x, sl + k * sizeof x, sizeof x);
        if (avd_hevc_find_nal(bs, nbs, &x, &noff, &nlen, why) != 0 || avd_hevc_parse_slice(&f, &pic, bs + noff, nlen, prev, &hs[k], why) != 0)
            return -1;
        if (!hs[k].dependent) prev = &hs[k];
        c.slice_off[k] = noff + hs[k].data_start;
    }
    if (avd_hevc_build_fp(&f, hs, nsl, &pic, &fp, why) != 0)
        return -1;
    ops.user = &c; ops.buf_va = h_buf; ops.addend = h_add;
    avd_hevc_resolve(&fp, &ops);
    n = fp.nslices;
    head = AVD_HEVC_SLICE_BASE + n * AVD_HEVC_SLICE_STRIDE;
    memset(&j, 0, sizeof j); memset(&b, 0, sizeof b);
    j.magic = AGX_AVD_JOB_MAGIC; j.version = AGX_AVD_JOB_VERSION; j.size = AGX_AVD_HEVC_BYTES(1, n); j.codec = AGX_AVD_CODEC_HEVC; j.flags = flags;
    b.head_bytes = head; b.n_slices = n; b.n_wu = n; b.n_ranges = 1; b.bs_va = bs_va; b.bs_bytes = nbs; b.status_va = status_va; b.cookie = cookie;
    r.va = s->va; r.bytes = (uint32_t)s->bytes; r.flags = AGX_AVD_RANGE_AFTER;
    memcpy(out + o, &j, sizeof j); o += sizeof j;
    memcpy(out + o, &b, sizeof b); o += sizeof b;
    memcpy(out + o, &r, sizeof r); o += sizeof r;
    memcpy(out + o, fp.head, head); o += head;
    memcpy(out + o, fp.wu, n * AVD_HEVC_WORK_STRIDE); o += n * AVD_HEVC_WORK_STRIDE;
    *len = o;
    return 0;
}

static int hevc_stream(const char *name, int *bad)
{
    char path[512];
    size_t nf = 0;
    uint8_t *fr;
    const uint8_t *q, *end;
    uint32_t n, i;
    agx_kmt *k = NULL;
    agx_vd11_reg reg = {0};
    agx_vd11_dec *d = NULL;
    static uint8_t exp[AGXUMD_AVD_JOB_PRIV_MAX];
    int done = 0;

    snprintf(path, sizeof path, "%s/%s.frames", hdir(), name);
    fr = slurp(path, &nf);
    if (!fr)
        return -1;
    if (nf < 8 || memcmp(fr, "HEVD", 4) != 0) { free(fr); return -1; }
    n = (uint32_t)(fr[4] | fr[5] << 8 | fr[6] << 16 | (uint32_t)fr[7] << 24);
    q = fr + 8; end = fr + nf;
    for (i = 0; i < n; i++) {
        uint32_t len[11], kk;
        const uint8_t *b[11];
        agx_dxva_pp_hevc pp;
        avd_hevc_facts facts;
        agx_vd11_surf s;
        agx_vd11_stats st;
        const agx_fake_submit *sub;
        const char *why = "?";
        uint32_t elen = 0, slot_py;
        uint8_t irap_py, irap_got;
        int rc;

        for (kk = 0; kk < 11; kk++)
            if (!(b[kk] = blob(&q, end, &len[kk]))) { fprintf(stderr, "%s: bad container at frame %u\n", name, i); (*bad)++; goto out; }
        memcpy(&pp, b[0], sizeof pp);
        if (avd_hevc_facts_from_dxva(&pp, &facts, &why) != 0) { fprintf(stderr, "%s f%03u: facts: %s\n", name, i, why); (*bad)++; goto out; }
        if (!d) {
            k = agx_kmt_fake_open();
            t_env(k);
            d = agx_vd11_create(&reg, k, AGX_VD11_HEVC, facts.width, facts.height, &why);
            if (!d) { fprintf(stderr, "%s: create: %s\n", name, why); (*bad)++; goto out; }
        }
        mk_surf(&s, pp.CurrPic & 0x7fu, facts.width, facts.height);
        rc = agx_vd11_begin(d, &s, &why);
        if (rc == 0) rc = agx_vd11_buffer(d, AGX_VD11_BUF_PICTURE_PARAMETERS, b[0], len[0], &why);
        if (rc == 0) rc = agx_vd11_buffer(d, AGX_VD11_BUF_SLICE_CONTROL, b[1], len[1], &why);
        if (rc == 0) rc = agx_vd11_buffer(d, AGX_VD11_BUF_BITSTREAM, b[2], len[2], &why);
        if (rc == 0) rc = agx_vd11_translate(d, &why);
        if (rc == 0) rc = agx_vd11_end(d, &why);
        if (rc != 0) { fprintf(stderr, "%s f%03u: decoder: %s\n", name, i, why ? why : "?"); (*bad)++; goto out; }
        agx_vd11_stats_get(d, &st);
        sub = agx_kmt_fake_submit_at(k, 0);
        if (hevc_expect(d, &s, st.bs_va, st.status_va, (uint64_t)i + 1, i == 0 ? 1u : 0u, &pp, b[1], len[1] / (uint32_t)sizeof(agx_dxva_slice_hevc_short), b[2], len[2], b[7], exp, &elen, &why) != 0) {
            fprintf(stderr, "%s f%03u: reference: %s\n", name, i, why); (*bad)++; goto out;
        }
        if (!sub || sub->priv_size != elen || memcmp(sub->priv, exp, elen) != 0) {
            fprintf(stderr, "%s f%03u: the job differs from the direct path (len %u vs %u)\n", name, i, sub ? sub->priv_size : 0, elen);
            if (sub && sub->priv_size == elen)
                for (uint32_t x = 0; x < elen; x++)
                    if (sub->priv[x] != exp[x]) { fprintf(stderr, "  first at +0x%x: got %02x want %02x\n", x, sub->priv[x], exp[x]); break; }
            (*bad)++; goto out;
        }
        slot_py = b[7][2 * s.slice];
        irap_py = b[7][2 * s.slice + 1];
        if (st.last_slot != slot_py) { fprintf(stderr, "%s f%03u: slot %u, hevc_fp %u\n", name, i, st.last_slot, slot_py); (*bad)++; goto out; }
        {
            uint32_t slot_got = 0xffffffffu;

            if (agx_vd11_surf_info(d, ARR, s.slice, &slot_got, &irap_got) != 0 || slot_got != slot_py) { fprintf(stderr, "%s f%03u: the surface record does not hold slot %u\n", name, i, slot_py); (*bad)++; goto out; }
            if (irap_got != irap_py) { fprintf(stderr, "%s f%03u: irap %u, hevc_fp %u\n", name, i, irap_got, irap_py); (*bad)++; goto out; }
        }
        if (agx_vd11_reg_wait(&reg, ARR, s.slice) != 0) { fprintf(stderr, "%s f%03u: the wait failed\n", name, i); (*bad)++; goto out; }
        agx_kmt_fake_reset_submits(k);
        done++;
    }
out:
    if (d) {
        agx_vd11_stats st;

        agx_vd11_stats_get(d, &st);
        if (!*bad && (st.jobs != (uint32_t)done || st.done != (uint32_t)done || st.failed || st.timeouts)) { fprintf(stderr, "%s: stats jobs %u done %u failed %u timeouts %u of %d\n", name, st.jobs, st.done, st.failed, st.timeouts, done); (*bad)++; }
        agx_vd11_destroy(d);
        agx_kmt_close(k);
    }
    free(fr);
    return done;
}

TEST(vdec11_hevc_every_picture_through_the_d3d11_sequence_equals_the_direct_job)
{
    static const char *const names[] = {"hevc-i3", "hevc-p8", "hevc-b10", "hevc-slices", "hevc-ctb32", "hevc-ctb16-odd", "hevc-wpp", "hevc-wp", "hevc-fade", "hevc-b4", "hevc-opengop", "hevc-amp", "hevc-nodbf"};
    int total = 0, bad = 0;

    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        const int n = hevc_stream(names[i], &bad);

        if (n < 0) {
            if (i == 0) { agx_skip("no build/hevc data (make hevcdata)"); return; }
            fprintf(stderr, "stream %s: no data\n", names[i]);
            bad++;
            continue;
        }
        total += n;
    }
    printf("  vdec11 hevc: %d pictures, %d mismatches\n", total, bad);
    CHECK_EQ(bad, 0);
    CHECK(total >= 100);
}

/* ------------------------------------------------------------------ refusals and error policy */
static void sample_h264(uint8_t **pp, size_t *npp, uint8_t **sl, size_t *nsl, uint8_t **bs, size_t *nbs, uint8_t **qm, size_t *nqm)
{
    char p[512];

    snprintf(p, sizeof p, "%s/caba1/f000/pp.bin", vdir()); *pp = slurp(p, npp);
    snprintf(p, sizeof p, "%s/caba1/f000/sl.bin", vdir()); *sl = slurp(p, nsl);
    snprintf(p, sizeof p, "%s/caba1/f000/bs.bin", vdir()); *bs = slurp(p, nbs);
    snprintf(p, sizeof p, "%s/caba1/f000/qm.bin", vdir()); *qm = slurp(p, nqm);
}

TEST(vdec11_refusals_are_reported_at_the_buffer_call_and_a_failed_job_is_counted)
{
    uint8_t *pp, *sl, *bs, *qm;
    size_t npp = 0, nsl = 0, nbs = 0, nqm = 0;
    agx_kmt *k = agx_kmt_fake_open();
    agx_vd11_reg reg = {0};
    agx_vd11_dec *d;
    agx_vd11_surf s;
    agx_vd11_stats st;
    const char *why = NULL;

    sample_h264(&pp, &npp, &sl, &nsl, &bs, &nbs, &qm, &nqm);
    if (!pp || !sl || !bs || !qm) { agx_skip("no build/vdec data"); agx_kmt_close(k); return; }
    t_env(k);
    d = agx_vd11_create(&reg, k, AGX_VD11_H264, 176, 144, &why);
    CHECK(d != NULL);
    mk_surf(&s, 0, 176, 144);
    /* a buffer outside a frame, a second Begin */
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_PICTURE_PARAMETERS, pp, (uint32_t)npp, &why), -1);
    CHECK_EQ(agx_vd11_begin(d, &s, &why), 0);
    CHECK_EQ(agx_vd11_begin(d, &s, &why), -1);
    /* a field picture is refused at the call that completes the frame (wBitFields bit 0) */
    {
        uint8_t *bad = (uint8_t *)malloc(npp);

        memcpy(bad, pp, npp);
        bad[6] |= 1;                                                    /* wBitFields low byte: field_pic_flag (offset 6 of DXVA_PicParams_H264: 2 + 2 + 1 + 1) */
        CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_PICTURE_PARAMETERS, bad, (uint32_t)npp, &why), 0);
        free(bad);
    }
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_SLICE_CONTROL, sl, (uint32_t)nsl, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_BITSTREAM, bs, (uint32_t)nbs, &why), 0);
    CHECK_EQ(agx_vd11_translate(d, &why), -1);
    CHECK(strstr(why, "field") != NULL);
    CHECK_EQ(agx_vd11_end(d, &why), 1);                                   /* nothing queued */
    CHECK_EQ(agx_kmt_fake_submit_count(k), 0u);
    /* a short picture-parameters buffer, a slice buffer that is not whole entries */
    CHECK_EQ(agx_vd11_begin(d, &s, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_PICTURE_PARAMETERS, pp, 100, &why), -1);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_SLICE_CONTROL, sl, 7, &why), -1);
    CHECK_EQ(agx_vd11_end(d, &why), 1);                                   /* incomplete: dropped */
    /* a good frame whose job the KMD reports as failed (ack 2): counted, the surface is no reference afterwards */
    g_t.ack = AGX_AVD_ST_FAILED;
    CHECK_EQ(agx_vd11_begin(d, &s, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_PICTURE_PARAMETERS, pp, (uint32_t)npp, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_INVERSE_QUANTIZATION_MATRIX, qm, (uint32_t)nqm, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_SLICE_CONTROL, sl, (uint32_t)nsl, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_BITSTREAM, bs, (uint32_t)nbs, &why), 0);
    CHECK_EQ(agx_vd11_translate(d, &why), 0);
    CHECK_EQ(agx_vd11_end(d, &why), 0);
    CHECK_EQ(agx_kmt_fake_submit_count(k), 1u);
    CHECK_EQ(agx_vd11_reg_wait(&reg, ARR, 0), 0);
    agx_vd11_stats_get(d, &st);
    CHECK_EQ(st.jobs, 1u);
    CHECK_EQ(st.done, 1u);
    CHECK_EQ(st.failed, 1u);
    CHECK_EQ(st.refused, 2u);                                              /* the field picture and the incomplete frame */
    /* a job nobody completes: the wait gives up after the timeout, once */
    g_t.complete = 0;
    CHECK_EQ(agx_vd11_begin(d, &s, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_PICTURE_PARAMETERS, pp, (uint32_t)npp, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_SLICE_CONTROL, sl, (uint32_t)nsl, &why), 0);
    CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_BITSTREAM, bs, (uint32_t)nbs, &why), 0);
    CHECK_EQ(agx_vd11_end(d, &why), 0);
    CHECK_EQ(agx_vd11_reg_wait(&reg, ARR, 0), -1);
    CHECK_EQ(agx_vd11_reg_wait(&reg, ARR, 0), 0);                          /* not waited for twice */
    agx_vd11_stats_get(d, &st);
    CHECK_EQ(st.timeouts, 1u);
    agx_vd11_destroy(d);
    CHECK(reg.head == NULL);
    free(pp); free(sl); free(bs); free(qm);
    agx_kmt_close(k);
}

TEST(vdec11_the_bitstream_goes_to_a_ring_so_the_app_buffer_is_free_at_once)
{
    uint8_t *pp, *sl, *bs, *qm;
    size_t npp = 0, nsl = 0, nbs = 0, nqm = 0;
    agx_kmt *k = agx_kmt_fake_open();
    agx_vd11_reg reg = {0};
    agx_vd11_dec *d;
    agx_vd11_surf s;
    agx_vd11_stats st[3];
    const char *why = NULL;

    sample_h264(&pp, &npp, &sl, &nsl, &bs, &nbs, &qm, &nqm);
    if (!pp || !sl || !bs || !qm) { agx_skip("no build/vdec data"); agx_kmt_close(k); return; }
    t_env(k);
    g_t.complete = 0;                                   /* nothing completes: the ring has to hand out two different buffers, then wait */
    d = agx_vd11_create(&reg, k, AGX_VD11_H264, 176, 144, &why);
    CHECK(d != NULL);
    for (int i = 0; i < 3; i++) {
        mk_surf(&s, (uint32_t)i, 176, 144);
        CHECK_EQ(agx_vd11_begin(d, &s, &why), 0);
        CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_PICTURE_PARAMETERS, pp, (uint32_t)npp, &why), 0);
        CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_SLICE_CONTROL, sl, (uint32_t)nsl, &why), 0);
        CHECK_EQ(agx_vd11_buffer(d, AGX_VD11_BUF_BITSTREAM, bs, (uint32_t)nbs, &why), 0);
        CHECK_EQ(agx_vd11_end(d, &why), 0);
        agx_vd11_stats_get(d, &st[i]);
        if (i == 1)
            g_t.complete = 1;                           /* the third Begin must wait for job 1 (same ring entry as job 3) */
    }
    CHECK(st[0].bs_va != st[1].bs_va);
    CHECK_EQ(st[0].bs_va, st[2].bs_va);
    CHECK(g_t.sleeps > 0);
    agx_vd11_destroy(d);
    free(pp); free(sl); free(bs); free(qm);
    agx_kmt_close(k);
}

TEST(vdec11_probe_and_create_need_a_node_1_context)
{
    agx_kmt *k = agx_kmt_fake_open();
    const char *why = NULL;

    CHECK_EQ(agx_vd11_probe(k), 1);
    CHECK(agx_vd11_create(NULL, k, 9, 176, 144, &why) == NULL);
    CHECK(agx_vd11_create(NULL, k, AGX_VD11_H264, 8, 8, &why) == NULL);              /* below 16 x 16 */
    CHECK(agx_vd11_create(NULL, k, AGX_VD11_HEVC, 8192, 4320, &why) == NULL);        /* above 4096 x 2304 */
    {
        agx_vd11_dec *d = agx_vd11_create(NULL, k, AGX_VD11_HEVC, 1920, 1080, &why);

        CHECK(d != NULL);
        agx_vd11_destroy(d);
        d = agx_vd11_create(NULL, k, AGX_VD11_H264, 3840, 2160, &why);
        CHECK(d != NULL);                                                           /* the DPB shrinks to fit the budget */
        agx_vd11_destroy(d);
    }
    CHECK_EQ(agx_kmt_fake_live_allocs(k), 0u);
    agx_kmt_close(k);
}

/* ------------------------------------------------------------------ the decoder array (agxumd_d11res.c planar 3) and its consumers */
typedef struct fx {
    agx_kmt *k;
    agx_kmt_ctx *kc;
    agx_front *front;
    agx_d3d11_dev *dev;
    agx_d11_dev d;
    agx_d11_ctx ctx;
    agx_vd11_reg reg;
} fx;

static void on_err(void *u, int32_t hr) { (void)u; (void)hr; }

static void fx_open(fx *x)
{
    agx_front_config fc;
    agx_d3d11_dev_config dc;

    memset(x, 0, sizeof *x);
    memset(&fc, 0, sizeof fc);
    x->k = agx_kmt_fake_open();
    x->front = agx_front_create(x->k, &fc);
    memset(&dc, 0, sizeof dc);
    dc.kmt = x->k;
    dc.on_error = on_err;
    x->dev = agx_d3d11_dev_create(&dc, 0);
    x->kc = agx_d3d11_dev_ctx(x->dev);
    agx_d11_dev_init(&x->d, x->dev, x->front, x->k, x->kc, NULL);
    CHECK_EQ(agx_d11_ctx_init(&x->ctx, x->dev, &x->d, x->front, NULL), 0);
    x->d.ctx = &x->ctx;
}

static void fx_close(fx *x)
{
    agx_d11_dev_fini(&x->d);
    agx_d11_ctx_fini(&x->ctx);
    agx_front_destroy(x->front);
    agx_d3d11_dev_destroy(x->dev);
    agx_kmt_close(x->k);
}

static void mk_dec(agx_d11_create *c, uint32_t w, uint32_t h, uint32_t n)
{
    memset(c, 0, sizeof *c);
    c->dim = AGX_D11_DIM_TEX2D; c->usage = AGX_D11_USAGE_DEFAULT; c->bind = AGX_D11_BIND_DECODER | AGX_D11_BIND_SRV; c->width = w; c->height = h; c->depth = c->mips = c->samples = 1;
    c->array = n;
    c->dxgi_format = 103;
    c->rt_resource = (void *)(uintptr_t)0x2000;
}

TEST(vdec11_a_decoder_array_is_one_linear_allocation_and_a_copy_waits_for_the_decode)
{
    fx x;
    agx_d11_create c;
    agx_d11_res r, st, pl, none;
    agx_d11_decsurf ds, d0;
    agx_d11_mapped m;
    const uint64_t was = agx_gg_bits();
    uint8_t *mem;
    const uint32_t W = 176, H = 144;

    agx_gg_set(AGX_GG_DEFAULT);
    fx_open(&x);
    t_env(x.k);
    /* off by default: the bind is refused like any NV12 shape without a path */
    mk_dec(&c, W, H, 4);
    CHECK(agx_d11_res_create(&x.d, &none, &c) != 0);
    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_AVDDEC);
    CHECK(agx_d11_res_create(&x.d, &none, &c) != 0);                       /* no decoder registry yet: the video sub-object arms it with the node probe */
    x.d.dec_u = &x.reg;
    x.d.dec_wait = agx_vd11_reg_wait;
    CHECK_EQ(agx_d11_res_create(&x.d, &r, &c), 0);
    CHECK_EQ(r.planar, 3u);
    CHECK(r.cur == NULL);
    CHECK_EQ(agx_d11_decsurf_get(&r, 0, &d0), 0);
    CHECK_EQ(agx_d11_decsurf_get(&r, 3, &ds), 0);
    CHECK(agx_d11_decsurf_get(&r, 4, &ds) != 0);
    CHECK_EQ(d0.pitch, 192u);                                              /* align64(176) */
    CHECK_EQ(d0.uv_off, 192ull * 160);                                     /* CbCr after align32(144) = 160 rows */
    CHECK_EQ(d0.bytes, 192ull * 160 * 3 / 2);
    CHECK_EQ(d0.va & 0x3fffu, 0u);
    CHECK_EQ(agx_d11_decsurf_get(&r, 3, &ds), 0);
    CHECK_EQ(ds.va - d0.va, 3 * ((d0.bytes + 0x3fffu) & ~0x3fffull));
    CHECK_EQ(d0.pitch, (uint32_t)agx_vdec_nv12_pitch(W));
    CHECK_EQ(d0.uv_off, agx_vdec_nv12_uv_offset(agx_vdec_nv12_pitch(W), H));
    /* a decode into slice 2 (the fake AVD writes a pattern, then the status) and a CPU copy of that slice: the copy blocks on the decode */
    {
        agx_vd11_dec *dec;
        uint8_t *pp, *sl, *bs, *qm;
        size_t npp = 0, nsl = 0, nbs = 0, nqm = 0;
        agx_vd11_surf s;
        const char *why = NULL;

        sample_h264(&pp, &npp, &sl, &nsl, &bs, &nbs, &qm, &nqm);
        if (!pp) { agx_skip("no build/vdec data"); goto end; }
        dec = agx_vd11_create(&x.reg, x.k, AGX_VD11_H264, W, H, &why);
        CHECK(dec != NULL);
        CHECK_EQ(agx_d11_decsurf_get(&r, 2, &ds), 0);
        s.id = ds.id; s.slice = ds.slice; s.width = ds.width; s.height = ds.height; s.pitch = ds.pitch; s.va = ds.va; s.uv_off = ds.uv_off; s.bytes = ds.bytes;
        g_t.out_va = ds.va; g_t.out_bytes = (uint32_t)ds.bytes; g_t.out_fill = 0x5a;
        CHECK_EQ(agx_vd11_begin(dec, &s, &why), 0);
        CHECK_EQ(agx_vd11_buffer(dec, AGX_VD11_BUF_PICTURE_PARAMETERS, pp, (uint32_t)npp, &why), 0);
        CHECK_EQ(agx_vd11_buffer(dec, AGX_VD11_BUF_SLICE_CONTROL, sl, (uint32_t)nsl, &why), 0);
        CHECK_EQ(agx_vd11_buffer(dec, AGX_VD11_BUF_BITSTREAM, bs, (uint32_t)nbs, &why), 0);
        CHECK_EQ(agx_vd11_end(dec, &why), 0);
        mk_dec(&c, W, H, 1);
        c.usage = AGX_D11_USAGE_STAGING; c.bind = 0; c.cpu_access = 3;
        CHECK_EQ(agx_d11_res_create(&x.d, &st, &c), 0);
        CHECK_EQ(st.planar, 2u);
        CHECK_EQ(g_t.nstatus, 0u);                                          /* not completed yet */
        CHECK_EQ(agx_d11_nv12_copy_dec(&x.d, &st, 0, 0, &r, 2, NULL), 0);
        CHECK_EQ(g_t.nstatus, 1u);                                          /* the copy waited */
        CHECK_EQ(agx_d11_map(&x.d, &st, 0, AGX_D11_MAP_READ, 0, &m), 0);
        CHECK_EQ(((const uint8_t *)m.data)[0], 0x5a);
        CHECK_EQ(((const uint8_t *)m.data)[(size_t)(m.row_pitch) * (H - 1) + W - 1], 0x5a);
        CHECK_EQ(((const uint8_t *)m.data)[(size_t)m.row_pitch * H + W - 1], 0x5a);            /* the last chroma byte of the first chroma row */
        CHECK_EQ(agx_d11_unmap(&x.d, &st, 0), 0);
        /* slice 1 was not written: zeros; an out-of-range slice is refused; a decoder array is no copy destination */
        mem = (uint8_t *)agx_kmt_fake_mem_at(x.k, d0.va, 16);
        CHECK(mem != NULL && mem[0] == 0);
        CHECK(agx_d11_nv12_copy_dec(&x.d, &st, 0, 0, &r, 9, NULL) != 0);
        /* a DEFAULT NV12 (the planes) as the destination: an upload of the same rows */
        mk_dec(&c, W, H, 1);
        c.bind = AGX_D11_BIND_SRV | AGX_D11_BIND_RT;
        CHECK_EQ(agx_d11_res_create(&x.d, &pl, &c), 0);
        CHECK_EQ(pl.planar, 1u);
        CHECK_EQ(agx_d11_nv12_copy_dec(&x.d, &pl, 0, 0, &r, 2, NULL), 0);
        agx_d11_res_destroy(&x.d, &pl);
        agx_d11_res_destroy(&x.d, &st);
        agx_vd11_destroy(dec);
        free(pp); free(sl); free(bs); free(qm);
    }
end:
    agx_d11_res_destroy(&x.d, &r);                                         /* waits for any job on the array first (none left) */
    fx_close(&x);
    agx_gg_set(was);
}

TEST(vdec11_the_d3d11_format_table_never_claims_decoder_output_by_itself)
{
    CHECK(agx_format_support(103) & AGX_FSUP_DECODER_OUTPUT);                  /* the D3D12 table (b2) */
    CHECK(!(agx_d3d11_format_support(103) & AGX_FSUP_DECODER_OUTPUT));         /* D3D11: CheckFormatSupport adds it with AVDDEC and a node only */
}
