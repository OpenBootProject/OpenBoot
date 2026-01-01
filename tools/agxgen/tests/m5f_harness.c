// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host harness for tools/agxgen/tests/test_m5f.py: the monitor's own pure functions of the integration image 88fd6ddaf350cc0f53085ad25609ff0c6ea1ad22 (agx_exp2_open, agx_exp2_pick_colour /
 * pick_depth, agx_fbc_fmt_from_mtl, agx_fbc_layout / decode / to_rgba8, agx_rgba_open, agx_msk_open, agx_fbv_compare_mask / _w32), called in the order of
 * agx_fbc_pixel_verdict_set -> colour_verdict / depth_verdict (openboot/src/agx_fbc_cmd.c at that commit). The replayed target is the .exp's own post-pass image.
 *
 *   m5f_harness verdict <dir> <name> [<name> ...]   per name: <dir>/<name>.exp .rgba .mask (.depth.bin .depth.mask); one pool kept across the names; prints one line per name
 *   m5f_harness view <mtl> <w> <h> <rawfile>        agx_fbc_to_rgba8 of w*h raw texels of that MTLPixelFormat (as colour_verdict picks it: unknown -> RGBA8); prints the view as hex
 *   m5f_harness fmtmap                              "mtl fmtindex bpp" for every MTLPixelFormat code 0..299 the monitor knows
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_fbc.h"
#include "agx_fbc_view.h"
#include "agx_rplfile.h"
#include "agx_render_replay.h"
agx_status agx_rpl_open(struct agx_rpl *r, const void *img, size_t len) { (void)r; (void)img; (void)len; return AGX_EINVAL; } /* stub: only agx_rplf_check (not called) uses it */

#define FBC_MAXDIM 512u
#define FBC_MAXPIX 65536u
#define OFF_EXP 0u
#define EXP_MAX (AGX_RGBA_HDR + FBC_MAXPIX * 4)
#define OFF_OUT 0x40040u
#define OUT_MAX 0x40000u
#define OFF_RGBA 0x80040u
#define OFF_MASK 0xC0040u
#define MASK_MAX (AGX_MSK_HDR + FBC_MAXPIX)
#define AGX_FBC_POOL (OFF_MASK + 0x10040u)

static uint8_t *pool;

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    if (!f) { *n = (size_t)-1; return NULL; }
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    b = malloc(*n ? *n : 1);
    if (fread(b, 1, *n, f) != *n) { fclose(f); free(b); *n = (size_t)-1; return NULL; }
    fclose(f);
    return b;
}

static uint8_t *load(const char *dir, const char *name, const char *ext, size_t *n)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s%s", dir, name, ext);
    return slurp(p, n);
}

/* mask as colour_verdict / depth_verdict read it: a file size outside 0x14..MASK_MAX is "no mask" */
static const uint8_t *mask_of(const char *dir, const char *name, const char *ext, uint32_t w, uint32_t h, int *bad)
{
    size_t mn;
    uint8_t *mb = load(dir, name, ext, &mn);

    *bad = 0;
    if (mb && mn >= AGX_MSK_HDR && mn <= MASK_MAX) {
        memcpy(pool + OFF_MASK, mb, mn);
        free(mb);
        if (agx_msk_open(pool + OFF_MASK, mn, w, h) != AGX_OK) { *bad = 1; return NULL; }
        return pool + OFF_MASK + AGX_MSK_HDR;
    }
    free(mb);
    return NULL;
}

static int colour_verdict(const char *dir, const char *name, const struct agx_exp2_tgt *t, unsigned idx)
{
    struct agx_fbc_surf sf = {0};
    struct agx_fbc_stats st;
    struct agx_rgba ex;
    struct agx_fbv_mres m;
    size_t rn;
    uint8_t *rb;
    const uint8_t *mask;
    int fmt = agx_fbc_fmt_from_mtl(t->fmt), bad;
    uint32_t w = t->w, h = t->h;
    agx_status rc;

    if (fmt < 0) fmt = AGX_FBC_RGBA8;
    if (w < 1 || h < 1 || w > FBC_MAXDIM || h > FBC_MAXDIM || w * h > FBC_MAXPIX) { printf("%s: FAIL beyond decoder\n", name); return 1; }
    rb = load(dir, name, ".rgba", &rn);
    if (!rb || rn < AGX_RGBA_HDR || rn > EXP_MAX) { printf("%s: FAIL rgba missing or out of range\n", name); return 1; }
    if (rn != AGX_RGBA_HDR + (uint64_t)w * h * 4) { printf("%s: FAIL rgba size %zu does not match the target\n", name, rn); return 1; }
    memcpy(pool + OFF_EXP, rb, rn);
    free(rb);
    if (agx_rgba_open(&ex, pool + OFF_EXP, rn) != AGX_OK || ex.w != w || ex.h != h) { printf("%s: FAIL rgba invalid\n", name); return 1; }
    mask = mask_of(dir, name, ".mask", w, h, &bad);
    if (bad) { printf("%s: FAIL mask invalid\n", name); return 1; }
    rc = agx_fbc_layout(&sf, w, h, (unsigned)fmt, 1, 1);
    if (rc != AGX_OK || (uint64_t)w * h * sf.bpp > OUT_MAX || (uint64_t)sf.data_bytes + sf.tag_bytes > t->len) { printf("%s: FAIL does not fit\n", name); return 1; }
    rc = agx_fbc_decode(&sf, t->post, sf.data_bytes, t->post + sf.data_bytes, sf.tag_bytes, pool + OFF_OUT, OUT_MAX, &st);
    if (rc == AGX_OK) rc = agx_fbc_to_rgba8((unsigned)fmt, pool + OFF_OUT, (size_t)w * h * sf.bpp, w, h, pool + OFF_RGBA, (size_t)w * h * 4);
    if (rc != AGX_OK) { printf("%s: FAIL decode refused %d\n", name, (int)rc); return 1; }
    agx_fbv_compare_mask(pool + OFF_RGBA, w, h, &ex, mask, &m);
    printf("%s: pixels %ux%u: target %u %s fmt %u: exact %u (%u differ), edge %u (%u differ), approx %u (%u beyond), undefined %u; %s\n", name, (unsigned)w, (unsigned)h, idx, t->name, (unsigned)t->fmt,
           m.n[0], m.bad[0], m.n[1], m.bad[1], m.n[2], m.bad[2], m.n[3], m.pass ? "PASS" : "FAIL");
    if (!m.pass) printf("%s: first differing required pixel (%u,%u) got 0x%08x expected 0x%08x\n", name, (unsigned)m.first_x, (unsigned)m.first_y, (unsigned)m.first_got, (unsigned)m.first_exp);
    return m.pass ? 0 : 1;
}

static int depth_verdict(const char *dir, const char *name, const struct agx_exp2_tgt *t, unsigned idx)
{
    struct agx_fbc_surf sf = {0};
    struct agx_fbc_stats st;
    struct agx_fbv_mres m;
    size_t rn;
    uint8_t *rb;
    const uint8_t *mask;
    int bad;
    uint32_t w = t->w, h = t->h;
    agx_status rc;

    if (w < 1 || h < 1 || w > FBC_MAXDIM || h > FBC_MAXDIM || w * h > FBC_MAXPIX) { printf("%s: FAIL beyond decoder\n", name); return 1; }
    rb = load(dir, name, ".depth.bin", &rn);
    if (!rb || rn != (size_t)w * h * 4 || rn > OUT_MAX) { printf("%s: FAIL depth.bin missing or wrong size\n", name); return 1; }
    memcpy(pool + OFF_EXP, rb, rn);
    free(rb);
    mask = mask_of(dir, name, ".depth.mask", w, h, &bad);
    if (bad) { printf("%s: FAIL depth.mask invalid\n", name); return 1; }
    rc = agx_fbc_layout(&sf, w, h, AGX_FBC_DEPTH32F, 1, 1);
    if (rc != AGX_OK || (uint64_t)w * h * sf.bpp > OUT_MAX || (uint64_t)sf.data_bytes + sf.tag_bytes > t->len) { printf("%s: FAIL does not fit\n", name); return 1; }
    rc = agx_fbc_decode(&sf, t->post, sf.data_bytes, t->post + sf.data_bytes, sf.tag_bytes, pool + OFF_OUT, OUT_MAX, &st);
    if (rc != AGX_OK) { printf("%s: FAIL decode refused %d\n", name, (int)rc); return 1; }
    agx_fbv_compare_mask_w32(pool + OFF_OUT, pool + OFF_EXP, w, h, mask, &m);
    printf("%s: pixels %ux%u: target %u %s fmt %u (depth plane): exact %u (%u differ), edge %u (%u differ), approx %u (%u beyond), undefined %u; %s\n", name, (unsigned)w, (unsigned)h, idx, t->name,
           (unsigned)t->fmt, m.n[0], m.bad[0], m.n[1], m.bad[1], m.n[2], m.bad[2], m.n[3], m.pass ? "PASS" : "FAIL");
    return m.pass ? 0 : 1;
}

/* agx_fbc_pixel_verdict_set + the flag test of rnd_tri_verdict2 */
static int verdict(const char *dir, const char *name)
{
    struct agx_exp2 x;
    size_t en, rn = 0;
    uint8_t *eb = load(dir, name, ".exp", &en), *rb;
    int ci, di;

    if (!eb || agx_exp2_open(&x, eb, en) != 0) { printf("%s: EXP-REFUSED\n", name); return 1; }
    if (!(x.flags & AGX_EXP2_H_PIXELS)) { printf("%s: NOT-FLAGGED (byte verdict)\n", name); return 0; }
    if (!pool) pool = calloc(1, AGX_FBC_POOL);
    rb = load(dir, name, ".rgba", &rn);
    if (!rb) rn = 0;
    free(rb);
    ci = agx_exp2_pick_colour(&x, rn);
    if (ci >= 0) return colour_verdict(dir, name, &x.t[ci], (unsigned)ci);
    di = agx_exp2_pick_depth(&x);
    if (di >= 0) return depth_verdict(dir, name, &x.t[di], (unsigned)di);
    printf("%s: REFUSED (no colour or depth32float target)\n", name);
    return 0;
}

int main(int argc, char **argv)
{
    int bad = 0;

    if (argc >= 3 && !strcmp(argv[1], "verdict")) {
        for (int i = 3; i < argc; i++) bad += verdict(argv[2], argv[i]);
        fprintf(stderr, "%d names, %d not PASS\n", argc - 3, bad);
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "view")) {
        unsigned mtl = (unsigned)atoi(argv[2]);
        uint32_t w = (uint32_t)atoi(argv[3]), h = (uint32_t)atoi(argv[4]);
        size_t n;
        uint8_t *raw = slurp(argv[5], &n), *out;
        int fmt = agx_fbc_fmt_from_mtl(mtl);
        if (fmt < 0) fmt = AGX_FBC_RGBA8;
        out = malloc((size_t)w * h * 4);
        if (!raw || agx_fbc_to_rgba8((unsigned)fmt, raw, n, w, h, out, (size_t)w * h * 4) != AGX_OK) { printf("REFUSED\n"); return 1; }
        for (size_t i = 0; i < (size_t)w * h * 4; i++) printf("%02x", out[i]);
        printf("\n");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "fmtmap")) {
        for (unsigned m = 0; m < 300; m++) {
            int f = agx_fbc_fmt_from_mtl(m);
            if (f >= 0) printf("%u %d %u\n", m, f, agx_fbc_bpp((unsigned)f));
        }
        return 0;
    }
    fprintf(stderr, "usage: see the header comment\n");
    return 2;
}
