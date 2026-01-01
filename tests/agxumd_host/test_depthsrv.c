// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DEPTHSRV (AGX_GG_DEPTHSRV, DEPTHSRV.md): a depth texture with a shader-resource view.  The SRV's read state against the captured compressed R32F read state (c2_tcpu_r32f, gpudb #1327) and the
 * TextureFormatTable rule (D32 = R32F code 0x188, D16 = R16_UNORM 0x102, stencil = R8_UINT 0x040), the plane / tag VAs of the ZLS layout, the resource bind-flag decision, the draw path, the refusals. */
#include "d11_t3_fx.h"
#include "agxumd_gg.h"
#include "agxumd_texdesc.h"
#include "data/texdesc_golden.h"

static uint32_t word(const uint8_t *b, unsigned i) { return (uint32_t)b[4 * i] | (uint32_t)b[4 * i + 1] << 8 | (uint32_t)b[4 * i + 2] << 16 | (uint32_t)b[4 * i + 3] << 24; }
static uint64_t state_base(const uint8_t *b) { return ((uint64_t)(word(b, 3) & 0xfffu) << 32 | word(b, 2)) << 4; }
static uint64_t state_tag(const uint8_t *b) { return ((uint64_t)(word(b, 5) & 0xfffu) << 32 | word(b, 4)) << 4; }

static void golden(const char *scene, uint8_t out[32])
{
    for (unsigned i = 0; i < sizeof texdesc_golden / sizeof texdesc_golden[0]; i++)
        if (!strcmp(texdesc_golden[i].scene, scene)) {
            for (int k = 0; k < 32; k++) {
                unsigned v;

                CHECK_EQ(sscanf(texdesc_golden[i].hex + 2 * k, "%2x", &v), 1);
                out[k] = (uint8_t)v;
            }
            return;
        }
    CHECK(0);
}

/* the depth plane of a 16x16 D32 is the 16x16 R32F colour plane (data 0x400, tags behind it): its SRV state is the captured compressed R32F read state at the same VAs, byte for byte */
TEST(depth_srv_state_equals_the_captured_r32f_read_state)
{
    uint8_t want[32], got[32];
    const uint64_t saved = agx_gg_bits();
    static const uint32_t pairs[][2] = { { 39u, 41u }, { 40u, 41u }, { 44u, 46u }, { 45u, 46u }, { 19u, 21u }, { 20u, 21u } };

    golden("c2_tcpu_r32f", want);
    agx_gg_set(AGX_GG_D191);
    for (unsigned i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
        memset(got, 0xcc, sizeof got);
        CHECK(agx_d11_depth_srv_desc(pairs[i][0], pairs[i][1], 16, 16, 1, 1, 0, 0x1000001e000ull, got) == NULL);
        CHECK_MEM(got, want, 32);
    }
    agx_gg_set(saved);
}

TEST(d16_and_stencil_planes_follow_the_format_table_and_the_zls_layout)
{
    uint8_t got[32], r8[32];
    agx_gen1_zls zl;
    const uint64_t va = 0x6280000000ull;

    /* D16 64x64: R16_UNORM code 0x102 (= D16_UNORM's), the plane of a 2-byte target, tags at + data */
    CHECK(agx_d11_depth_srv_desc(53u, 56u, 64, 64, 1, 1, 0, va, got) == NULL);
    CHECK_EQ(agx_gen1_zls_size(55u, 64, 64, &zl), 0);
    CHECK_EQ(word(got, 0) & 0x3f, 0x22);
    CHECK_EQ((word(got, 0) >> 6 & 3) << 8 | (word(got, 0) >> 8 & 0xff), 0x102);
    CHECK_EQ(state_base(got), va);
    CHECK_EQ(state_tag(got), va + zl.depth_data);
    CHECK_EQ(zl.depth_data, 0x2000);
    CHECK_EQ(word(got, 1) >> 29 & 1, 1);                                   /* compressed */
    CHECK_EQ(word(got, 3) >> 31, 1);
    /* the stencil of D24S8 / D32S8 64x64: R8_UINT 0x040 over the stencil plane at stencil_off, its tags behind its data, the stencil in .g (D3D's G8) */
    CHECK_EQ(agx_gen1_zls_size(45u, 64, 64, &zl), 0);
    CHECK_EQ(zl.stencil, 1);
    CHECK(agx_d11_depth_srv_desc(44u, 47u, 64, 64, 1, 1, 0, va, got) == NULL);
    CHECK_EQ((word(got, 0) >> 6 & 3) << 8 | (word(got, 0) >> 8 & 0xff), 0x040);
    CHECK_EQ(state_base(got), va + zl.stencil_off);
    CHECK_EQ(state_tag(got), va + zl.stencil_off + zl.stencil_data);
    CHECK_EQ(word(got, 0) >> 16 & 0xfff, AGX_SWZ_ZERO | AGX_SWZ_R << 3 | AGX_SWZ_ZERO << 6 | AGX_SWZ_ONE << 9);
    CHECK(agx_d11_depth_srv_desc(19u, 22u, 64, 64, 1, 1, 0, va, r8) == NULL);
    CHECK_MEM(r8, got, 32);                                                /* the D32S8 stencil plane sits where the D24S8 one does (both are depth32 + stencil8) */
    /* the 16x16 stencil plane: the captured compressed R8 read state except the format code and swizzle */
    {
        uint8_t want[32];

        golden("c2_tcpu_r8", want);
        CHECK_EQ(agx_gen1_zls_size(45u, 16, 16, &zl), 0);
        CHECK(agx_d11_depth_srv_desc(44u, 47u, 16, 16, 1, 1, 0, 0x1000001e000ull - zl.stencil_off, got) == NULL);
        CHECK_EQ(word(got, 0) & ~0x0fffffc0u, word(want, 0) & ~0x0fffffc0u);
        for (unsigned k = 1; k < 8; k++)
            CHECK_EQ(word(got, k), word(want, k));
    }
}

static agx_d11_res *mkdepth(fx *x, uint32_t w, uint32_t h, uint32_t dxgi, uint32_t mips)
{
    agx_gen1_zls zl;
    agx_d11_res *r;

    CHECK_EQ(agx_gen1_zls_size(dxgi, w, h, &zl), 0);
    r = mkres(x, w, h, dxgi, zl.alloc);
    r->dim = AGX_D11_DIM_TEX2D;
    r->bind = AGX_D11_BIND_DS | AGX_D11_BIND_SRV;
    r->mips = mips;
    r->cur->layout = AGX_LAYOUT_COMPRESSED;
    return r;
}

/* G7IMPLA2 (G7DECA 4): the depth SRV states of levels / layers against the words of g7_dsrv_arrmip / g7_dsrv_views (D32F 64x64, 3 slices x 4 levels, base 0x10000080000) and g4_dsrv_arr / _mip */
static void shape_state(uint32_t mips, uint32_t layers, uint32_t w, uint32_t h, uint32_t fm, uint32_t nm, uint32_t fs, uint32_t ns, uint32_t arr, uint32_t want[6])
{
    uint8_t got[32];
    agx_d11_depth_srv_shape sh = { mips, layers, fm, nm, fs, ns, arr, 1 };
    const char *why = agx_d11_depth_srv_desc_ex(39u, 41u, w, h, &sh, 0x10000080000ull, got);

    CHECK(why == NULL);
    if (why)
        printf("      refused: %s\n", why);
    else
        for (unsigned i = 0; i < 6; i++)      /* w0's swizzle (bits 16..27) is D3D's R001 here, Apple's depth read is R R R 1: only the format / type / compression bits are compared */
            CHECK_EQ(i == 0 ? word(got, i) & 0xffffu : word(got, i), i == 0 ? want[i] & 0xffffu : want[i]);
}

TEST(g7impla2_depth_srv_levels_and_layers_equal_the_captured_states)
{
    const uint64_t saved = agx_gg_bits();
    uint32_t arrmip[6] = { 0xf8008863u, 0x3001f803u, 0x8000u, 0xc0008010u, 0x9800u, 0x00030010u };
    uint32_t s2l0[6] = { 0xf8008862u, 0x3001f803u, 0x9000u, 0x80000010u, 0x9830u, 0x00000010u };
    uint32_t s2l1[6] = { 0xf8008862u, 0x3001f803u, 0x9000u, 0x80000010u, 0x9830u, 0x00011010u };
    uint32_t arr4[6] = { 0xf8008863u, 0x2001f803u, 0x8000u, 0xc000c010u, 0u, 0x00000010u };
    uint8_t got[32];
    agx_d11_depth_srv_shape sh;
    agx_zview zv;

    agx_gg_set(AGX_GG_D191);
    CHECK_EQ(agx_zview_make(1, 64, 64, 3, 4, 0, 2, &zv), 0);
    CHECK_EQ(zv.depth_off, 0x10000ull);                        /* slice stride 0x8000 */
    CHECK_EQ(zv.depth_tag_off, 0x18000ull + 2 * 0x180ull);     /* tag plane behind the 3 slices, tag stride 0x180 */
    shape_state(4, 3, 64, 64, 0, 4, 0, 3, 1, arrmip);          /* whole array, all levels */
    shape_state(4, 3, 64, 64, 0, 1, 2, 1, 0, s2l0);            /* 2-D view slice 2 level 0 */
    shape_state(4, 3, 64, 64, 1, 1, 2, 1, 0, s2l1);            /* slice 2 level 1: same size words, first / last level 1 */
    memset(&sh, 0, sizeof sh);
    sh.mips = 1; sh.layers = 4; sh.nmips = 1; sh.nslices = 4; sh.array_view = 1; sh.zshape = 1;
    CHECK(agx_d11_depth_srv_desc_ex(39u, 41u, 64, 64, &sh, 0x10000080000ull, got) == NULL);
    CHECK_EQ(word(got, 0) & 0xffffu, arr4[0] & 0xffffu);
    CHECK_EQ(word(got, 1), arr4[1]);                           /* multi_level stays off: one level */
    CHECK_EQ(word(got, 3), arr4[3]);                           /* depth_m1 3, array, compressed */
    memset(&sh, 0, sizeof sh);
    sh.mips = 8; sh.layers = 1; sh.nmips = 8; sh.nslices = 1; sh.zshape = 1;                    /* g4_dsrv_mip: 128x128, 8 levels */
    CHECK(agx_d11_depth_srv_desc_ex(39u, 41u, 128, 128, &sh, 0x10000080000ull, got) == NULL);
    CHECK_EQ(word(got, 0) & 0xffffu, 0x8862u);
    CHECK_EQ(word(got, 1), 0x3003f807u);
    CHECK_EQ(word(got, 5), 0x00070010u);
    /* what stays refused: a sub-range array view, the stencil plane, the bit clear, a non-zshape allocation */
    sh.mips = 4; sh.layers = 3; sh.nmips = 4; sh.first_slice = 1; sh.nslices = 2; sh.array_view = 1;
    CHECK(strstr(agx_d11_depth_srv_desc_ex(39u, 41u, 64, 64, &sh, 0x10000080000ull, got), "sub-range") != NULL);
    sh.first_slice = 0; sh.nslices = 3; sh.zshape = 0;
    CHECK(strstr(agx_d11_depth_srv_desc_ex(39u, 41u, 64, 64, &sh, 0x10000080000ull, got), "capture case D4") != NULL);
    sh.zshape = 1;
    CHECK(strstr(agx_d11_depth_srv_desc_ex(44u, 47u, 64, 64, &sh, 0x10000080000ull, got), "D32 depth plane") != NULL);
    agx_gg_set(saved);
}

/* G7IMPLA2: through the view / draw path: a zshape depth allocation (3 slices x 4 levels) binds its whole-array and one-slice states and the draws are recorded; a view of a non-zshape resource still skips */
TEST(g7impla2_zshape_depth_srv_views_bind_and_draw)
{
    const uint64_t saved = agx_gg_bits();
    fx x;
    agx_d11_res *dz;
    agx_d11_view *sa, *s1;
    const agx_srv *sv;
    uint8_t want[32];
    agx_d11_depth_srv_shape sh;
    agx_zview zv;

    agx_gg_set(AGX_GG_D191);
    fx_open(&x);
    fx_bind_basic(&x, 64, 64);
    CHECK_EQ(agx_zview_make(1, 64, 64, 3, 4, 0, 0, &zv), 0);
    dz = mkdepth(&x, 64, 64, 39u, 4);
    dz->array = 3;
    dz->cur->zshape = 1;
    sa = mkview(dz, AGX_D11_VK_SRV);
    sa->d.format = 41u; sa->d.vdim = AGX_D11_DIM_TEX2D; sa->d.is_array = 1; sa->d.mip = 0; sa->d.nmips = 4; sa->d.first_slice = 0; sa->d.nslices = 3;
    sv = agx_d11_view_srv(sa);
    CHECK(sv != NULL);
    CHECK_EQ(sv ? sv->desc_valid : 0, 1);
    memset(&sh, 0, sizeof sh);
    sh.mips = 4; sh.layers = 3; sh.nmips = 4; sh.nslices = 3; sh.array_view = 1; sh.zshape = 1;
    CHECK(agx_d11_depth_srv_desc_ex(39u, 41u, 64, 64, &sh, dz->cur->va, want) == NULL);
    if (sv)
        CHECK_MEM(sv->desc, want, 32);
    s1 = mkview(dz, AGX_D11_VK_SRV);
    s1->d.format = 41u; s1->d.vdim = AGX_D11_DIM_TEX2D; s1->d.mip = 1; s1->d.nmips = 1; s1->d.first_slice = 2; s1->d.nslices = 1;
    sv = agx_d11_view_srv(s1);
    CHECK(sv != NULL);
    CHECK_EQ(sv ? sv->desc_valid : 0, 1);
    if (sv) {
        CHECK_EQ(word(sv->desc, 5) & 0xfffff000u, 0x00011000u);  /* first = last = level 1 */
        CHECK_EQ(state_base(sv->desc), dz->cur->va + 0x10000);    /* slice 2 */
        CHECK_EQ(state_tag(sv->desc), dz->cur->va + 0x18300);
    }
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, &sa);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    agx_d11_set_srvs(x.c, AGX_D11_S_PS, 0, 1, &s1);
    agx_d11_draw(x.c, 3, 1, 0, 0);
    CHECK_EQ(count_ops(&x.c->list, AGX_OP_DRAW), 2);
    CHECK_EQ(x.c->skipped_support, 0);
    agx_gg_set(saved);
    fx_close(&x);
}
