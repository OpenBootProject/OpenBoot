// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 12.9 (LinearRT): a LINEAR colour render target, the layout the DCP scans as it is.  The generator keeps the programs and the layout of the compressed target and changes only the
 * read / store states of the target (AGXMetalG17X: PBEStateEncoderGen10::StateFields and TextureGen4::tpuState: word 0 bits 4-5 = layout 0, the row pitch in 16-byte
 * units minus one at store-state bit 108 / texture-state bit 110, no compression marks, no tag plane).  Host checks of the size rule, the states, the pools that must stay as they are, a Load
 * pass, the refusals and a linear target sampled in place. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gen1.h"
#include "agxumd_progpack.h"
#include "scene_drive.h"
#include "agx3_desc_pack.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"
#define LOADPACK_DEFAULT "./scratch/agx-int2-build/batch/packs/s2_r6_both_own_load.pack"
enum { P_RT0 = 11, P_ATTACH = 15 };            /* agxumd_gen1.c role order: RT_COLOR0, ATTACH */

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
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static uint8_t *load_pack(const char *name, size_t *len)
{
    const char *v = getenv("AGXUMD_BATCH_DIR");
    char path[1024];

    snprintf(path, sizeof path, "%s/packs/%s.pack", v && *v ? v : BATCH_DEFAULT, name);
    return slurp(path, len);
}

static int rd_zero(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }

static uint64_t bits(const uint8_t *s, unsigned start, unsigned n)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)((s[(start + i) / 8] >> ((start + i) % 8)) & 1u) << i;
    return v;
}

/* one 32-byte read (texture) state or store (PBE) state of the target */
static void check_linear_state(const uint8_t *s, int store, uint64_t base, uint32_t pitch)
{
    CHECK_EQ(bits(s, 0, 6), (uint64_t)AGX_GEN1_TEX_TYPE_TEX2D_LINEAR);   /* dimension 2-D, layout 0 */
    CHECK_EQ(bits(s, 61, 1), 0u);                                       /* no compression mark in word 1 */
    CHECK_EQ(bits(s, 127, 1), 0u);                                      /* nor in word 3 */
    CHECK_EQ(bits(s, 64, 44) << 4, base);
    CHECK_EQ(bits(s, 128, 44), 0u);                                     /* no tag plane */
    CHECK_EQ(bits(s, store ? 108 : 110, 14), (uint64_t)(pitch / 16 - 1));
}

static void check_compressed_state(const uint8_t *s, uint64_t base)
{
    CHECK_EQ(bits(s, 0, 6), 0x22u);
    CHECK_EQ(bits(s, 61, 1), 1u);
    CHECK_EQ(bits(s, 127, 1), 1u);
    CHECK_EQ(bits(s, 64, 44) << 4, base);
    CHECK(bits(s, 128, 44) != 0);
}

static int open_scene(sd_fixture *fx, agx_progpack *pp, uint8_t **packb, const s3_scene_def *def, const char *packpath)
{
    agx_front_config fc;
    size_t pl = 0;
    char why[400];

    *packb = packpath ? slurp(packpath, &pl) : load_pack(def->name, &pl);
    if (!*packb)
        return 1;
    memset(&fc, 0, sizeof fc);
    if (sd_open(fx, def, &fc, AGX_GEN1_RT_VA, 0) != 0) {
        printf("      sd_open: %s\n", fx->why);
        free(*packb);
        return -1;
    }
    if (agx_pp_open(pp, *packb, pl, why, sizeof why) != 0) {
        printf("      pack: %s\n", why);
        sd_close(fx);
        free(*packb);
        return -1;
    }
    return 0;
}

static void make_linear(agx_scene *sc, uint32_t pitch)
{
    sc->rt[0].layout = AGX_LAYOUT_LINEAR;
    sc->rt[0].linrt = 1;
    sc->rt[0].pitch_bytes = pitch;
    sc->rt[0].size_bytes = (uint64_t)pitch * sc->rt[0].height;
}

TEST(linear_size_rule_pitch_and_allocation)
{
    const agx_gen1_rtfmt *bgra = agx_gen1_rt_format(AGX_DXGI_B8G8R8A8_UNORM), *r8 = agx_gen1_rt_format(AGX_DXGI_R8_UNORM), *f16 = agx_gen1_rt_format(AGX_DXGI_R16G16B16A16_FLOAT);
    agx_gen1_rtsize rs;
    uint32_t pitch = 0;
    uint64_t alloc = 0;

    CHECK(bgra && r8 && f16);
    /* the panel (DISPLAY.md 12.1): 3456x2234 BGRA8 at pitch 13824, 1885 pages of 16 KiB */
    CHECK_EQ(agx_gen1_linrt_size(bgra, 3456, 2234, &pitch, &alloc), 0);
    CHECK_EQ(pitch, 13824u);
    CHECK_EQ(agx_gen1_rt_size(bgra, 3456, 2234, &rs), 0);
    CHECK(alloc >= 30883840u && alloc >= rs.alloc && (alloc & 0x3fff) == 0);
    CHECK(alloc == (rs.alloc > 30883840u ? rs.alloc : 30883840u));
    /* rows wider than the tiled planes: a thin target takes the rows (64-aligned pitch) */
    CHECK_EQ(agx_gen1_linrt_size(bgra, 1, 1000, &pitch, &alloc), 0);
    CHECK_EQ(pitch, 64u);
    CHECK_EQ(agx_gen1_rt_size(bgra, 1, 1000, &rs), 0);
    CHECK(alloc >= 64u * 1000 && alloc >= rs.alloc);
    CHECK_EQ(agx_gen1_linrt_size(r8, 100, 10, &pitch, &alloc), 0);
    CHECK_EQ(pitch, 128u);
    CHECK_EQ(agx_gen1_linrt_size(f16, 1000, 10, &pitch, &alloc), 0);
    CHECK_EQ(pitch, 8000u);
    CHECK_EQ(agx_gen1_linrt_size(NULL, 64, 64, &pitch, &alloc), -1);
    CHECK_EQ(agx_gen1_linrt_size(bgra, 0, 64, &pitch, &alloc), -1);
    CHECK_EQ(agx_gen1_linrt_size(bgra, 16385, 64, &pitch, &alloc), -1);
    /* the widest pitch still fits the 14-bit field of the states: 16384 px x 16 B = 2^18 bytes = 2^14 units of 16 */
    CHECK_EQ(agx_gen1_linrt_size(agx_gen1_rt_format(AGX_DXGI_R32G32B32A32_FLOAT), 16384, 1, &pitch, &alloc), 0);
    CHECK_EQ(pitch / 16 - 1, 0x3fffu);
}

/* the s2 rung (64x64 RGBA8, Clear + Store): the linear target changes the read states of the D1 sets, the store state and the target pool's size; every other pool and the user block keep their bytes */
TEST(linear_target_changes_only_the_target_states)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_gen1_config cfg;
    agx_g1_image ref = {0}, lin = {0};
    agx_scene *sc;
    uint8_t *packb;
    char why[400];
    const uint32_t pitch = 256;
    int r = open_scene(&fx, &pp, &packb, &s3_scenes[0], NULL);

    if (r == 1) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    if (r)
        return;
    memset(&cfg, 0, sizeof cfg);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    CHECK_EQ(sc->rt[0].layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &ref, why, sizeof why), 0);
    make_linear(sc, pitch);
    why[0] = 0;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &lin, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    CHECK_EQ(memcmp(ref.user, lin.user, sizeof ref.user), 0);
    CHECK_EQ(ref.nseg, lin.nseg);
    for (unsigned i = 0; i < AGX_G1_NROLE; i++) {
        CHECK_EQ(ref.pool[i].present, lin.pool[i].present);
        CHECK_EQ(ref.pool[i].va, lin.pool[i].va);
        if (i == P_ATTACH || i == P_RT0 || !ref.pool[i].present)
            continue;
        CHECK_EQ(ref.pool[i].size, lin.pool[i].size);
        if (ref.pool[i].data && lin.pool[i].data && memcmp(ref.pool[i].data, lin.pool[i].data, ref.pool[i].size) != 0) {
            printf("      pool %u differs\n", i);
            CHECK(0);
        }
    }
    /* 64x64 x 4 B at pitch 256: 0x4000 bytes of rows against the compressed rule's 0x8000 (data + tag rounded): the larger, so the pools behind keep their VAs */
    CHECK_EQ(lin.pool[P_RT0].size, ref.pool[P_RT0].size);
    CHECK_EQ(lin.pool[P_RT0].size, 0x8000u);
    {
        const uint8_t *ra = ref.pool[P_ATTACH].data, *la = lin.pool[P_ATTACH].data;
        const uint64_t base = lin.pool[P_RT0].va;

        CHECK(ra && la);
        if (ra && la) {
            check_compressed_state(ra + 0x20, base);
            check_compressed_state(ra + 0x620, base);
            check_linear_state(la + 0x20, 0, base, pitch);      /* D1 set 0, texture 0 */
            check_linear_state(la + 0x320, 0, base, pitch);     /* D1 set 1 */
            check_linear_state(la + 0x620, 1, base, pitch);     /* the store set's write state */
            /* the rest of the states (format, swizzle, extent) and of the attachment pool are the compressed target's */
            CHECK_EQ(bits(la + 0x620, 6, 50), bits(ra + 0x620, 6, 50));
            CHECK_EQ(bits(la + 0x20, 6, 52), bits(ra + 0x20, 6, 52));
            for (unsigned o = 0; o < lin.pool[P_ATTACH].size; o++) {
                const int in_state = (o >= 0x20 && o < 0x40) || (o >= 0x320 && o < 0x340) || (o >= 0x620 && o < 0x640);

                if (!in_state && ra[o] != la[o]) {
                    printf("      attachment pool byte +0x%x differs outside the target states\n", o);
                    CHECK(0);
                    break;
                }
            }
        }
    }
    agx_g1_image_free(&ref);
    agx_g1_image_free(&lin);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

/* the panel's size and format: 3456x2234 BGRA8 at pitch 13824 builds, the target pool is the size rule's */
TEST(panel_sized_bgra8_linear_target_builds)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_gen1_config cfg;
    agx_g1_image lin = {0};       /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    agx_scene *sc;
    uint8_t *packb;
    char why[400];
    uint32_t pitch = 0;
    uint64_t alloc = 0;
    int r;

    sd_override.width = 3456; sd_override.height = 2234; sd_override.dxgi_format = AGX_DXGI_B8G8R8A8_UNORM;
    r = open_scene(&fx, &pp, &packb, &s3_scenes[0], NULL);
    sd_override.width = sd_override.height = sd_override.dxgi_format = 0;
    if (r == 1) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    if (r)
        return;
    CHECK_EQ(agx_gen1_linrt_size(agx_gen1_rt_format(AGX_DXGI_B8G8R8A8_UNORM), 3456, 2234, &pitch, &alloc), 0);
    memset(&cfg, 0, sizeof cfg);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    make_linear(sc, pitch);
    why[0] = 0;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &lin, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    CHECK_EQ((uint64_t)lin.pool[P_RT0].size, alloc);
    if (lin.pool[P_ATTACH].data) {
        check_linear_state(lin.pool[P_ATTACH].data + 0x620, 1, lin.pool[P_RT0].va, 13824);
        CHECK_EQ(bits(lin.pool[P_ATTACH].data + 0x620, 24, 15) + 1, 3456u);     /* width - 1 of the store state */
        CHECK_EQ(bits(lin.pool[P_ATTACH].data + 0x620, 39, 15) + 1, 2234u);
    }
    agx_g1_image_free(&lin);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

/* D3D11-PATH D.29 (107: DWM's 2048x8 targets): a compressed-class target with a side under 16 px is stored PLAIN twiddled, as Metal stores it (hardware fact: r2_clrsz_1x1, the 17x13 textures):
 * the read states of both D1 sets and the store state keep the twiddled type 0x22, the base and the extent and lose the compression marks and the tag plane (the FBC_UNCOMP form, hardware fact);
 * a 16x16 target stays compressed */
static void plain_case(uint32_t w, uint32_t h, uint32_t dxgi)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_gen1_config cfg;
    agx_g1_image img = {0};
    uint8_t *packb;
    char why[400];
    int r;

    sd_override.width = w; sd_override.height = h; sd_override.dxgi_format = dxgi;
    r = open_scene(&fx, &pp, &packb, &s3_scenes[0], NULL);
    sd_override.width = sd_override.height = sd_override.dxgi_format = 0;
    if (r == 1) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    if (r)
        return;
    memset(&cfg, 0, sizeof cfg);
    CHECK_EQ(fx.sc->rt[0].layout, AGX_LAYOUT_COMPRESSED);
    why[0] = 0;
    CHECK_EQ(agx_g1_build(&pp, fx.sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    if (img.pool[P_ATTACH].data) {
        const uint8_t *a = img.pool[P_ATTACH].data;
        const uint64_t base = img.pool[P_RT0].va;
        static const unsigned at[3] = { 0x20, 0x320, 0x620 };

        for (unsigned i = 0; i < 3; i++) {
            if (agx_gen1_rt_compressed(w, h)) {
                check_compressed_state(a + at[i], base);
                continue;
            }
            CHECK_EQ(bits(a + at[i], 0, 6), 0x22u);          /* twiddled 2-D */
            CHECK_EQ(bits(a + at[i], 61, 1), 0u);
            CHECK_EQ(bits(a + at[i], 127, 1), 0u);
            CHECK_EQ(bits(a + at[i], 64, 44) << 4, base);
            CHECK_EQ(bits(a + at[i], 128, 44), 0u);            /* no tag plane */
        }
        CHECK_EQ(bits(a + 0x620, 24, 15) + 1, w);
        CHECK_EQ(bits(a + 0x620, 39, 15) + 1, h);
    }
    agx_g1_image_free(&img);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

TEST(a_target_with_a_side_under_16_is_stored_plain_twiddled)
{
    CHECK(!agx_gen1_rt_compressed(2048, 8) && !agx_gen1_rt_compressed(8, 8) && !agx_gen1_rt_compressed(64, 4) && !agx_gen1_rt_compressed(15, 4096));
    CHECK(agx_gen1_rt_compressed(16, 16) && agx_gen1_rt_compressed(48, 48));
    plain_case(2048, 8, AGX_DXGI_B8G8R8A8_UNORM);
    plain_case(64, 4, AGX_DXGI_B8G8R8A8_UNORM);
    plain_case(8, 8, AGX_DXGI_R8G8B8A8_UNORM);
    plain_case(1, 1, AGX_DXGI_R8G8B8A8_UNORM);
    plain_case(16, 16, AGX_DXGI_R8G8B8A8_UNORM);
}

/* loadAction = Load: the background program's argument block (compact set A) reads the linear target, the specialised end-of-tile program's store set writes it */
TEST(load_pass_on_a_linear_target_reads_and_stores_linear)
{
    s3_scene_def def = s3_scenes[0];
    const char *lp = getenv("AGXUMD_LOADPACK");
    sd_fixture fx;
    agx_progpack pp;
    agx_gen1_config cfg;
    agx_g1_image ref = {0}, lin = {0};
    agx_scene *sc;
    uint8_t *packb;
    char why[400];
    int r, nlin = 0, ncomp = 0;

    def.name = "s2_r6_both_own_load";
    def.vsn = "vs_s2_r6_both_own_load";
    def.psn = "fs_s2_r6_both_own_load";
    sd_load = 1;
    r = open_scene(&fx, &pp, &packb, &def, lp && *lp ? lp : LOADPACK_DEFAULT);
    sd_load = 0;
    if (r == 1) {
        agx_skip("Load pack not readable (AGXUMD_LOADPACK)");
        return;
    }
    CHECK_EQ(r, 0);
    if (r)
        return;
    memset(&cfg, 0, sizeof cfg);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    CHECK_EQ(sc->rt[0].load_action, AGX_SCENE_LOAD);
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &ref, why, sizeof why), 0);
    make_linear(sc, 256);
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &lin, why, sizeof why), 0);
    CHECK_EQ(memcmp(ref.user, lin.user, sizeof ref.user), 0);      /* the Load pass flags keep the compressed Load form (LinearRtLoadFlags 0) */
    /* every 32-byte state of the attachment pool that names the target: compressed in the reference, linear in the linear build, at the same offsets */
    for (unsigned o = 0; ref.pool[P_ATTACH].data && lin.pool[P_ATTACH].data && o + 32 <= ref.pool[P_ATTACH].size; o += 0x10) {
        const uint8_t *a = ref.pool[P_ATTACH].data + o, *b = lin.pool[P_ATTACH].data + o;

        if (bits(a, 0, 6) == 0x22 && bits(a, 64, 44) << 4 == ref.pool[P_RT0].va && bits(a, 61, 1)) {
            ncomp++;
            check_linear_state(b, bits(a, 24, 15) == 63 && bits(a, 39, 15) == 63, lin.pool[P_RT0].va, 256);   /* a store state has the extent at bit 24, a read state at bit 28 */
            nlin += bits(b, 0, 6) == AGX_GEN1_TEX_TYPE_TEX2D_LINEAR;
        }
    }
    printf("      Load pass: %d target state(s), %d linear\n", ncomp, nlin);
    CHECK(ncomp >= 2);
    CHECK_EQ(nlin, ncomp);
    agx_g1_image_free(&ref);
    agx_g1_image_free(&lin);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

TEST(linear_targets_outside_the_rule_are_refused_with_the_reason)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_gen1_config cfg;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    agx_scene *sc;
    uint8_t *packb;
    char why[400];
    int r = open_scene(&fx, &pp, &packb, &s3_scenes[0], NULL);

    if (r == 1) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(r, 0);
    if (r)
        return;
    memset(&cfg, 0, sizeof cfg);
    sc = (agx_scene *)malloc(sizeof *sc);
    /* a LINEAR target the DDI did not make on purpose (no linrt): the old refusal */
    *sc = *fx.sc;
    make_linear(sc, 256);
    sc->rt[0].linrt = 0;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), -1);
    CHECK(strstr(why, "not compressed") != NULL);
    /* a pitch that is not 64-aligned, or below one row */
    *sc = *fx.sc;
    make_linear(sc, 272);
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), -1);
    CHECK(strstr(why, "64-aligned") != NULL);
    *sc = *fx.sc;
    make_linear(sc, 192);
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), -1);
    CHECK(strstr(why, "pitch") != NULL);
    /* rows larger than the allocation */
    *sc = *fx.sc;
    make_linear(sc, 256);
    sc->rt[0].size_bytes = 256 * 63;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), -1);
    /* with a depth target */
    *sc = *fx.sc;
    make_linear(sc, 256);
    sc->depth.present = 1;
    sc->depth.dxgi_format = AGX_DXGI_D32_FLOAT;
    sc->depth.width = sc->rt[0].width; sc->depth.height = sc->rt[0].height;
    sc->depth.depth_load = AGX_SCENE_CLEAR;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), -1);
    CHECK(strstr(why, "depth") != NULL);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

/* a linear render target sampled by a later pass (DWM compose of an offscreen surface): in place, the linear texture state, nothing copied */
TEST(a_linear_rendered_target_is_sampled_in_place_with_the_linear_state)
{
    agx_scene_texture t;
    agx_gen1_tex_image out;
    char why[300];

    memset(&t, 0, sizeof t);
    t.gpu_va = 0x10000100000ull;
    t.width = 300; t.height = 200; t.pitch_bytes = 1216; t.size_bytes = 1216u * 200;
    t.dxgi_format = AGX_DXGI_B8G8R8A8_UNORM;
    t.layout = AGX_LAYOUT_LINEAR;
    t.linrt = 1;
    t.mip_levels = 1;
    why[0] = 0;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero, 0x20000, &out, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    CHECK(out.mem == NULL);
    CHECK_EQ(out.bytes, 0u);
    check_linear_state(out.state, 0, t.gpu_va, 1216);
    CHECK_EQ(bits(out.state, 28, 15) + 1, 300u);
    CHECK_EQ(bits(out.state, 43, 15) + 1, 200u);
    /* the same texture as a compressed rendered target keeps the compressed state */
    t.layout = AGX_LAYOUT_COMPRESSED;
    t.linrt = 0;
    t.pitch_bytes = 1200;
    t.size_bytes = 0;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero, 0x20000, &out, why, sizeof why), 0);
    CHECK_EQ(bits(out.state, 0, 6), 0x22u);
    CHECK_EQ(bits(out.state, 61, 1), 1u);
    /* a pitch that is not 16-aligned is refused */
    t.layout = AGX_LAYOUT_LINEAR;
    t.linrt = 1;
    t.pitch_bytes = 1208;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero, 0x20000, &out, why, sizeof why), -1);
}

/* LINFIX.md (agx-int-113 dwmh_panel_compose_l: every sampled texel of a 3456x2234 linear source read as zero): CreateShaderResourceView's full-view test of a LinearRT target is its own rule,
 * not the constants-pool size rule (which made the panel-sized source a NULL view), and the texture state the generator builds for it at panel and other display sizes */
TEST(large_linear_render_targets_are_sampled_in_place_not_null_views)
{
    static const struct { uint32_t w, h; } sz[] = { { 3456, 2234 }, { 1920, 1080 }, { 2560, 1600 }, { 1727, 1117 }, { 5120, 2880 }, { 16384, 64 }, { 300, 200 }, { 64, 64 } };
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(AGX_DXGI_B8G8R8A8_UNORM);

    for (size_t i = 0; i < sizeof sz / sizeof sz[0]; i++) {
        uint32_t pitch = 0;
        uint64_t alloc = 0;
        agx_scene_texture t;
        agx_gen1_tex_image out;
        char why[300];

        CHECK_EQ(agx_gen1_linrt_size(rf, sz[i].w, sz[i].h, &pitch, &alloc), 0);
        CHECK_EQ(pitch, (sz[i].w * 4u + 63u) & ~63u);
        /* the DDI's test (the resource as CreateHeapAndResource makes it: size_bytes = pitch x h) */
        CHECK(agx_gen1_srv_full_view_buildable(AGX_DXGI_B8G8R8A8_UNORM, sz[i].w, sz[i].h, 1, 1, pitch, (uint64_t)pitch * sz[i].h, 1));
        CHECK(agx_gen1_linrt_source_refusal(AGX_DXGI_B8G8R8A8_UNORM, sz[i].w, sz[i].h, 1, 1, pitch, (uint64_t)pitch * sz[i].h) == NULL);
        /* the state the generator builds for it: linear, in place at the resource's VA, width / height / stride fields */
        memset(&t, 0, sizeof t);
        t.gpu_va = 0x10009000000ull;
        t.width = sz[i].w; t.height = sz[i].h; t.pitch_bytes = pitch; t.size_bytes = (uint64_t)pitch * sz[i].h;
        t.dxgi_format = AGX_DXGI_B8G8R8A8_UNORM;
        t.layout = AGX_LAYOUT_LINEAR;
        t.linrt = 1;
        t.mip_levels = 1;
        why[0] = 0;
        CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero, 0x20000, &out, why, sizeof why), 0);
        if (why[0])
            printf("      %ux%u: %s\n", sz[i].w, sz[i].h, why);
        CHECK(out.mem == NULL);
        check_linear_state(out.state, 0, t.gpu_va, pitch);
        CHECK_EQ(bits(out.state, 28, 15) + 1, (uint64_t)sz[i].w);
        CHECK_EQ(bits(out.state, 43, 15) + 1, (uint64_t)sz[i].h);
    }
    /* the panel: stride field 863 (13824 / 16 - 1), Mesa's Texture.Stride = (stride_B - 16) >> 4 at bit 110 */
    {
        agx_scene_texture t;
        agx_gen1_tex_image out;
        char why[300];

        memset(&t, 0, sizeof t);
        t.gpu_va = 0x10009000000ull; t.width = 3456; t.height = 2234; t.pitch_bytes = 13824; t.size_bytes = 13824ull * 2234;
        t.dxgi_format = AGX_DXGI_B8G8R8A8_UNORM; t.layout = AGX_LAYOUT_LINEAR; t.linrt = 1; t.mip_levels = 1;
        CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero, 0x20000, &out, why, sizeof why), 0);
        CHECK_EQ(bits(out.state, 110, 14), 863u);
    }
    /* still refused: a pitch not 16-aligned, below one row, rows beyond the allocation, a pitch beyond the 14-bit field, several levels */
    CHECK(!agx_gen1_srv_full_view_buildable(AGX_DXGI_B8G8R8A8_UNORM, 3456, 2234, 1, 1, 13832, 13832ull * 2234, 1));
    CHECK(!agx_gen1_srv_full_view_buildable(AGX_DXGI_B8G8R8A8_UNORM, 3456, 2234, 1, 1, 13808, 13808ull * 2234, 1));
    CHECK(!agx_gen1_srv_full_view_buildable(AGX_DXGI_B8G8R8A8_UNORM, 3456, 2234, 1, 1, 13824, 13824ull * 2233, 1));
    CHECK(!agx_gen1_srv_full_view_buildable(AGX_DXGI_B8G8R8A8_UNORM, 16384, 4, 1, 1, 0x40010, 0, 1));
    CHECK(!agx_gen1_srv_full_view_buildable(AGX_DXGI_B8G8R8A8_UNORM, 3456, 2234, 2, 1, 13824, 0, 1));
    /* a non-LinearRT linear texture keeps the old rules (pool, then the linear in-place form) */
    CHECK(agx_gen1_srv_full_view_buildable(AGX_DXGI_B8G8R8A8_UNORM, 64, 64, 1, 1, 256, 256u * 64, 0));
    CHECK(agx_gen1_srv_full_view_buildable(AGX_DXGI_B8G8R8A8_UNORM, 3456, 2234, 1, 1, 13824, 13824ull * 2234, 0));
}


/* F6FIX.md Q1: agx-int-118 fence 6 (pass 3 of dwm's first list) faulted at 0x24000000000 / 0x29000000000 / 0x37000000000 (UL1C4 / UL1C9 / UL1C7, Page Invalid read, level 2).  Those VAs are what
 * the base field of a texture state gives when word 2 is 0 and the low 12 bits of word 3 are 0x24 / 0x29 / 0x37 (base = (w3[11:0] << 36 | w2 << 4)): bits 36..47 of a texture VA are a field of
 * their own.  The state the UMD builds for the pass's t0 (fence 5's 448x320 BGRA8 compressed target at 0x1000eae0000, pitch 1792) has word 2 0x00eae000 / word 3 low 0x010: base 0x1000eae0000,
 * tag plane 0x1000eb6c000 inside its 0x90000-byte allocation.  So the word the hardware decoded was not the one the UMD wrote. */
TEST(the_118_fault_vas_decode_as_texture_state_base_fields_that_the_umd_did_not_write)
{
    static const uint32_t k[3] = { 0x24, 0x29, 0x37 };
    struct agx3_tex_state_read r;
    agx_scene_texture t;
    agx_gen1_tex_image out;
    uint32_t w[8];
    char why[300];

    for (unsigned i = 0; i < 3; i++) {
        memset(w, 0, sizeof w);
        w[0] = 0xf60a0a22u;                      /* type 0x22 (2-D), as the UMD's word 0 */
        w[3] = k[i];
        agx3_tex_state_read_unpack(&r, w);
        CHECK_EQ(r.base, (uint64_t)k[i] << 36);
    }
    memset(&t, 0, sizeof t);
    t.gpu_va = 0x1000eae0000ull; t.width = 448; t.height = 320; t.pitch_bytes = 1792; t.size_bytes = 0x90000;
    t.dxgi_format = AGX_DXGI_B8G8R8A8_UNORM; t.layout = AGX_LAYOUT_COMPRESSED; t.mip_levels = 1;
    why[0] = 0;
    CHECK_EQ(agx_gen1_tex_build(&t, NULL, rd_zero, 0x20000, &out, why, sizeof why), 0);
    CHECK(out.mem == NULL);                     /* sampled in place */
    memcpy(w, out.state, sizeof w);
    agx3_tex_state_read_unpack(&r, w);
    CHECK_EQ(r.base, t.gpu_va);
    CHECK_EQ(w[2], 0x00eae000u);
    CHECK_EQ(w[3] & 0xfffu, 0x010u);
    CHECK(r.tag > t.gpu_va && r.tag < t.gpu_va + 0x90000);
    CHECK_EQ(r.width_m1 + 1, 448u);
    CHECK_EQ(r.height_m1 + 1, 320u);
}
