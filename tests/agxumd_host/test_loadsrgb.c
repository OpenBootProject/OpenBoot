// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SPRITEFIX (AGX_GG_LOADSRGB): the Load pass over an sRGB colour target carries the sRGB variant of the colour pack in its background code (hardware: p214w1, directxtk
 * tk_spritefonttest_img, the second pass of an ALPHASPLIT split loaded the sampled linear texel and stored it unencoded: (100,149,237) came back as (33,77,216)).
 * The pass is built from the Load pack with the bit clear (the rgba8 bytes, as before) and set (the two flag words of the packflt pair changed, nothing else in the pools). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_progpack.h"
#include "scene_drive.h"
#include "agxumd_vendor_data.h"

#if AGXUMD_VENDOR_DATA /* held-back vendor data: the Load pack and its colour packs are not in the public tree */

#define LOADPACK_DEFAULT "./scratch/agx-int2-build/batch/packs/s2_r6_both_own_load.pack"

static const uint8_t pk_rgba8[24] = { 0 };
static const uint8_t pk_srgb[24] = { 0 };

static int rd_zero(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }

static int count(const agx_g1_image *im, const uint8_t *pat)
{
    int n = 0;

    for (unsigned k = 0; k < AGX_G1_NROLE; k++)
        for (size_t o = 0; im->pool[k].data && o + 24 <= im->pool[k].size; o++)
            n += memcmp(im->pool[k].data + o, pat, 24) == 0;
    return n;
}

/* builds the Load scene with the target format `dxgi`, bits `gg`; returns the g1 build result and the counts of the two colour packs */
static int build_load(uint32_t dxgi, uint64_t gg, int *n_rgba8, int *n_srgb, int *refused)
{
    s3_scene_def def = s3_scenes[0];
    const char *lp = getenv("AGXUMD_LOADPACK");
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_gen1_config cfg;
    agx_g1_image im = {0};
    agx_scene *sc;
    FILE *f;
    uint8_t *packb;
    char why[400];
    long n;
    const uint64_t saved = agx_gg_bits();
    int rc;

    def.name = "s2_r6_both_own_load";
    def.vsn = "vs_s2_r6_both_own_load";
    def.psn = "fs_s2_r6_both_own_load";
    f = fopen(lp && *lp ? lp : LOADPACK_DEFAULT, "rb");
    if (!f)
        return 1;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    packb = malloc((size_t)n);
    if (!packb || fread(packb, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(packb); return 1; }
    fclose(f);
    memset(&fc, 0, sizeof fc);
    sd_load = 1;
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    sd_load = 0;
    CHECK_EQ(rc, 0);
    CHECK_EQ(agx_pp_open(&pp, packb, (size_t)n, why, sizeof why), 0);
    memset(&cfg, 0, sizeof cfg);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->rt[0].dxgi_format = dxgi;
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &im, why, sizeof why);
    agx_gg_set(saved);
    *refused = rc != 0;
    if (rc != 0)
        printf("      build refused: %s\n", why);
    *n_rgba8 = count(&im, pk_rgba8);
    *n_srgb = count(&im, pk_srgb);
    agx_g1_image_free(&im);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return 0;
}

TEST(a_load_pass_over_an_srgb_target_gets_the_srgb_colour_pack_only_with_the_bit)
{
    int r8, sr, rf, rc = build_load(AGX_DXGI_B8G8R8A8_UNORM_SRGB, 0, &r8, &sr, &rf);

    if (rc) { agx_skip("Load pack not readable (AGXUMD_LOADPACK)"); return; }
    CHECK_EQ(rf, 0);
    CHECK(r8 >= 1);                         /* bit clear: the rgba8 donor bytes, unchanged */
    CHECK_EQ(sr, 0);
    for (int k = 0; k < 2; k++) {
        const uint32_t fmt = k ? AGX_DXGI_R8G8B8A8_UNORM_SRGB : AGX_DXGI_B8G8R8A8_UNORM_SRGB;
        int a, b, c;

        CHECK_EQ(build_load(fmt, AGX_GG_LOADSRGB, &a, &b, &c), 0);
        CHECK_EQ(c, 0);
        CHECK_EQ(a, 0);                     /* bit set: both colour packs of the pair are the sRGB form */
        CHECK(b >= 1);
    }
}

TEST(the_bit_does_not_touch_a_load_pass_over_a_unorm_target)
{
    int r8, sr, rf, a, b, c, rc = build_load(AGX_DXGI_B8G8R8A8_UNORM, 0, &r8, &sr, &rf);

    if (rc) { agx_skip("Load pack not readable (AGXUMD_LOADPACK)"); return; }
    CHECK_EQ(build_load(AGX_DXGI_B8G8R8A8_UNORM, AGX_GG_LOADSRGB, &a, &b, &c), 0);
    CHECK_EQ(a, r8);
    CHECK_EQ(b, sr);
    CHECK_EQ(c, rf);
}
#else
typedef int agxumd_loadsrgb_held_back;
#endif
