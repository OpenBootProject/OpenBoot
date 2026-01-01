// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* RED.md: the lost red channel on the DM3 desktop.  The copy pass (blit_plan, agxumd_front.c) samples a STAGING BGRA8 source through the generator's texture path.  This test builds the
 * source texture state of every size class with agx_gen1_tex_build (build_texture_one + tex_state_at, the state the pass emits for t0 through the same format row) and compares it with the
 * reference encoder agx_texdesc_read (Apple's TextureFormatTable, agxumd_fmt_hw): format code and the four read-swizzle fields (word 0 bits 6..27) must be equal, and the pool bytes must hold the
 * source texels at their Morton positions.  Independent Morton: tiles of tw x th row-major, x in the even bits and y in the odd bits inside a tile. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_fmt.h"
#include "agxumd_fmt_hw.h"
#include "agxumd_layout.h"
#include "agxumd_texdesc.h"
#include "gen/agx3_rules_gen.h"

#define SRC_VA 0x10000200000ull
#define STATE_VA 0x20000u

static uint32_t word(const uint8_t *b, unsigned i) { return (uint32_t)b[4 * i] | (uint32_t)b[4 * i + 1] << 8 | (uint32_t)b[4 * i + 2] << 16 | (uint32_t)b[4 * i + 3] << 24; }

typedef struct { const uint8_t *mem; uint64_t va, size; } memsrc;

static int rd_mem(void *u, uint64_t va, size_t len, void *out)
{
    const memsrc *m = (const memsrc *)u;

    if (va < m->va || va + len > m->va + m->size)
        return -1;
    memcpy(out, m->mem + (va - m->va), len);
    return 0;
}

static uint32_t npot(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }

/* independent Morton offset of texel (x, y) in a w x h x 4-byte level of the compressed-texture layout (one level) */
static uint32_t morton_off(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t tw = 64, th = 64, awidth, tiles_row, m = 0;

    if (w >= tw && h >= th) {
        awidth = (w + tw - 1) / tw * tw;
    } else {
        uint32_t pw = npot(w), ph = npot(h);

        tw = th = pw < ph ? pw : ph;
        awidth = pw;
    }
    tiles_row = awidth / tw;
    for (uint32_t b = 0; b < 16; b++) {
        m |= (((x % tw) >> b) & 1u) << (2 * b);
        m |= (((y % th) >> b) & 1u) << (2 * b + 1);
    }
    return (((y / th) * tiles_row + (x / tw)) * tw * th + m) * 4u;
}

static void fill(uint8_t *mem, uint32_t w, uint32_t h, uint32_t pitch)
{
    memset(mem, 0xee, (size_t)pitch * h);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *p = mem + (size_t)y * pitch + 4 * x;

            p[0] = (uint8_t)(0x10 + x);   /* B */
            p[1] = (uint8_t)(0x20 + y);   /* G */
            p[2] = 0x80;                  /* R (never 0) */
            p[3] = 0xff;                  /* A */
        }
}

/* the reference state of the same view at the same base */
static int ref_state(uint32_t dxgi, uint32_t w, uint32_t h, uint64_t base, uint64_t tag, uint8_t out[32])
{
    const agx_fmt *f = agx_fmt_get(dxgi);
    agx_layout_in in;
    agx_layout L;
    agx_texview v;

    memset(&in, 0, sizeof in);
    in.dim = AGX_D11_DIM_TEX2D; in.w = w; in.h = h; in.depth = 1; in.mips = 1; in.samples = 1; in.fmt = f; in.tiling = AGX_TILING_GPU;
    if (!f || agx_layout_make(&in, &L) != 0)
        return -1;
    memset(&v, 0, sizeof v);
    v.fmt = f; v.dim = AGX_D11_DIM_TEX2D; v.samples = 1; v.res_w = w; v.res_h = h; v.res_d = 1; v.levels = 1; v.layers = 1; v.srgb = -1;
    return agx_texdesc_read(&L, base, tag, &v, out);
}

/* word 0 bits 6..27: format code (hi 6..7, lo 8..15) and the four 3-bit read swizzles (16..27) */
#define FMTSWZ_MASK 0x0fffffc0u

static int fmtswz_equal(const uint8_t *a, const uint8_t *b, uint32_t dxgi, const char *what, uint32_t w, uint32_t h)
{
    const uint32_t wa = word(a, 0) & FMTSWZ_MASK, wb = word(b, 0) & FMTSWZ_MASK;

    if (wa != wb)
        printf("      WRONG %s dxgi %u %ux%u: emitted code 0x%03x swz %o %o %o %o, reference code 0x%03x swz %o %o %o %o\n", what, dxgi, w, h,
               (wa >> 6 & 3) << 8 | (wa >> 8 & 0xff), wa >> 16 & 7, wa >> 19 & 7, wa >> 22 & 7, wa >> 25 & 7, (wb >> 6 & 3) << 8 | (wb >> 8 & 0xff), wb >> 16 & 7, wb >> 19 & 7, wb >> 22 & 7, wb >> 25 & 7);
    return wa == wb;
}

typedef struct { uint32_t w, h, pitch; } shape;

/* one source: returns 0 = built and right, 1 = refused (no state emitted: the CPU copy is recorded instead), -1 = a wrong state or wrong pool bytes */
static int run_one(uint32_t dxgi, const shape *s, int quiet, const char **path)
{
    agx_scene_texture t;
    agx_gen1_tex_image out;
    char why[400] = "";
    uint8_t *mem = (uint8_t *)malloc((size_t)s->pitch * s->h);
    memsrc ms;
    uint8_t ref[32];
    int rc, ok = 1;

    fill(mem, s->w, s->h, s->pitch);
    ms.mem = mem; ms.va = SRC_VA; ms.size = (uint64_t)s->pitch * s->h;
    memset(&t, 0, sizeof t);
    t.gpu_va = SRC_VA; t.size_bytes = ms.size; t.width = s->w; t.height = s->h; t.pitch_bytes = s->pitch;
    t.dxgi_format = t.view_format = dxgi; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = 1; t.res_mips = 1; t.swizzle = 0x1688u;
    memset(&out, 0, sizeof out);
    rc = agx_gen1_tex_build(&t, &ms, rd_mem, STATE_VA, &out, why, sizeof why);
    if (rc != 0) {
        if (!quiet)
            printf("      %ux%u pitch %u dxgi %u: refused: %.120s\n", s->w, s->h, s->pitch, dxgi, why);
        free(mem);
        return 1;
    }
    if (out.mem) {
        /* the pool path: base = STATE_VA, tag = base + data plane */
        uint32_t tex_data = 0;
        uint64_t tag = (uint64_t)(word(out.state, 4) | (uint64_t)(word(out.state, 5) & 0xfff) << 32) << 4;

        *path = "pool";
        tex_data = (uint32_t)(tag - STATE_VA);
        if (ref_state(dxgi, s->w, s->h, STATE_VA, tag, ref) == 0)
            ok &= fmtswz_equal(out.state, ref, dxgi, "pool", s->w, s->h);
        /* the compressed marks of the pool state: w1 bit 29 (state bit 61) and w3 bit 31 (state bit 127) */
        ok &= (word(out.state, 1) >> 29 & 1u) == 1u && (word(out.state, 3) >> 31 & 1u) == 1u;
        for (uint32_t y = 0; y < s->h && ok; y++)
            for (uint32_t x = 0; x < s->w; x++) {
                uint32_t o = morton_off(x, y, s->w, s->h);

                if (o + 4 > tex_data || memcmp(out.mem + o, mem + (size_t)y * s->pitch + 4 * x, 4) != 0) {
                    printf("      WRONG pool bytes dxgi %u %ux%u pitch %u at texel (%u,%u): morton 0x%x\n", dxgi, s->w, s->h, s->pitch, x, y, o);
                    ok = 0;
                    break;
                }
            }
    } else {
        /* in place (linear rows or twiddled storage): the state names the allocation; code + swizzle against the reference */
        *path = (word(out.state, 0) & 0x30u) == 0 ? "inplace-linear" : "inplace-tw";
        if (ref_state(dxgi, s->w, s->h, SRC_VA, 0, ref) == 0)
            ok &= fmtswz_equal(out.state, ref, dxgi, *path, s->w, s->h);
    }
    free(out.mem);
    free(mem);
    return ok ? 0 : -1;
}

static const shape classes[] = {
    { 1, 1, 64 }, { 1, 1, 16 }, { 1, 1, 4 }, { 26, 1470, 128 }, { 26, 1470, 104 }, { 38, 38, 160 }, { 38, 38, 152 }, { 50, 50, 256 }, { 50, 50, 200 }, { 66, 66, 264 }, { 66, 66, 320 },
    { 128, 128, 512 }, { 129, 129, 576 }, { 129, 129, 516 }, { 362, 362, 1472 }, { 362, 362, 1448 }, { 362, 362, 1536 },
};

static void run_format(uint32_t dxgi)
{
    for (unsigned i = 0; i < sizeof classes / sizeof classes[0]; i++) {
        const char *path = "-";
        int r = run_one(dxgi, &classes[i], 0, &path);

        printf("      dxgi %3u %4ux%-4u pitch %-5u: %s %s\n", dxgi, classes[i].w, classes[i].h, classes[i].pitch, r == 0 ? "PASS" : r > 0 ? "refused" : "WRONG", r == 0 ? path : "");
        CHECK(r >= 0);
    }
}

TEST(bgra8_staging_source_of_every_size_class_has_code_and_swizzle_of_the_reference)
{
    CHECK_EQ(agx_fmt_hw_get(87) != NULL, 1);
    run_format(87);
}

TEST(bgrx8_and_rgba8_sources_match_the_reference)
{
    run_format(88);
    run_format(28);
}

/* CYANPROBE: the stage SRV of a GPU-only fill / upload (gpu_only_blit_from) is a LINEAR source of pitch 16 (fill) / 4 (1x1 upload) / 264 (66 wide); A8 (65, the glyph masks' 1x1 clears) has no 4-byte
 * texel: only the state words (format code + read swizzle) are compared with the reference, for the pool and the in-place class alike */
TEST(a8_and_r8_stage_sources_of_the_gpu_only_fill_have_code_and_swizzle_of_the_reference)
{
    static const shape sh[] = { { 1, 1, 16 }, { 1, 1, 4 }, { 1, 1, 1 }, { 32, 32, 32 }, { 66, 66, 66 }, { 200, 200, 200 } };
    static const uint32_t fm[] = { 65, 61 };

    for (unsigned k = 0; k < 2; k++)
        for (unsigned i = 0; i < sizeof sh / sizeof sh[0]; i++) {
            agx_scene_texture t;
            agx_gen1_tex_image out;
            char why[400] = "";
            uint8_t *mem = (uint8_t *)calloc((size_t)sh[i].pitch * sh[i].h, 1);
            memsrc ms;
            uint8_t ref[32];
            int rc;

            ms.mem = mem; ms.va = SRC_VA; ms.size = (uint64_t)sh[i].pitch * sh[i].h;
            memset(&t, 0, sizeof t);
            t.gpu_va = SRC_VA; t.size_bytes = ms.size; t.width = sh[i].w; t.height = sh[i].h; t.pitch_bytes = sh[i].pitch;
            t.dxgi_format = t.view_format = fm[k]; t.layout = AGX_LAYOUT_LINEAR; t.mip_levels = 1; t.res_mips = 1; t.swizzle = 0x1688u;
            memset(&out, 0, sizeof out);
            rc = agx_gen1_tex_build(&t, &ms, rd_mem, STATE_VA, &out, why, sizeof why);
            if (rc != 0) {
                printf("      dxgi %u %ux%u pitch %u: refused: %.100s\n", fm[k], sh[i].w, sh[i].h, sh[i].pitch, why);
            } else {
                uint64_t base = out.mem ? STATE_VA : SRC_VA, tag = 0;

                if (out.mem)
                    tag = (uint64_t)(word(out.state, 4) | (uint64_t)(word(out.state, 5) & 0xfff) << 32) << 4;
                if (ref_state(fm[k], sh[i].w, sh[i].h, base, tag, ref) == 0)
                    CHECK(fmtswz_equal(out.state, ref, fm[k], out.mem ? "pool" : "inplace", sh[i].w, sh[i].h));
                printf("      dxgi %3u %4ux%-4u pitch %-5u: built (%s)\n", fm[k], sh[i].w, sh[i].h, sh[i].pitch, out.mem ? "pool" : "inplace");
            }
            free(out.mem);
            free(mem);
        }
}

/* the rendered sources: a compressed render target sampled in place and a LinearRT target (fill_tex_state_read's rows are the same words) */
TEST(rendered_and_linrt_sources_match_the_reference_and_the_rule_rows)
{
    static const uint32_t fm[] = { 87, 88, 28 };

    for (unsigned k = 0; k < 3; k++) {
        const agx_fmt_hw *h = agx_fmt_hw_get(fm[k]);

        for (int lin = 0; lin < 2; lin++) {
            agx_scene_texture t;
            agx_gen1_tex_image out;
            char why[300] = "";
            uint8_t ref[32];

            memset(&t, 0, sizeof t);
            t.gpu_va = 0x10009000000ull; t.width = 300; t.height = 200; t.dxgi_format = t.view_format = fm[k]; t.mip_levels = 1; t.swizzle = 0x1688u;
            if (lin) {
                t.layout = AGX_LAYOUT_LINEAR; t.linrt = 1; t.pitch_bytes = 1216; t.size_bytes = 1216u * 200;
            } else {
                t.layout = AGX_LAYOUT_COMPRESSED;
            }
            CHECK_EQ(agx_gen1_tex_build(&t, NULL, NULL, STATE_VA, &out, why, sizeof why), 0);
            free(out.mem);
            CHECK_EQ(ref_state(fm[k], 300, 200, t.gpu_va, 0, ref), 0);
            CHECK(fmtswz_equal(out.state, ref, fm[k], lin ? "linrt" : "rendered", 300, 200));
            CHECK(h != NULL);
        }
    }
    /* the attachment-read rows (fill_tex_state_read: agx3_rule_formats) against the reference table, bgra8 / rgba8 */
    for (unsigned i = 0; i < AGX3_RULE_NFORMATS; i++) {
        const struct agx3_rule_format *r = &agx3_rule_formats[i];
        const uint32_t dx = !strcmp(r->name, "bgra8_unorm") ? 87 : !strcmp(r->name, "rgba8_unorm") ? 28 : 0;
        const agx_fmt_hw *h = dx ? agx_fmt_hw_get(dx) : NULL;

        if (!h)
            continue;
        CHECK_EQ(r->tex_code, h->texcode);
        for (int c = 0; c < 4; c++)
            CHECK_EQ((r->read_swz >> (3 * c)) & 7u, h->swz[c]);
    }
}

/* the destination side of the copy pass: the PBE store state the generator writes for each blit destination format (fill_tex_state_write: the rule row's code and 2-bit write swizzle) against agx_texdesc_write */
TEST(copy_destination_write_states_match_the_reference)
{
    static const uint32_t dst[] = { 87, 88, 28, 91, 29, 61, 49, 10, 34, 54, 41, 24 };

    for (unsigned k = 0; k < sizeof dst / sizeof dst[0]; k++) {
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dst[k]);
        const struct agx3_rule_format *row = NULL;
        const agx_fmt *f = agx_fmt_get(dst[k]);
        agx_layout_in in;
        agx_layout L;
        agx_texview v;
        uint8_t ref[32];

        if (!rf || !f)
            continue;
        for (unsigned i = 0; i < AGX3_RULE_NFORMATS; i++)
            if (!strcmp(agx3_rule_formats[i].name, rf->name))
                row = &agx3_rule_formats[i];
        if (!row)
            continue;                                /* bgra8_unorm_srgb: the composite row of gen1.c (code 0x00a, write 0xc6) */
        memset(&in, 0, sizeof in);
        in.dim = AGX_D11_DIM_TEX2D; in.w = 64; in.h = 64; in.depth = 1; in.mips = 1; in.samples = 1; in.fmt = f; in.tiling = AGX_TILING_GPU;
        CHECK_EQ(agx_layout_make(&in, &L), 0);
        memset(&v, 0, sizeof v);
        v.fmt = f; v.dim = AGX_D11_DIM_TEX2D; v.samples = 1; v.res_w = v.res_h = 64; v.res_d = 1; v.levels = 1; v.layers = 1; v.srgb = -1;
        CHECK_EQ(agx_texdesc_write(&L, 0x10000000000ull, &v, 0, 0, ref), 0);
        {
            const uint32_t code = (word(ref, 0) >> 6 & 3) << 8 | (word(ref, 0) >> 8 & 0xff), swz = word(ref, 0) >> 16 & 0xff;

            if (code != row->tex_code || swz != row->write_swz)
                printf("      WRONG dst dxgi %u (%s): generator code 0x%03x write swz 0x%02x, reference code 0x%03x swz 0x%02x\n", dst[k], rf->name, row->tex_code, row->write_swz, code, swz);
            CHECK_EQ(code, row->tex_code);
            CHECK_EQ(swz, row->write_swz);
        }
    }
}
