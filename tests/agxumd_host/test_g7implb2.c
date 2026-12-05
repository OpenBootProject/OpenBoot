// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* G7IMPLB2 (G7IMPLB2.md): the fragment RW-texture window forms of the g7 captures (G7DECB section 2) behind AGX_GG_PSUAVF, built end to end through the generator on the no-attachment pass of
 * CAPIMPL3 / CAPIMPL5 (its pack: tools/agxpacks/make-view-pack.py ... noatt; SKIP without it): D5 window table, state words (the capture's), +0x838 / +0x648 / +0x645; and the typed-buffer SRV words
 * of g7_frag_texbuf.  Bit clear = the CAPIMPL5 block whatever the compile reports. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "agxumd_pipe.h"
#include "agxumd_rtc.h"
#include "agx_render_replay.h"
#include "agxumd_texdesc.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (uint8_t *)malloc(n ? (size_t)n : 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static int rd_zero(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }
static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t uw(const agx_g1_image *img, uint32_t off) { return ld32(img->user + off); }

/* PKG204 / PKG206: PSIMGSZ joined the default and is retired (the +0x648 word moved to byte +0x64c: +0x648 is 0, +0x64c carries the flag) */
#define NOATT_ON AGX_GG_DEFAULT
#define NOATT_OFF AGX_GG_DEFAULT


#define PSF_ON AGX_GG_DEFAULT
#define R_BINDP 19u        /* agxumd_gen1.c R_BIND */

static uint64_t ld64(const uint8_t *p) { return (uint64_t)ld32(p) | (uint64_t)ld32(p + 4) << 32; }

/* the pass of CAPIMPL5 with n RW textures in window form `form` (AGX3_PSF_*), psuav = agx3c ps_uav; 99 = pack not readable */
static int build_psf(uint64_t gg, uint32_t n, uint32_t form, uint32_t psuav, const agx_psimg *im, agx_g1_image *img, char *why, size_t wl)
{
    char path[1024];
    const char *d = getenv("AGXUMD_BATCH_DIR");
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    agx_pipe_in in;
    agx_pipe_out out;
    uint32_t k;
    int rc;
    const uint64_t saved = agx_gg_bits();

    snprintf(path, sizeof path, "%s/packs/s4_g4_psuav_noatt.pack", d && *d ? d : BATCH_DEFAULT);
    packb = slurp(path, &pl);
    if (!packb)
        packb = slurp("../../win/gpu/agxumd/m2/packs/s4_g4_psuav_noatt.pack", &pl);
    if (!packb)
        return 99;
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_load = 0;
    if (sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0) != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    memset(&in, 0, sizeof in);
    in.vs_record_size = in.fs_record_size = 320;
    in.vs_nouts = 4;
    in.props_valid = 1;
    in.vs_stack_bytes = 8;
    in.fs_psuav = psuav;
    in.fs_depth_out = !(psuav & 2u);
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    in.fs_xl = 1;
    in.fs_ps_img = n;
    in.fs_ps_imgf = form;
    if (agx_pipe_apply(&pp, &in, &out, why, wl) != 0) { agx_pp_close(&pp); sd_close(&fx); free(packb); return 96; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = 0;
    memset(&sc->rt[0], 0, sizeof sc->rt[0]);
    memset(&sc->depth, 0, sizeof sc->depth);
    sc->draws[0].has_viewport = 1;
    sc->draws[0].viewport.x = sc->draws[0].viewport.y = 0.0f;
    sc->draws[0].viewport.w = sc->draws[0].viewport.h = 64.0f;
    sc->draws[0].viewport.zmin = 0.0f;
    sc->draws[0].viewport.zmax = 1.0f;
    sc->ps_img_mask = (1u << n) - 1u;
    for (k = 0; k < n; k++)
        sc->ps_img[k] = im[k];
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero, img, why, wl);
    agx_gg_set(saved);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

static const uint8_t *d5of(const agx_g1_image *img) { return img->pool[R_BINDP].data; }
static uint32_t wd(const uint8_t *d5, uint32_t off, uint32_t i) { return ld32(d5 + off + 4 * i); }

/* g7_psuav_uavonly (C): a write-only program: U0 block, U2 write states, U4 samplers; RGBA32Uint 64x64 compressed (tag = base + 0x10000); +0x838 3, +0x648 1 */
TEST(g7implb2_write_only_window_is_the_captures)
{
    static const agx_psimg im[1] = { { 0, 3u, 64u, 64u, 0x10000080000ull, 0x10000090000ull } };
    static const uint32_t want[6] = { 0x3fe44e22u, 0x20001f80u, 0x00008000u, 0x80000010u, 0x00009000u, 0x00000010u };
    agx_g1_image img = {0};
    char why[400] = "";
    const uint8_t *d5;
    uint32_t i;
    int rc = build_psf(PSF_ON, 1, AGX3_PSF_WONLY | AGX3_PSF_PLAIN, 5, im, &img, why, sizeof why);

    if (rc == 99) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    d5 = rc ? NULL : d5of(&img);
    CHECK(d5 != NULL);
    if (!d5) {
        agx_g1_image_free(&img);
        return;
    }
    CHECK_EQ(ld64(d5 + 0xb80 + 8), img.pool[R_BINDP].va + 0xba0);            /* U2/8 = the write states */
    CHECK_EQ(ld64(d5 + 0xb80 + 16), img.pool[R_BINDP].va + 0xbc0);           /* U4/8 = the samplers */
    for (i = 0; i < 6; i++)
        CHECK_EQ(wd(d5, 0xba0, i), want[i]);
    CHECK_EQ(ld64(d5 + 0xbc0), 0x0000075b60000000ull);
    CHECK_EQ(uw(&img, 0x838), 3u);
    CHECK_EQ(uw(&img, 0x648), 0u);
    CHECK_EQ(uw(&img, 0x64c), 1u);
    agx_g1_image_free(&img);
}

/* g7_psuav_r32s_early (C): an early-test program with reads: U0 read states, U2 write states, U4 samplers (no DepthOut pair); R32Uint compressed (tag = base + 0x4000); +0x838 4, +0x648 1 */
TEST(g7implb2_early_window_has_no_depthout_pair)
{
    static const agx_psimg im[1] = { { 0, 42u, 64u, 64u, 0x10000100000ull, 0x10000104000ull } };
    static const uint32_t rd[6] = { 0xf9684862u, 0x2001f803u, 0x00010000u, 0x80000010u, 0x00010400u, 0x00000010u };
    static const uint32_t wr[6] = { 0x3f004862u, 0x20001f80u, 0x00010000u, 0x80000010u, 0x00010400u, 0x00000010u };
    agx_g1_image img = {0};
    char why[400] = "";
    const uint8_t *d5;
    uint32_t i;
    int rc = build_psf(PSF_ON, 1, AGX3_PSF_EARLY | AGX3_PSF_PLAIN, 3, im, &img, why, sizeof why);

    if (rc == 99) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    d5 = rc ? NULL : d5of(&img);
    CHECK(d5 != NULL);
    if (!d5) {
        agx_g1_image_free(&img);
        return;
    }
    CHECK_EQ(ld64(d5 + 0xb80), img.pool[R_BINDP].va + 0xba0);                /* U0/8 = read states */
    CHECK_EQ(ld64(d5 + 0xb80 + 8), img.pool[R_BINDP].va + 0xbc0);            /* U2/8 = write states */
    CHECK_EQ(ld64(d5 + 0xb80 + 16), img.pool[R_BINDP].va + 0xbe0);           /* U4/8 = samplers */
    for (i = 0; i < 6; i++) {
        CHECK_EQ(wd(d5, 0xba0, i), rd[i]);
        CHECK_EQ(wd(d5, 0xbc0, i), wr[i]);
    }
    CHECK_EQ(uw(&img, 0x838), 4u);
    CHECK_EQ(uw(&img, 0x648), 0u);
    CHECK_EQ(uw(&img, 0x64c), 1u);
    agx_g1_image_free(&img);
}

/* g7_psuav_cmpx (C): image atomics: U0 block, U2 the state table, U4 samplers; uncompressed states (no w1 b29 / w3 b31 / tag word); +0x838 3, +0x648 0, +0x645 0 */
TEST(g7implb2_atomic_form_is_uncompressed_with_a_table)
{
    static const agx_psimg im[1] = { { 0, 42u, 64u, 64u, 0x10000200000ull, 0 } };
    agx_g1_image img = {0};
    char why[400] = "";
    const uint8_t *d5;
    uint64_t va;
    uint32_t tab;
    int rc = build_psf(PSF_ON, 1, AGX3_PSF_ATOMIC | AGX3_PSF_WONLY, 1, im, &img, why, sizeof why);

    if (rc == 99) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    d5 = rc ? NULL : d5of(&img);
    CHECK(d5 != NULL);
    if (!d5) {
        agx_g1_image_free(&img);
        return;
    }
    va = ld64(d5 + 0xb80 + 8);
    tab = (uint32_t)(va - img.pool[R_BINDP].va);
    CHECK_EQ(tab, 0xc00u);
    CHECK_EQ(ld64(d5 + 0xb80 + 16), img.pool[R_BINDP].va + 0xba0);           /* U4/8 = samplers */
    CHECK_EQ(wd(d5, tab + 0x20, 0), 0xf9684862u);                            /* read state of texture 0: w1 b29 clear, w3 = base_hi only */
    CHECK_EQ(wd(d5, tab + 0x20, 1), 0x0001f803u);
    CHECK_EQ(wd(d5, tab + 0x20, 2), 0x00020000u);
    CHECK_EQ(wd(d5, tab + 0x20, 3), 0x00000010u);
    CHECK_EQ(wd(d5, tab + 0x200 + 0x20, 0), 0x3f004862u);                    /* write state at +0x200 */
    CHECK_EQ(wd(d5, tab + 0x200 + 0x20, 1), 0x00001f80u);
    CHECK_EQ(wd(d5, tab + 0x200 + 0x20, 3), 0x00000010u);
    CHECK_EQ(uw(&img, 0x838), 3u);
    CHECK_EQ(uw(&img, 0x648), 0u);
    CHECK_EQ(uw(&img, 0x644) >> 8 & 0xff, 0u);                               /* +0x645: an atomic-only program leaves it 0 */
    agx_g1_image_free(&img);
}

/* the table helper: entries and block end per form */
TEST(g7implb2_tab_and_end_per_form)
{
    uint64_t t[4];

    CHECK_EQ(agx_gen1_psimg_tab(t, 0x1000, 0xd1, 2, 0), 4u);
    CHECK_EQ(t[0], 0xd1u); CHECK_EQ(t[1], 0x1000u + 0xba0); CHECK_EQ(t[2], 0x1000u + 0xbe0); CHECK_EQ(t[3], 0x1000u + 0xc20);
    CHECK_EQ(agx_gen1_psimg_end(2, 0), 0xc80u);
    CHECK_EQ(agx_gen1_psimg_tab(t, 0x1000, 0xd1, 2, AGX3_PSF_EARLY), 3u);
    CHECK_EQ(t[0], 0x1000u + 0xba0); CHECK_EQ(t[1], 0x1000u + 0xbe0); CHECK_EQ(t[2], 0x1000u + 0xc20);
    CHECK_EQ(agx_gen1_psimg_tab(t, 0x1000, 0xd1, 2, AGX3_PSF_WONLY), 3u);
    CHECK_EQ(t[0], 0xd1u); CHECK_EQ(t[1], 0x1000u + 0xba0); CHECK_EQ(t[2], 0x1000u + 0xbe0);
    CHECK_EQ(agx_gen1_psimg_end(2, AGX3_PSF_WONLY), 0xba0u + 0x40u + 0x60u);
    CHECK_EQ(agx_gen1_psimg_tab(t, 0x1000, 0xd1, 1, AGX3_PSF_EARLY | AGX3_PSF_WONLY), 2u);
    CHECK_EQ(t[0], 0x1000u + 0xba0); CHECK_EQ(t[1], 0x1000u + 0xbc0);
    CHECK_EQ(agx_gen1_psimg_tab(t, 0x1000, 0xd1, 1, AGX3_PSF_ATOMIC | AGX3_PSF_WONLY), 3u);
    CHECK_EQ(t[0], 0xd1u); CHECK_EQ(t[1], 0x1000u + 0xc00); CHECK_EQ(t[2], 0x1000u + 0xba0);
}

/* g7_frag_texbuf (C): the typed-buffer SRV state of a pixel shader is type 0x02 with the width split; the window {states, length table, samplers} */
TEST(g7implb2_typed_buffer_state_and_window)
{
    static const uint32_t rgba8[4] = { 0xf6880a02u, 0x00000003u, 0x00001cd0u, 0x0003c010u };
    static const uint32_t r32u[4] = { 0xf9684842u, 0x00000003u, 0x00001ce0u, 0x0003c010u };
    static const agx_gen1_psbuf b[2] = { { 28u, 64u, 0x1000001cd00ull }, { 42u, 64u, 0x1000001ce00ull } };
    uint8_t s[32], d5[0x1000];
    uint32_t i;
    char why[200];

    CHECK_EQ(agx_texdesc_buffer_read(28u, 0x1000001cd00ull, 64u, s), 0);
    for (i = 0; i < 4; i++)
        CHECK_EQ(ld32(s + 4 * i), rgba8[i]);
    CHECK_EQ(ld32(s + 16) | ld32(s + 20), 0u);
    CHECK_EQ(agx_texdesc_buffer_read(42u, 0x1000001ce00ull, 64u, s), 0);
    for (i = 0; i < 4; i++)
        CHECK_EQ(ld32(s + 4 * i), r32u[i]);
    CHECK(agx_texdesc_buffer_read(42u, 0x1000001ce08ull, 64u, s) != 0);       /* base not 16-byte aligned */
    memset(d5, 0, sizeof d5);
    CHECK_EQ(agx_gen1_psbuf_d5(d5, sizeof d5, 0x10000250000ull, b, 2, why, sizeof why), 0);
    CHECK_EQ(ld64(d5 + 0xb80), 0x10000250000ull + 0xba0);                     /* U0/8 states */
    CHECK_EQ(ld64(d5 + 0xb80 + 16), 0x10000250000ull + 0xbe0);                /* U4/8 samplers */
    {
        const uint32_t len = (uint32_t)(ld64(d5 + 0xb80 + 8) - 0x10000250000ull);

        CHECK_EQ(len, 0xc20u);
        CHECK_EQ(ld64(d5 + len + 8), 64u);                                     /* the capture's +8 / +0x10 */
        CHECK_EQ(ld64(d5 + len + 16), 64u);
        CHECK_EQ(ld64(d5 + len), 0u);                                          /* entry 0: unknown, written 0 */
    }
    CHECK_EQ(ld32(d5 + 0xbc0 + 8), 0x00001ce0u);
    CHECK_EQ(ld64(d5 + 0xbe0), 0x0000075b60000000ull);
    CHECK_EQ(ld64(d5 + 0xc00), 0x0000071b680f0000ull);
    CHECK(agx_gen1_psbuf_d5(d5, 0x100, 0x1000, b, 2, why, sizeof why) != 0);
}

/* OITCHAIN part B (OITB-DECODE B1-UMD; oracle fs_result handle U8, fs_oit handle U14): the image-atomic window's handle word of RW texture k sits behind the last CBV / UAV buffer pair (the compiler's
 * AGX3_PSF_PAIRS: the pair index of the highest cell) behind the bit; without the bit (or without pairs) it stays right behind the table's pairs, U6.  The pixel record (32-word window) holds U4.. at +0x10. */
static int find_rec(const agx_g1_image *img, uint32_t samp_lo, uint32_t *rec)
{
    const agx_g1_pool *p = &img->pool[9];       /* R_ETAB */
    uint32_t o;

    if (!p->data)
        return 0;
    for (o = 0x10; o + 0x100 <= p->size; o += 4)
        if (ld32(p->data + o) == samp_lo && ld32(p->data + o + 4) == (uint32_t)(img->pool[R_BINDP].va >> 32)) {
            *rec = o - 0x10;
            return 1;
        }
    return 0;
}

TEST(oitb_atomic_handle_words_sit_behind_the_buffer_pairs)
{
    static const agx_psimg im[1] = { { 0, 42u, 64u, 64u, 0x10000200000ull, 0 } };
    static const struct { uint64_t gg; uint32_t pairs, u; } c[4] = {
        { AGX_GG_DEFAULT | AGX_GG_OITCHAIN, 6u, 14u },      /* fs_oit: CBV + three buffers */
        { AGX_GG_DEFAULT | AGX_GG_OITCHAIN, 3u, 8u },       /* fs_result: one buffer (pair 3) */
        { AGX_GG_DEFAULT | AGX_GG_OITCHAIN, 0u, 6u },       /* no buffer pairs: the old place */
        { AGX_GG_DEFAULT & ~AGX_GG_OITCHAIN, 6u, 6u },      /* bit clear: the pair bits are ignored */
    };
    for (uint32_t t = 0; t < 4; t++) {
        agx_g1_image img = {0};
        char why[400] = "";
        uint32_t rec = 0;
        int rc = build_psf(c[t].gg, 1, AGX3_PSF_ATOMIC | AGX3_PSF_WONLY | (c[t].pairs << AGX3_PSF_PAIRS_SHIFT), 1, im, &img, why, sizeof why);

        if (rc == 99) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
        if (rc != 0)
            printf("      build: %s\n", why);
        CHECK_EQ(rc, 0);
        if (rc)
            continue;
        CHECK_EQ(find_rec(&img, (uint32_t)(img.pool[R_BINDP].va + 0xba0), &rec), 1);      /* U4/8 = the samplers */
        if (rec) {
            const uint8_t *r = img.pool[9].data + rec + 0x10;      /* U4 .. */

            for (uint32_t w = 6; w < 20; w++)
                CHECK_EQ(ld32(r + 4 * (w - 4)), w == c[t].u ? 1u : 0u);      /* handle k + 1 = 1 (PsAtomH default) at exactly one word */
        }
        agx_g1_image_free(&img);
    }
}
