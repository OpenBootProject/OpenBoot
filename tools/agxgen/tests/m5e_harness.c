// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host harness for tools/agxgen/tests/test_m5e.py: the monitor's own pure functions (agx_exp2_open, agx_fbc_layout / decode / to_rgba8, agx_rgba_open, agx_msk_open,
 * agx_fbv_compare_mask) called in the order of agx_fbc_pixel_verdict (openboot/src/agx_fbc_cmd.c:121-170) and rnd_tri_verdict2 (agx_fwboot.c:3832-3839).
 * usage: harness <dir> <name> [<name> ...]   per name: <dir>/<name>.exp, .rgba, .mask; the replayed target 0 is the .exp's own post-pass image of target 0.
 * One pool, kept across the names (s->fbc.buf is allocated once: agx_fbc_cmd.c:35-46). Prints one line per name. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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
int agx_rplfile_size(const char *p, uint64_t *s) { (void)p; (void)s; return -1; }
int agx_rplfile_read(const char *p, uint64_t o, void *d, uint32_t n) { (void)p; (void)o; (void)d; (void)n; return -1; }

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

static int verdict(const char *dir, const char *name)
{
    char p[512];
    size_t en, rn, mn;
    uint8_t *eb, *rb, *mb;
    struct agx_exp2 x;
    struct agx_fbc_surf sf = {0};
    struct agx_fbc_stats st;
    struct agx_rgba ex;
    struct agx_fbv_mres m;
    const uint8_t *mask = NULL, *rt;
    uint32_t w, h, rt_bytes;
    agx_status rc;

    snprintf(p, sizeof p, "%s/%s.exp", dir, name);
    eb = slurp(p, &en);
    if (!eb || agx_exp2_open(&x, eb, en) != 0) { printf("%s: EXP-REFUSED\n", name); return 1; }
    printf("%s: flags %u n %u t0 %s %ux%u fmt %u len 0x%x\n", name, (unsigned)x.flags, x.n, x.t[0].name, (unsigned)x.t[0].w, (unsigned)x.t[0].h, (unsigned)x.t[0].fmt, (unsigned)x.t[0].len);
    if (!(x.flags & AGX_EXP2_H_PIXELS)) { printf("%s: NOT-FLAGGED (byte verdict)\n", name); return 0; }
    w = x.t[0].w; h = x.t[0].h; rt = x.t[0].post; rt_bytes = x.t[0].len;
    if (w < 1 || h < 1 || w > FBC_MAXDIM || h > FBC_MAXDIM || w * h > FBC_MAXPIX) { printf("%s: FAIL beyond decoder\n", name); return 1; }
    if (!pool) pool = calloc(1, AGX_FBC_POOL);
    snprintf(p, sizeof p, "%s/%s.rgba", dir, name);
    rb = slurp(p, &rn);
    if (!rb || rn < AGX_RGBA_HDR || rn > EXP_MAX) { printf("%s: FAIL rgba missing or out of range\n", name); return 1; }
    if (rn != AGX_RGBA_HDR + (uint64_t)w * h * 4) { printf("%s: FAIL rgba size %zu does not match the target\n", name, rn); return 1; }
    memcpy(pool + OFF_EXP, rb, rn);
    if (agx_rgba_open(&ex, pool + OFF_EXP, rn) != AGX_OK || ex.w > FBC_MAXDIM || ex.h > FBC_MAXDIM || ex.w * ex.h > FBC_MAXPIX) { printf("%s: FAIL rgba invalid\n", name); return 1; }
    if (ex.w != w || ex.h != h) { printf("%s: FAIL rgba w/h\n", name); return 1; }
    snprintf(p, sizeof p, "%s/%s.mask", dir, name);
    mb = slurp(p, &mn);
    if (mb && mn >= AGX_MSK_HDR && mn <= MASK_MAX) {
        memcpy(pool + OFF_MASK, mb, mn);
        if (agx_msk_open(pool + OFF_MASK, mn, w, h) != AGX_OK) { printf("%s: FAIL mask invalid\n", name); return 1; }
        mask = pool + OFF_MASK + AGX_MSK_HDR;
    }
    rc = agx_fbc_layout(&sf, w, h, AGX_FBC_RGBA8, 1, 1);
    if (rc != AGX_OK || (uint64_t)w * h * sf.bpp > OUT_MAX || (uint64_t)sf.data_bytes + sf.tag_bytes > rt_bytes) { printf("%s: FAIL does not fit\n", name); return 1; }
    rc = agx_fbc_decode(&sf, rt, sf.data_bytes, rt + sf.data_bytes, sf.tag_bytes, pool + OFF_OUT, OUT_MAX, &st);
    if (rc == AGX_OK) rc = agx_fbc_to_rgba8(AGX_FBC_RGBA8, pool + OFF_OUT, (size_t)w * h * sf.bpp, w, h, pool + OFF_RGBA, (size_t)w * h * 4);
    if (rc != AGX_OK) { printf("%s: FAIL decode refused %d\n", name, (int)rc); return 1; }
    agx_fbv_compare_mask(pool + OFF_RGBA, w, h, &ex, mask, &m);
    printf("%s: pixels %ux%u: exact %u (%u differ), edge %u (%u differ), approx %u (%u beyond), undefined %u; %s; subtiles unknown %u\n", name, (unsigned)w, (unsigned)h, m.n[0], m.bad[0], m.n[1], m.bad[1], m.n[2],
           m.bad[2], m.n[3], m.pass ? "PASS" : "FAIL", st.unknown);
    return m.pass ? 0 : 1;
}

int main(int argc, char **argv)
{
    int bad = 0;
    clock_t t0 = clock();
    for (int i = 2; i < argc; i++) bad += verdict(argv[1], argv[i]);
    fprintf(stderr, "%d names, %d not PASS, %.3f s cpu\n", argc - 2, bad, (double)(clock() - t0) / CLOCKS_PER_SEC);
    return 0;
}
