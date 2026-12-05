// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Gate 10: the pure builders of win/gpu/agxkmd/core/agx_render.c (TA / 3D records, register lists, kick entries, geometry, parameter manager fill, events).
 * No hardware; the record layouts are the static RE of the analysis notes, so the tests pin the offsets and counts the report names.
 * With AGX_RND_TSV=<path> the test also writes the field table (the analysis notes) and prints the label counts. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_vendor_data.h"
#include "agx_render.h"
#include "agx_render_replay.h"
#include "agx_render_clear.h"
#include "agx_fbc_rt.h"
#include <dirent.h>

static uint32_t r32(const uint8_t *b, size_t o) { return b[o] | b[o + 1] << 8 | b[o + 2] << 16 | (uint32_t)b[o + 3] << 24; }
static uint64_t r64(const uint8_t *b, size_t o) { return r32(b, o) | (uint64_t)r32(b, o + 4) << 32; }
static uint32_t r16(const uint8_t *b, size_t o) { return b[o] | b[o + 1] << 8; }

static struct agx_rnd_lay lay(void)
{
    struct agx_rnd_lay l = {0};

    for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
        l.gpu[i] = AGX_RND_R6_BASE + 0x100000ull * (i + 1);
        l.fw[i] = 0xfffffc2000000000ull + 0x100000ull * (i + 1);
    }
    l.stamp_fw = 0xfffffc2100000000ull;
    l.hwm_gpu = 0x7200100000ull;
    l.ts_ta = 5;
    l.ts_3d = 7;
    l.val_ta = 0x5a5a0001;
    l.val_3d = 0x5a5a0002;
    l.count_ta = 3;
    l.count_3d = 4;
    l.job = 0x5a5a0001;
    return l;
}

/* the knobs the hardware passes made defaults (spm-research: R3_SPM, R3_220D, UMA_ST, PM_SS) are set back to 0 here: these tests describe the old, single-pass record forms */
static void reset_legacy_nonforms(struct agx_rnd_cfg *c)
{
    agx_rnd_cfg_reset(c);
    agx_rnd_cfg_set(c, AGX_RK_R3_SPM, 0);
    agx_rnd_cfg_set(c, AGX_RK_R3_220D, 0);
    agx_rnd_cfg_set(c, AGX_RK_UMA_ST, 0);
    agx_rnd_cfg_set(c, AGX_RK_PM_SS, 0);
}

static void reset_legacy(struct agx_rnd_cfg *c)
{
    reset_legacy_nonforms(c);
    /* kext address forms became the defaults (kext-forms, boot word 1614): the old single-pass tests pin the raw forms tuned on the half-initialised GPU (boot word 78) */
    agx_rnd_cfg_set(c, AGX_RK_TA_RFORM, 0);
    agx_rnd_cfg_set(c, AGX_RK_PML_F_TA, 0);
    agx_rnd_cfg_set(c, AGX_RK_PML_F_TA2, 0);
    agx_rnd_cfg_set(c, AGX_RK_PML_F_PG, 2);
}

static void defaults(uint64_t val[AGX_RK_COUNT])
{
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();

    reset_legacy(&c);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
}

static const uint8_t *entry(const uint8_t *rec, size_t list_off, unsigned i, uint32_t *reg, uint64_t *v)
{
    *reg = r32(rec, list_off + 12 * i);
    *v = r64(rec, list_off + 12 * i + 4);
    return rec + list_off + 12 * i;
}

TEST(render_knob_table)
{
    CHECK(AGX_RK_NKNOB > 150);
    CHECK_STR(agx_rnd_knob_name(AGX_RK_SKIP_TA), "SKIP_TA");
    CHECK_STR(agx_rnd_knob_name(AGX_RK_D_RA), "D_RA");
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_SKIP_TA), 2);
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_STREAM_W0), 0xc0000000u);
    for (unsigned i = 0; i < AGX_RK_COUNT; i++) {
        char l = agx_rnd_knob_label(i);

        CHECK(l == 'P' || l == 'H' || l == 'U' || l == 'C');
        CHECK(agx_rnd_knob_text(i)[0] != 0);
        for (unsigned j = i + 1; j < AGX_RK_COUNT; j++)
            CHECK(strcmp(agx_rnd_knob_name(i), agx_rnd_knob_name(j)) != 0);
    }
    struct agx_rnd_cfg c;

    reset_legacy(&c);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_COUNT, 1), AGX_EINVAL);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_CTX, 5), AGX_OK);
    CHECK(c.set[AGX_RK_CTX] && c.v[AGX_RK_CTX] == 5);
}

TEST(render_geometry_64x64)
{
    uint64_t val[AGX_RK_COUNT];
    struct agx_rnd_geom g;

    defaults(val);
    CHECK_EQ(agx_rnd_geom(val, &g), AGX_OK);
    /* halComputeGeometry for w = h = 64, 32x32 tiles, one layer, one sample: 2x2 tiles, region A 0x500, B none, C 0x200 (accel+0x6b8 bit 11 clear) */
    CHECK_EQ(g.r18, 20);
    CHECK_EQ(g.r28, 32);
    CHECK_EQ(g.a_bytes, 0x500);
    CHECK_EQ(g.b_bytes, 0);
    CHECK_EQ(g.c_bytes, 0x200);
    CHECK_EQ(g.r100, 0x003f003f);
    CHECK_EQ(g.r104, 0x1001);
    CHECK_EQ(g.r114, 0x1001);
    CHECK_EQ(g.r118, 4);
    CHECK_EQ(g.r110, 16);
    CHECK_EQ(g.rf0, 0xa000);
    CHECK_EQ(g.rbc, 0x00040004);
    CHECK_EQ(g.rb8, 1);
    CHECK_EQ(g.r108, 0x0040200c0040200cull); /* x = 4: 4 << 11 | 4 << 20 | 12 per lane */
    CHECK_EQ(g.rc8, 0x3cddb3d9u); /* float(1.732051 / 64) */
    CHECK_EQ(g.rcc, 0x3cddb3d9u);
    CHECK_EQ(val[AGX_RK_RB_OFF], 0x1000); /* region B after A rounded to 4 KiB (0x500 -> 0x1000), C after B (size 0) */
    CHECK_EQ(val[AGX_RK_RC_OFF], 0x1000);
    CHECK_EQ(val[AGX_RK_RTM_E8], 0x40);    {
        static const struct { uint32_t n, bits; } f[] = {{50, 0x3d0de3be}, {37, 0x3d3fbe23}, {1, 0x3fddb3d9}, {1920, 0x3a6c7b92}, {1080, 0x3ad234f4}, {3, 0x3f13cd3b}, {7, 0x3e7d5fd3}, {32767, 0x385db594}};
        for (unsigned i = 0; i < sizeof f / sizeof f[0]; i++) {
            val[AGX_RK_RT_W] = f[i].n;
            CHECK_EQ(agx_rnd_geom(val, &g), AGX_OK);
            CHECK_EQ(g.rc8, f[i].bits);
        }
        val[AGX_RK_RT_W] = 64;
    }
    val[AGX_RK_SAMPLES] = 3;
    CHECK_EQ(agx_rnd_geom(val, &g), AGX_EINVAL);
    val[AGX_RK_SAMPLES] = 4; /* r_ms4: 32x16 tiles, positions (6,2)(14,6)(2,10)(10,14) */
    val[AGX_RK_TILE_H] = 16;
    val[AGX_RK_GEO_4C] = 6;
    val[AGX_RK_GEO_50] = 2;
    val[AGX_RK_GEO_SPOS] = 0xeaa26e00ull;
    CHECK_EQ(agx_rnd_geom(val, &g), AGX_OK);
    CHECK_EQ(g.rf0, 0x4000 | 0x2000 | 2);
    CHECK_EQ(g.rf8, 0xeaa26e26ull);
    CHECK_EQ(g.rb8, 4);
    CHECK_EQ(g.r104, 0x1001); /* the tile counts do not depend on the samples (be8104) */
    val[AGX_RK_TILE_H] = 32;
    val[AGX_RK_GEO_4C] = 0;
    val[AGX_RK_GEO_50] = 0;
    val[AGX_RK_GEO_SPOS] = 0;
    val[AGX_RK_SAMPLES] = 1;
    val[AGX_RK_TILE_W] = 24;
    CHECK_EQ(agx_rnd_geom(val, &g), AGX_EINVAL);
    val[AGX_RK_TILE_W] = 16;
    CHECK_EQ(agx_rnd_geom(val, &g), AGX_OK);
    CHECK_EQ(g.rf0, 0x8000 | 0x1000);
    CHECK_EQ(g.a_bytes, 16 * 16 * 2 * 5 /* i34 = 16 << 1 = 32; 32 * 16 * 5 = 2560 */ * 0 + 2560);
}

TEST(render_ta_record)
{
    uint64_t val[AGX_RK_COUNT];
    uint8_t rec[AGX_TA_REC_BYTES], rec2[AGX_TA_REC_BYTES];
    const uint64_t gpu = AGX_RND_R6_BASE + 0x500000;
    uint32_t reg;
    uint64_t v;

    defaults(val);
    CHECK_EQ(agx_ksm_ta_record(val, gpu, rec), AGX_OK);
    CHECK_EQ(agx_ksm_ta_record(val, gpu, rec2), AGX_OK);
    CHECK_MEM(rec, rec2, sizeof rec); /* deterministic */
    CHECK_EQ(r32(rec, 0), AGX_REC_TA);
    CHECK_EQ(r64(rec, 4), 3);
    CHECK_EQ(r32(rec, 0xc), 0);
    CHECK_EQ(r64(rec, 0x10), val[AGX_RK_D_NOTE_TA]);
    CHECK_EQ(r64(rec, 0x20), val[AGX_RK_D_PM_S1]);
    CHECK_EQ(r64(rec, 0x28), val[AGX_RK_D_PM_S2]);
    CHECK_EQ(r64(rec, 0x8a6), 0xfffffc2100000000ull + 4);
    CHECK_EQ(r64(rec, 0x8ae), 0xfffffc2100000000ull + AGX_KSM_STAMP_B + 4);
    CHECK_EQ(r32(rec, 0x8b6), 0x5a5a0001);
    CHECK_EQ(r32(rec, 0x8ba), 1);
    CHECK_EQ(r64(rec, 0x8c6), 5);
    CHECK_EQ(r32(rec, 0x8a2), 0); /* the firmware reads it: must be 0 */
    CHECK_EQ(r32(rec, 0x892), 0);
    CHECK_EQ(r64(rec, 0x760), gpu + AGX_TA_LIST0_OFF);
    CHECK_EQ(r16(rec, 0x768), AGX_RND_TA_ENTRIES);
    CHECK_EQ(r16(rec, 0x38), 87);
    CHECK_EQ(r16(rec, 0x3a), AGX_RND_TA_ENTRIES);
    CHECK_EQ(r16(rec, 0x3c), AGX_RND_TA_ENTRIES);
    entry(rec, AGX_TA_LIST0_OFF, 0, &reg, &v);
    CHECK_EQ(reg, 0x10140 | 1);
    CHECK_EQ(v, 0x200);
    entry(rec, AGX_TA_LIST0_OFF, 1, &reg, &v);
    CHECK_EQ(reg, 0x1c038 | 1);
    CHECK_EQ(v, val[AGX_RK_D_RA]);
    CHECK_EQ(v, AGX_RND_R6_BASE + 0x100000ull * (AGX_RB_RTM + 1));
    /* user[0] -> 0x1c880 = the stream VA (flag 0); the tail writes it again with user[0xc] = the context-switch page */
    unsigned n1c880 = 0;

    for (unsigned i = 0; i < AGX_RND_TA_ENTRIES; i++) {
        entry(rec, AGX_TA_LIST0_OFF, i, &reg, &v);
        CHECK((reg & ~1u) != 0);
        if ((reg & ~1u) == 0x1c880) {
            CHECK_EQ(reg & 1, 0);
            CHECK_EQ(v, n1c880 == 0 ? AGX_RND_R6_BASE + 0x100000ull * (AGX_RB_STREAM + 1) : AGX_RND_R6_BASE + 0x100000ull * (AGX_RB_CSW + 1) + 0x980); /* U0C = CSW + 0x980 as macOS 27.3 sets it */
            n1c880++;
        }
    }
    CHECK_EQ(n1c880, 2);
    entry(rec, AGX_TA_LIST0_OFF, 5, &reg, &v);
    CHECK_EQ(reg, 0x1c0a0 | 1);
    entry(rec, AGX_TA_LIST0_OFF, 86, &reg, &v);
    CHECK_EQ(reg, 0x14318);
    CHECK_EQ(v, val[AGX_RK_D_HWM]);
    entry(rec, AGX_TA_LIST0_OFF, 89, &reg, &v);
    CHECK_EQ(reg, 0x1c898);
    CHECK_EQ(v, 1);
    /* constants of the kext */
    entry(rec, AGX_TA_LIST0_OFF, 43, &reg, &v);
    CHECK_EQ(reg, 0x10130 | 1);
    CHECK_EQ(v, 0x88);
    /* a knob changes exactly its fields: the TA stamp value */
}

TEST(render_3d_record)
{
    uint64_t val[AGX_RK_COUNT];
    static uint8_t rec[AGX_3D_REC_BYTES];
    const uint64_t gpu = AGX_RND_R6_BASE + 0x600000;
    uint32_t reg;
    uint64_t v;

    defaults(val);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, rec), AGX_OK);
    CHECK_EQ(r32(rec, 0), AGX_REC_3D);
    CHECK_EQ(r64(rec, 4), 4);
    CHECK_EQ(r64(rec, 0x20), val[AGX_RK_D_NOTE_3D]);
    CHECK_EQ(r64(rec, 0x28), val[AGX_RK_D_PM_S1]); /* the same structs as TA +0x20 / +0x28 (kext, <kext address>) */
    CHECK_EQ(r64(rec, 0x30), val[AGX_RK_D_PM_S2]);
    CHECK_EQ(r64(rec, 0x40), val[AGX_RK_D_RA]);
    CHECK_EQ(r32(rec, 0x50), 1);
    CHECK_EQ(r32(rec, 0x54), 0x00040004);
    CHECK_EQ(r32(rec, 0x78), 4);
    CHECK_EQ(r16(rec, 0x80), 88);
    CHECK_EQ(r16(rec, 0x82), 90);
    CHECK_EQ(r16(rec, 0x84), 90);
    CHECK_EQ(r16(rec, 0x88), AGX_RND_3D_ENTRIES);
    CHECK_EQ(r64(rec, 0x7a0), gpu + 0xa0); /* the VA of list 0 at +0x7a0 (report: R3+0x470 + 0xa0) */
    CHECK_EQ(r16(rec, 0x7a8), AGX_RND_3D_ENTRIES);
    CHECK_EQ(AGX_3D_LIST_OFF(4), 0x1d20); /* the mirror block starts where the four slots end */
    CHECK_EQ(r64(rec, AGX_3D_LIST_OFF(1) + 0x700), gpu + AGX_3D_LIST_OFF(1));
    CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(1) + 0x708), 0);
    CHECK_EQ(r64(rec, 0x2140), 0xfffffc2100000000ull + 8);
    CHECK_EQ(r32(rec, 0x2150), 0x5a5a0002);
    CHECK_EQ(r32(rec, 0x2154), 2);
    CHECK_EQ(r64(rec, 0x2160), 7);
    CHECK_EQ(r64(rec, 0x2168), 0x5a5a0001);
    entry(rec, 0xa0, 0, &reg, &v);
    CHECK_EQ(reg, 0x01738 | 1);
    CHECK_EQ(v, 1);
    entry(rec, 0xa0, 87, &reg, &v);
    CHECK_EQ(reg, 0x01730 | 1);
    entry(rec, 0xa0, 91, &reg, &v);
    CHECK_EQ(reg, 0x16068);
    CHECK_EQ(v, 0x40000);
    for (unsigned i = 0; i < AGX_RND_3D_ENTRIES; i++) {
        entry(rec, 0xa0, i, &reg, &v);
        CHECK((reg & ~1u) != 0);
    }
    for (size_t i = 0x1d20; i < 0x2100; i++)
        CHECK_EQ(rec[i], 0); /* the mirror block is left zero (U) */
}

TEST(render_kick_entries)
{
    uint64_t val[AGX_RK_COUNT];
    uint8_t ta[AGX_TA_REC_BYTES], slot[AGX_KSM_ENTRY_BYTES];
    static uint8_t r3[AGX_3D_REC_BYTES];
    const uint64_t tag = AGX_RND_R6_BASE + 0x500000, g3 = AGX_RND_R6_BASE + 0x600000;

    defaults(val);
    agx_ksm_ta_record(val, tag, ta);
    agx_ksm_3d_record(val, g3, r3);
    CHECK_EQ(agx_ksm_ta_kick(val, tag, 0xfffffc2000500000ull, 0xfffffc2000300000ull, 5, 4, 0, ta, slot), AGX_OK);
    CHECK_EQ(r64(slot, 0), 2 | 5ull << 2 | 1ull << 42); /* skip = 2 */
    CHECK_EQ(r64(slot, 0x10), 0xfffffc2000500000ull);
    CHECK_EQ(r64(slot, 0x18), 0xfffffc2000300000ull);
    CHECK_EQ(r64(slot, 0x20), 1);
    CHECK_EQ(r64(slot, 0x28), 4 | 1ull << 40);
    CHECK_EQ(r64(slot, 0x150), ((tag + 0x60) >> 5) | 87ull << 43);
    CHECK_EQ(r64(slot, 0x158), 0);
    CHECK_EQ(r64(slot, 0x178), 0x003fffffffffffffull);
    CHECK_EQ(r64(slot, 0x180), 1);
    /* second job: depends on the previous 3D (type 2) when DEP_TA is set */
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();

    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_DEP_TA, 1);
    agx_rnd_cfg_set(&c, AGX_RK_SKIP_TA, 0);
    agx_rnd_resolve(&c, &l, val);
    CHECK_EQ(agx_ksm_ta_kick(val, tag, 0xfffffc2000500000ull, 0xfffffc2000300000ull, 6, 5, 7, ta, slot), AGX_OK);
    CHECK_EQ(r64(slot, 0) & 3, 0);
    CHECK_EQ(r64(slot, 0x20), 3);
    CHECK_EQ(r64(slot, 0x28), 7 | 2ull << 40);
    CHECK_EQ(r64(slot, 0x30), 5 | 1ull << 40);
    CHECK_EQ(r64(slot, 0x180), 2 | 1 << 2);
    /* 3D: the TA stamp first with type DEPT_3D = 1 (t3f-15: 3 lets the 3D run before the TA output lands), then the in-queue predecessor */
    defaults(val);
    CHECK_EQ(agx_ksm_3d_kick(val, g3, 0xfffffc2000600000ull, 0xfffffc2000400000ull, 7, 6, 5, r3, slot), AGX_OK);
    CHECK_EQ(r64(slot, 0), 2 | 7ull << 2 | 2ull << 42);
    CHECK_EQ(r64(slot, 0x20), 3);
    CHECK_EQ(r64(slot, 0x28), 5 | 1ull << 40);
    CHECK_EQ(r64(slot, 0x30), 6 | 2ull << 40);
    CHECK_EQ(r64(slot, 0x180), 1 | 1 << 2);
    CHECK_EQ(r64(slot, 0x150), ((g3 + 0xa0) >> 5) | 88ull << 43);
    CHECK_EQ(r64(slot, 0x158), 0);
    CHECK_EQ(r64(slot, 0x160), 0);
    CHECK_EQ(agx_ksm_3d_kick(val, g3, 0xfffffc2000600000ull, 0xfffffc2000400000ull, 7, 6, 0, r3, slot), AGX_EINVAL); /* no TA parent */
    CHECK_EQ(agx_ksm_ta_kick(val, tag, 0, 1, 5, 4, 0, ta, slot), AGX_EINVAL);
    CHECK_EQ(agx_ksm_ta_kick(val, tag, 1, 1, 1ull << 40, 4, 0, ta, slot), AGX_EINVAL);
}

/* CHAIN stage 0a (RE-ANSWER-PERFPIPE.md): ChainDepTa 1 = DEP_TA 1 + DEPT_TA 1, 2 = DEPT_TA 2 (derive_knobs, agx_gpu_submit.c); both parents of the TA kick, previous 3D first, own TA second; off = no 3D parent */
TEST(render_kick_chain_dep_ta_types)
{
    uint64_t val[AGX_RK_COUNT];
    uint8_t ta[AGX_TA_REC_BYTES], slot[AGX_KSM_ENTRY_BYTES];
    const uint64_t tag = AGX_RND_R6_BASE + 0x500000;
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();

    for (unsigned mode = 0; mode <= 2; mode++) {
        reset_legacy(&c);
        agx_rnd_cfg_set(&c, AGX_RK_SKIP_TA, 0);
        if (mode) {
            agx_rnd_cfg_set(&c, AGX_RK_DEP_TA, 1);
            agx_rnd_cfg_set(&c, AGX_RK_DEPT_TA, mode);
        }
        agx_rnd_resolve(&c, &l, val);
        agx_ksm_ta_record(val, tag, ta);
        CHECK_EQ(agx_ksm_ta_kick(val, tag, 0xfffffc2000500000ull, 0xfffffc2000300000ull, 6, 5, 7, ta, slot), AGX_OK);
        if (!mode) {
            CHECK_EQ(r64(slot, 0x20), 1);
            CHECK_EQ(r64(slot, 0x28), 5 | 1ull << 40);
            CHECK_EQ(r64(slot, 0x180), 1);
        } else {
            CHECK_EQ(r64(slot, 0x20), 3);
            CHECK_EQ(r64(slot, 0x28), 7 | 2ull << 40);
            CHECK_EQ(r64(slot, 0x30), 5 | 1ull << 40);
            CHECK_EQ(r64(slot, 0x180), mode | 1 << 2);
        }
    }
}

/* the analysis notes (not published): the kext's dependency types (encodeDependencyList kext) are reachable by knob; defaults unchanged */
TEST(render_kick_dependency_type_knobs)
{
    uint64_t val[AGX_RK_COUNT];
    uint8_t ta[AGX_TA_REC_BYTES], slot[AGX_KSM_ENTRY_BYTES];
    static uint8_t r3[AGX_3D_REC_BYTES];
    const uint64_t tag = AGX_RND_R6_BASE + 0x500000, g3 = AGX_RND_R6_BASE + 0x600000;
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();

    CHECK_EQ(agx_rnd_knob_default(AGX_RK_DEPT_3D_OWN), 1);
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_DEPT_TA_OWN), 1);
    CHECK_EQ(AGX_RK_DEPT_TA_OWN + 1, AGX_RK_NKNOB); /* appended: no older knob id moved */
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_DEPT_3D, 3);
    agx_rnd_cfg_set(&c, AGX_RK_DEPT_3D_OWN, 3);
    agx_rnd_cfg_set(&c, AGX_RK_DEPT_TA_OWN, 2);
    agx_rnd_resolve(&c, &l, val);
    agx_ksm_ta_record(val, tag, ta);
    agx_ksm_3d_record(val, g3, r3);
    CHECK_EQ(agx_ksm_3d_kick(val, g3, 0xfffffc2000600000ull, 0xfffffc2000400000ull, 7, 6, 5, r3, slot), AGX_OK);
    CHECK_EQ(r64(slot, 0x28), 5 | 1ull << 40); /* the parents themselves do not move */
    CHECK_EQ(r64(slot, 0x30), 6 | 2ull << 40);
    CHECK_EQ(r64(slot, 0x180), 3 | 3 << 2);
    CHECK_EQ(agx_ksm_ta_kick(val, tag, 0xfffffc2000500000ull, 0xfffffc2000300000ull, 5, 4, 0, ta, slot), AGX_OK);
    CHECK_EQ(r64(slot, 0x180), 2);
}

/* the six-register read-out of fy-3 (boot 78, reset values) and fy-4 / fw-3-1 (boot 1614, the init sequence applied) */
TEST(render_init_state_classifier)
{
    CHECK_EQ(agx_rnd_init_state(0x40000, 0x40000, 0, 0x1011111014444100ull), AGX_RND_INIT_RESET);
    CHECK_EQ(agx_rnd_init_state(0x40001, 0x40001, 0x1000, 0x1011111004444000ull), AGX_RND_INIT_FULL);
    CHECK_EQ(agx_rnd_init_state(0, 0, 0, 0), AGX_RND_INIT_GATED);
    CHECK_EQ(agx_rnd_init_state(0, 0, 0x1000, 0x1011111004444000ull), AGX_RND_INIT_FULL);  /* fy-4 before the kick: the two base registers gated */
    CHECK_EQ(agx_rnd_init_state(0x40001, 0, 0, 0), AGX_RND_INIT_FULL);                    /* fy-4 after the render */
    CHECK_EQ(agx_rnd_init_state(0x40001, 0x40000, 0, 0), AGX_RND_INIT_MIXED);
    CHECK_EQ(agx_rnd_init_state(0x40000, 0x40000, 0x1000, 0x1011111014444100ull), AGX_RND_INIT_MIXED); /* one host write on a boot-78 state */
}

TEST(render_buffers_and_events)
{
    uint64_t val[AGX_RK_COUNT];
    uint8_t stream[64], notif[0x1000], pms[0x4000], pml[0x4000];
    struct agx_rnd_lay l = lay();
    struct agx_rnd_cfg c;
    struct agx_rnd_rt_res res;
    uint32_t rt[16];
    uint32_t e[AGX_FWRING_DWORDS] = {6, 9, 3, 2, 1, 0x11111111, 0x22222222};
    struct agx_rnd_grow g;
    uint8_t pay[60];

    defaults(val);
    reset_legacy(&c); /* this test was written for the one-block heap (PM_BLOCKS default 4 since ta-zero-report.md) */
    agx_rnd_cfg_set(&c, AGX_RK_PM_BLOCKS, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    memset(stream, 0xaa, sizeof stream);
    agx_rnd_stream(val, stream, sizeof stream);
    CHECK_EQ(r32(stream, 0), 0xc0000000u);
    CHECK_EQ(r32(stream, 4), 0);
    CHECK_EQ(r32(stream, 60), 0);
    agx_rnd_notifier(notif, 0x100, 0xfffffc2000000000ull, 7);
    CHECK_EQ(r64(notif, 0x100), 0xfffffc2000000000ull + 0x200);
    CHECK_EQ(r32(notif, 0x108), 7);
    CHECK_EQ(r32(notif, 0x110), 0x50);
    CHECK_EQ(r32(notif, 0x200), 1);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_S2 + 0x40), l.fw[AGX_RB_PMS] + AGX_RND_PM_STAT);
    CHECK_EQ(r32(pms, AGX_RND_PM_S2 + 0x14), 128); /* limit = pages */
    /* page list: u32 entries, 16 per 512 KiB block = (block VA >> 15) + k (buildPageList kext); PML_F_PG 2 (default) raw, 1 the encoded VA */
    CHECK_EQ(r32(pml, 0x1000), (uint32_t)(l.gpu[AGX_RB_PMB] >> 15));
    CHECK_EQ(r32(pml, 0x1000 + 4 * 15), (uint32_t)(l.gpu[AGX_RB_PMB] >> 15) + 15);
    val[AGX_RK_PML_F_PG] = 1;
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(agx_rnd_hw_va((uint64_t)r32(pml, 0x1000) << 15), l.gpu[AGX_RB_PMB]); /* the gPM decode of an encoded page number is our block */
    val[AGX_RK_PML_F_PG] = 2;
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r32(pml, 0x1000 + 4 * 16), 0);
    CHECK_EQ(r32(pms, AGX_RND_PM_S1 + 0x34), 16);
    CHECK_EQ(r32(pms, AGX_RND_PM_S1 + 0x54), 15);
    CHECK_EQ(r32(pms, AGX_RND_PM_S1 + 0x58), 0x80000);
    CHECK_EQ(r64(pms, AGX_RND_PM_S2 + 0x28), l.gpu[AGX_RB_PML] + 0x1000);
    CHECK_EQ(r64(pml, 0x800), l.gpu[AGX_RB_PMB]);
    /* S2+8 = FW VA of the word at S2+0 (the firmware reads and zeroes *(S2+8) at every TA start, F:0xcf04..0xcf10; 0 there was the rhw-a0c crash) */
    CHECK_EQ(r64(pms, AGX_RND_PM_S2 + 0x08), l.fw[AGX_RB_PML]);
    CHECK_EQ(r64(pms, AGX_RND_PM_S2 + 0x00), l.gpu[AGX_RB_PML]); /* PM_VAFORM 0 (ta0-2b): raw; the hardware reads the encoded field + 0x1000000000 = this VA */
    CHECK_EQ(agx_rnd_hw_va(agx_rnd_hw40(r64(pms, AGX_RND_PM_S2 + 0x00))), l.gpu[AGX_RB_PML]);
    val[AGX_RK_PM_S2W] = 0;
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_S2 + 0x08), 0);
    val[AGX_RK_PM_S2W] = 2;
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_S2 + 0x08), l.fw[AGX_RB_PMS] + AGX_RND_PM_CNT);
    val[AGX_RK_PM_S2W] = 1;
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, 0x1000), AGX_EINVAL);
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_PM_BLOCKS, 4);
    agx_rnd_resolve(&c, &l, val);
    CHECK_EQ(val[AGX_RK_D_PMN], 512);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pml, 0x800 + 8 * 3), l.gpu[AGX_RB_PMB] + 3 * 0x80000);
    CHECK_EQ(agx_rnd_buf_bytes(&c, AGX_RB_PMB), 0x200000);
    /* too small on purpose: one block listed of four, then the growth answer lists the second */
    agx_rnd_cfg_set(&c, AGX_RK_PM_EXPOSE, 1);
    agx_rnd_resolve(&c, &l, val);
    CHECK_EQ(val[AGX_RK_D_PMN], 128);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pml, 0x800 + 8), 0);
    CHECK_EQ(r32(pml, 0x1000 + 4 * 16), 0);
    CHECK_EQ(agx_rnd_pm_expose(val, &l, pml, sizeof pml, 1, 2), AGX_OK);
    CHECK_EQ(r64(pml, 0x800 + 8), l.gpu[AGX_RB_PMB] + 0x80000);
    CHECK_EQ(r32(pml, 0x1000 + 4 * 16), (uint32_t)((l.gpu[AGX_RB_PMB] + 0x80000) >> 15));
    CHECK_EQ(r32(pml, 0x1000 + 4 * 32), 0);
    CHECK_EQ(agx_rnd_pm_expose(val, &l, pml, sizeof pml, 2, 5), AGX_EINVAL);
    CHECK_EQ(agx_rnd_pm_expose(val, &l, pml, sizeof pml, 2, 2), AGX_EINVAL);
    CHECK_EQ(agx_rnd_buf_bytes(&c, AGX_RB_RT), 0x4000);
    CHECK_EQ(agx_rnd_buf_bytes(&c, AGX_RB_KQ_TA), AGX_KSM_QUEUE_BYTES);
    for (unsigned i = 0; i < 16; i++)
        rt[i] = i < 10 ? 0xdeadbeefu : i < 14 ? 0x44332211u : 7;
    agx_rnd_rt_check(rt, sizeof rt, 0xdeadbeefu, 0x44332211u, &res);
    CHECK_EQ(res.words, 16);
    CHECK_EQ(res.sentinel, 10);
    CHECK_EQ(res.clear, 4);
    CHECK_EQ(res.other, 2);
    CHECK_EQ(res.first[0], 0xdeadbeefu);
    agx_rnd_grow_decode(e, &g);
    CHECK_EQ(g.ctx, 9);
    CHECK_EQ(g.slot, 3);
    CHECK_EQ(g.counter, 2);
    CHECK_EQ(g.subpipe, 1);
    CHECK_EQ(g.halt, 0x2222222211111111ull);
    agx_rnd_grow_reply(&g, 1, pay);
    CHECK_EQ(r32(pay, 0), 1);
    CHECK_EQ(r32(pay, 4), 3);
    CHECK_EQ(r32(pay, 8), 9);
    CHECK_EQ(r64(pay, 20), 0x2222222211111111ull);
}

/* the analysis notes (not published): what a partial render needs besides lists 1-3: the UMA pool firmware state the TA / 3D records name (F:0x1e8d8 reads it at the TA
 * context-store completion) and a PM scene state buffer of its own (setupSceneState kext), not the page list */
TEST(render_spm_uma_state_and_scene_state)
{
    uint64_t val[AGX_RK_COUNT];
    uint8_t pms[0x4000], pml[0x4000], ta[AGX_TA_REC_BYTES], r3[AGX_3D_REC_BYTES];
    struct agx_rnd_lay l = lay();
    struct agx_rnd_cfg c;

    /* the hardware-proven defaults (fw-1-2 / fw-1-6): the TA record names the pool state, the scene state has its own buffer */
    agx_rnd_cfg_reset(&c);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK(val[AGX_RK_TA_R92E] != 0);
    CHECK_EQ(val[AGX_RK_D_PMLIST], l.gpu[AGX_RB_PML] + AGX_RND_PML_SS);
    /* knobs 0: nothing changes (records name no state, S2+0x28 and the three registers name the page list) */
    reset_legacy(&c);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_TA_R92E], 0);
    CHECK_EQ(val[AGX_RK_R3_21C8], 0);
    CHECK_EQ(val[AGX_RK_D_PMLIST], l.gpu[AGX_RB_PML] + 0x1000);
    memset(pms, 0xa5, sizeof pms);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_S2 + 0x28), l.gpu[AGX_RB_PML] + 0x1000);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + 0x6c), 0);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + AGX_RND_PM_UMACNT), 0);
    /* UMA_ST 1: the TA record only */
    agx_rnd_cfg_set(&c, AGX_RK_UMA_ST, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_TA_R92E], l.fw[AGX_RB_PMS] + AGX_RND_PM_UMAST);
    CHECK_EQ(val[AGX_RK_R3_21C8], 0);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x08), (uint32_t)val[AGX_RK_UMA_SLOT]);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x64), 1); /* SECRF: flush-pending preset */
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + 0x6c), l.fw[AGX_RB_PMS] + AGX_RND_PM_UMAST + AGX_RND_PM_UMACNT);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + 0x74), 0);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x7c), 0);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + AGX_RND_PM_UMACNT), ~0ull); /* never equals the firmware's completion count at +0x74 */
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST3 + 0x6c), 0);
    CHECK_EQ(agx_ksm_ta_record(val, l.gpu[AGX_RB_TA], ta), AGX_OK);
    CHECK_EQ(r64(ta, 0x92e), l.fw[AGX_RB_PMS] + AGX_RND_PM_UMAST);
    /* UMA_BIND (the research notes Q4): the Q4 pool state, the counter word starts at 0 */
    agx_rnd_cfg_set(&c, AGX_RK_UMA_BIND, 1);
    agx_rnd_cfg_set(&c, AGX_RK_UMA_PLIST, 0x100000000ull);
    agx_rnd_cfg_set(&c, AGX_RK_UMA_BLIST, 0x100100000ull);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x0c), 2);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x64), 0); /* the bind state keeps Apple's +0x64 = 0 */
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + 0x14), 0x100000000ull);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x1c), AGX_KSM_UMA_RING_ENTRIES);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x2c), AGX_KSM_UMA_PAGES);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + 0x30), 0x100100000ull);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x40), 0x400);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x80), 3);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + AGX_RND_PM_UMACNT), 0);
    agx_rnd_cfg_set(&c, AGX_RK_UMA_BIND, 0);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    /* UMA_ST 3: the 3D record too, its own state; a set knob wins; no pool slot = no state */
    agx_rnd_cfg_set(&c, AGX_RK_UMA_ST, 3);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_R3_21C8], l.fw[AGX_RB_PMS] + AGX_RND_PM_UMAST3);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST3 + 0x6c), l.fw[AGX_RB_PMS] + AGX_RND_PM_UMAST3 + AGX_RND_PM_UMACNT);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST3 + 0x64), 1); /* SECRF: the 3D stand-in too */
    /* SECRF off (UMA_ST bit 2): both stay 0 */
    agx_rnd_cfg_set(&c, AGX_RK_UMA_ST, 7);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST + 0x64), 0);
    CHECK_EQ(r32(pms, AGX_RND_PM_UMAST3 + 0x64), 0);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + 0x6c), l.fw[AGX_RB_PMS] + AGX_RND_PM_UMAST + AGX_RND_PM_UMACNT);
    agx_rnd_cfg_set(&c, AGX_RK_UMA_ST, 3);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_3d_record(val, l.gpu[AGX_RB_3D], r3), AGX_OK);
    CHECK_EQ(r64(r3, 0x21c8), l.fw[AGX_RB_PMS] + AGX_RND_PM_UMAST3);
    agx_rnd_cfg_set(&c, AGX_RK_TA_R92E, 0x1234);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_TA_R92E], 0x1234);
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_UMA_ST, 3);
    agx_rnd_cfg_set(&c, AGX_RK_UMA_SLOT, 0xffffffffull);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_TA_R92E], 0);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_UMAST + 0x6c), 0);
    /* PM_SS 1: S2+0x28 and the three registers name the scene state buffer; the page list (S1+0x28, PB descriptor) stays where it was */
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_PM_SS, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_D_PMLIST], l.gpu[AGX_RB_PML] + AGX_RND_PML_SS);
    CHECK_EQ(val[AGX_RK_D_PMLIST] & 0x3f, 0);
    CHECK_EQ(val[AGX_RK_D_PMLIST_TA], l.gpu[AGX_RB_PML] + AGX_RND_PML_SS);
    CHECK_EQ(val[AGX_RK_D_PMLIST_3D], agx_rnd_hw40(l.gpu[AGX_RB_PML] + AGX_RND_PML_SS));
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_S2 + 0x28), l.gpu[AGX_RB_PML] + AGX_RND_PML_SS);
    CHECK_EQ(r64(pms, AGX_RND_PM_S1 + 0x28), l.gpu[AGX_RB_PML] + 0x1000);
    CHECK_EQ(r32(pml, AGX_RND_PML_SS), 0);
    CHECK_EQ(r32(pml, 0x1000), (uint32_t)((l.gpu[AGX_RB_PMB]) >> 15));
}

/* the analysis notes (not published) round 2: TA_2CL = the macOS two-cluster TA set as one knob (cluster buffers inside a larger RTM buffer, segment control, reg 0x1c920);
 * default 0 changes nothing; a set knob wins */
TEST(render_ta_two_cluster_knob)
{
    uint64_t val[AGX_RK_COUNT];
    uint8_t rec[AGX_TA_REC_BYTES];
    struct agx_rnd_lay l = lay();
    struct agx_rnd_cfg c;
    unsigned n38;

    agx_rnd_cfg_reset(&c);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_R11C8], 0);
    CHECK_EQ(val[AGX_RK_RTM_D8], 1);
    CHECK_EQ(val[AGX_RK_D_T1C030] >> 63, 1);
    CHECK_EQ(agx_rnd_buf_bytes(&c, AGX_RB_RTM), 0x400000u); /* default since a parallel work stream-fixes (was 0x10000: too small for 1920x1080 and 3840x2160) */
    agx_rnd_cfg_set(&c, AGX_RK_RTM_BYTES, 0x10000); /* the old buffer is still one knob away */
    CHECK_EQ(agx_rnd_buf_bytes(&c, AGX_RB_RTM), 0x10000u);
    agx_rnd_cfg_reset(&c);
    CHECK_EQ(agx_ksm_ta_record(val, l.gpu[AGX_RB_TA], rec), AGX_OK);
    n38 = r16(rec, 0x38);
    agx_rnd_cfg_set(&c, AGX_RK_TA_2CL, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_R11C8], l.gpu[AGX_RB_RTM] + 0x10000);
    CHECK_EQ(val[AGX_RK_R11D0], 0); /* region B is empty for one layer: the kext stores 0 */
    CHECK_EQ(val[AGX_RK_R11E8], l.gpu[AGX_RB_RTM] + 0x20000);
    CHECK_EQ(val[AGX_RK_R11F0], l.gpu[AGX_RB_RTM] + 0x21000);
    CHECK_EQ(val[AGX_RK_R11F8], l.gpu[AGX_RB_RTM] + 0x22000);
    CHECK_EQ(val[AGX_RK_TA_XR0], 0x1c920);
    CHECK_EQ(val[AGX_RK_TA_XV0], l.gpu[AGX_RB_RTM] + 0x23000);
    CHECK_EQ(val[AGX_RK_RTM_D8], 0x200440);
    CHECK_EQ(val[AGX_RK_RTM_E0], 4);
    CHECK_EQ(val[AGX_RK_D_T1C030] >> 63, 1); /* bit 0 alone leaves accel+0x6b8 bit 21 as it was */
    CHECK_EQ(agx_rnd_buf_bytes(&c, AGX_RB_RTM), 0x400000u);
    CHECK_EQ(agx_ksm_ta_record(val, l.gpu[AGX_RB_TA], rec), AGX_OK);
    CHECK_EQ(r16(rec, 0x38), n38 + 1); /* the 0x1c920 entry joins the kick segment */
    CHECK_EQ(r16(rec, 0x3c), n38 + 4);
    agx_rnd_cfg_set(&c, AGX_RK_TA_2CL, 3);
    agx_rnd_cfg_set(&c, AGX_RK_R11E8, 0x7777000);
    agx_rnd_cfg_set(&c, AGX_RK_RTM_BYTES, 0x80000);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_R11E8], 0x7777000);
    CHECK_EQ(val[AGX_RK_D_T1C030] >> 63, 0);
    CHECK_EQ(agx_rnd_buf_bytes(&c, AGX_RB_RTM), 0x80000u);
}

/* ta-zero-report.md: the PB descriptor (halLoadPBDesc kext), reg 0x1c910, the firmware block list and the TA / 3D pair */
TEST(render_pm_descriptor_and_pair)
{
    uint64_t val[AGX_RK_COUNT], v;
    uint8_t pms[0x4000], pml[0x4000], rec[AGX_TA_REC_BYTES];
    struct agx_rnd_lay l = lay();
    struct agx_rnd_cfg c;
    static const uint32_t ring0[4] = {0, 0, 0, 0}, ringx[4] = {5, 6, 1, 1};
    uint32_t e[4] = {0, 0, 0, 0};
    unsigned n;
    const struct agx_rnd_ptrreg *pr;

    defaults(val);
    /* the 40-bit form: bit 42 -> bit 39 (kernel half), else + 0x7000000000 in 39 bits */
    CHECK_EQ(agx_rnd_hw40(0x7204801000ull), 0x6204801000ull); /* the old raw value: wrong VA */
    CHECK_EQ(agx_rnd_hw40(0x0204801000ull), 0x7204801000ull);
    CHECK_EQ(agx_rnd_hw40(0xfffffc21005dc000ull), 0xa1005dc000ull);
    CHECK_EQ(agx_rnd_pm_addr(val, 0x7204801000ull, 0xfffffc2000101000ull), 0x7204801000ull); /* default 0 = raw */
    CHECK_EQ(agx_rnd_hw_va(0x6204091000ull), 0x7204091000ull); /* ta0-2b: the field the TA ran with */
    CHECK_EQ(agx_rnd_hw_va(0x7204090000ull), 0x8204090000ull); /* ta0-2: gPM_0 fault VA with form 1 */
    val[AGX_RK_PM_VAFORM] = 1;
    CHECK_EQ(agx_rnd_pm_addr(val, 0x7204801000ull, 0xfffffc2000101000ull), 0x0204801000ull);
    val[AGX_RK_PM_VAFORM] = 2;
    CHECK_EQ(agx_rnd_pm_addr(val, 0x7204801000ull, 0xfffffc2000101000ull), 0xfffffc2000101000ull);
    val[AGX_RK_PM_VAFORM] = 0;
    /* descriptor: word 0 = a >> 4 & ~7 | valid, word 1 = bits 38:36 | bit 42 << 31 | count, words 2 / 3 = ring head / tail | wrap << 31 */
    agx_rnd_pbd_entry(0x0204801000ull, 16, ring0, e);
    CHECK_EQ(e[0], 0x20480100u);
    CHECK_EQ(e[1], 0x70000000u | 16);
    CHECK_EQ(e[2], 0);
    CHECK_EQ(e[3], 0);
    CHECK_EQ(agx_rnd_pbd_va(e), 0x7204801000ull);
    agx_rnd_pbd_entry(0xfffffc2000101000ull, 3, ringx, e);
    CHECK_EQ(agx_rnd_pbd_va(e), 0xa000101000ull);
    CHECK_EQ(e[0] & 1, 1u);
    CHECK_EQ(e[1] & 0x3fffff, 3u);
    CHECK_EQ(e[2], 5u);
    CHECK_EQ(e[3], 6u | 0x80000000u);
    /* reg 0x1c910 = 40-bit form of S2+0 | 1, S2+0 and S1+0x28 in the same form; firmware block list and cursors */
    reset_legacy(&c);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_D_PMDESC], agx_rnd_hw40(l.gpu[AGX_RB_PML]) | 1);
    CHECK_EQ(agx_rnd_hw_va(val[AGX_RK_D_PMDESC] & ~1ull), l.gpu[AGX_RB_PML]);
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_S1 + 0x28), l.gpu[AGX_RB_PML] + 0x1000);
    /* per-register PM-list forms (defaults: TA raw, 3D encoded) and the GTP buffer */
    CHECK_EQ(val[AGX_RK_D_PMLIST_TA], val[AGX_RK_D_PMLIST]);
    CHECK_EQ(val[AGX_RK_D_PMLIST_TA2], val[AGX_RK_D_PMLIST]);
    CHECK_EQ(val[AGX_RK_D_PMLIST_3D], agx_rnd_hw40(val[AGX_RK_D_PMLIST]));
    CHECK_EQ(val[AGX_RK_R1180], l.gpu[AGX_RB_RTM] + AGX_RND_GTP_OFF);
    CHECK_EQ(val[AGX_RK_R1188], l.gpu[AGX_RB_RTM] + AGX_RND_GTP_OFF); /* the kext's full GPU VA (kext-forms default) */
    CHECK_EQ(val[AGX_RK_R11A8], 0x1000); /* 2 mGPUs x 1 layer x 16 x 16 tiles x 8 bytes */
    CHECK_EQ(agx_rnd_hw40(r64(pms, AGX_RND_PM_S2 + 0x00)) | 1, val[AGX_RK_D_PMDESC]);
    CHECK_EQ(r32(pms, AGX_RND_PM_S1 + 0x38), AGX_RND_PM_RING);
    CHECK_EQ(r32(pms, AGX_RND_PM_S1 + 0x3c), 4); /* 4 blocks listed and consumed */
    CHECK_EQ(r32(pms, AGX_RND_PM_S1 + 0x34), 64);
    CHECK_EQ(r32(pms, AGX_RND_PM_S1 + 0x40), 0);
    CHECK_EQ(r64(pms, AGX_RND_PM_S1 + 0x44), l.fw[AGX_RB_PMS] + AGX_RND_PM_FWBL);
    CHECK_EQ(r64(pms, AGX_RND_PM_S1 + 0x4c), l.fw[AGX_RB_PMS] + AGX_RND_PM_CUR);
    CHECK_EQ(r32(pms, AGX_RND_PM_CUR + 4), r32(pms, AGX_RND_PM_S1 + 0x3c)); /* nothing pending for the firmware */
    CHECK_EQ(r32(pms, AGX_RND_PM_FWBL), (uint32_t)(l.gpu[AGX_RB_PMB] >> 15));
    val[AGX_RK_PM_FWBL] = 0;
    CHECK_EQ(agx_rnd_pm_fill(val, &l, pms, pml, sizeof pml), AGX_OK);
    CHECK_EQ(r64(pms, AGX_RND_PM_S1 + 0x4c), 0);
    CHECK_EQ(r32(pms, AGX_RND_PM_S1 + 0x38), 4);
    /* the TA record names its 3D kick (queue Q_3D, TS of the 3D entry) */
    CHECK_EQ(val[AGX_RK_TA_R79C], 2);
    CHECK_EQ(val[AGX_RK_TA_R7A8], 7);
    CHECK_EQ(agx_ksm_ta_record(val, l.gpu[AGX_RB_TA], rec), AGX_OK);
    CHECK_EQ(r32(rec, 0x79c), 2);
    CHECK_EQ(r64(rec, 0x7a8), 7);
    agx_rnd_cfg_set(&c, AGX_RK_TA_PAIR, 0);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_TA_R79C], 0);
    CHECK_EQ(val[AGX_RK_TA_R7A8], 0);
    /* the read-out helpers find list values */
    CHECK_EQ(agx_rnd_list_value(rec, 0, 0x1c910, 0, &v), 1);
    CHECK_EQ(v, agx_rnd_hw40(l.gpu[AGX_RB_PML]) | 1);
    CHECK_EQ(agx_rnd_list_value(rec, 0, 0x1c880, 1, &v), 1); /* second write of 0x1c880 */
    CHECK_EQ(agx_rnd_list_value(rec, 0, 0x1c880, 2, &v), 0);
    pr = agx_rnd_ptr_regs(&n);
    CHECK(n > 30);
    for (unsigned i = 0; i < n; i++)
        if (!pr[i].is3d)
            CHECK_EQ(agx_rnd_list_value(rec, 0, pr[i].reg, pr[i].nth, &v), 1);
}

TEST(render_field_table)
{
    uint64_t val[AGX_RK_COUNT];
    char row[512];
    unsigned n = agx_rnd_row_count(), cnt[256] = {0}, rows_u = 0, rows_h = 0, rows_p = 0, rows_c = 0;
    const char *path = getenv("AGX_RND_TSV");
    FILE *f = path ? fopen(path, "w") : NULL;
    char seen[AGX_RK_COUNT];

    defaults(val);
    memset(seen, 0, sizeof seen);
    CHECK(n > 250);
    if (f)
        fprintf(f, "section\toffset_or_reg\twidth_or_flag\tsource_in_kext\tlabel\tdefault_value\tknob\n");
    for (unsigned i = 0; i < n; i++) {
        char l = agx_rnd_row_label(i);

        CHECK(agx_rnd_row(i, val, row, sizeof row) > 0);
        CHECK(l == 'P' || l == 'H' || l == 'U' || l == 'C');
        cnt[(unsigned char)l]++;
        if (f)
            fprintf(f, "%s\n", row);
    }
    rows_u = cnt['U'];
    rows_h = cnt['H'];
    rows_p = cnt['P'];
    rows_c = cnt['C'];
    CHECK_EQ(rows_u + rows_h + rows_p + rows_c, n);
    if (f) {
        fprintf(f, "\n# knobs\nid\tname\tlabel\tdefault\ttext\n");
        for (unsigned i = 0; i < AGX_RK_COUNT; i++)
            fprintf(f, "%u\t%s\t%c\t0x%llx\t%s\n", i, agx_rnd_knob_name(i), agx_rnd_knob_label(i), (unsigned long long)(i < AGX_RK_NKNOB ? agx_rnd_knob_default(i) : val[i]), agx_rnd_knob_text(i));
        fclose(f);
    }
    unsigned ku = 0, kh = 0, kp = 0, kc = 0;

    for (unsigned i = 0; i < AGX_RK_NKNOB; i++) {
        char l = agx_rnd_knob_label(i);

        ku += l == 'U';
        kh += l == 'H';
        kp += l == 'P';
        kc += l == 'C';
    }
    if (path)
        printf("render rows: %u (P %u, C %u, H %u, U %u); knobs %u (P %u, C %u, H %u, U %u)\n", n, rows_p, rows_c, rows_h, rows_u, AGX_RK_NKNOB, kp, kc, kh, ku);
}

/* ---- replay container (agx_render_replay.c): synthetic container built here, no captured bytes ---- */
static void w32(uint8_t *b, size_t o, uint32_t v) { b[o] = (uint8_t)v; b[o + 1] = (uint8_t)(v >> 8); b[o + 2] = (uint8_t)(v >> 16); b[o + 3] = (uint8_t)(v >> 24); }
static void w64(uint8_t *b, size_t o, uint64_t v) { w32(b, o, (uint32_t)v); w32(b, o + 4, (uint32_t)(v >> 32)); }

/* 4 segments: 0 low-heap stream 0x18000 (data page: u32 pair to 0x58000), 1 low-heap state 0x58000 (zero), 2 data heap 0x100_00118000 (q64 to itself, ESL pair to seg 3, ESL pair to nowhere),
 * 3 render target 0x100_00080000 (no data); user block with q64 words to seg 0, seg 1 + 0x980 and an unmapped address */
#define RPL_REC 0x9d0u
static size_t rpl_build(uint8_t *f, size_t cap)
{
    const uint32_t nseg = 4, nrel = 7, seg_off = 0x40, rel_off = seg_off + nseg * 32, rec_off = rel_off + nrel * 24, d0 = 0x1000, d2 = 0x2000, total = 0x3000;
    static const uint8_t esl_a[16] = {0x2c, 0x80, 0x02, 0x00, 0x00, 0x00, 0x8c, 0x00, 0x3c, 0x80, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00}; /* the pair opcodes + agx_esl_patch_va_pair of 0x10000118000: an address encoding, reproducible */

    memset(f, 0, cap);
    memcpy(f, "AGXRPL01", 8);
    w32(f, 8, 1); w32(f, 0x10, nseg); w32(f, 0x14, nrel); w32(f, 0x18, rec_off); w32(f, 0x1c, RPL_REC); w32(f, 0x20, seg_off); w32(f, 0x24, rel_off); w32(f, 0x28, total);
    /* seg: gpu, size, data_off, data_len, data_start, kind, call */
    uint8_t *s = f + seg_off;
    w64(s, 0, 0x18000); w32(s, 8, 0x8000); w32(s, 12, d0); w32(s, 16, 0x1000); w32(s, 20, 0); w32(s, 24, 0); w32(s, 28, 36);
    s += 32; w64(s, 0, 0x58000); w32(s, 8, 0x8000); w32(s, 24, 1); w32(s, 28, 50);
    s += 32; w64(s, 0, 0x10000118000ull); w32(s, 8, 0x8000); w32(s, 12, d2); w32(s, 16, 0x1000); w32(s, 20, 0); w32(s, 24, 0); w32(s, 28, 40);
    s += 32; w64(s, 0, 0x10000080000ull); w32(s, 8, 0x8000); w32(s, 24, 2); w32(s, 28, 27);
    /* rel: seg, off, kind, pad, target */
    uint8_t *x = f + rel_off;
#define REL(sg, o, k, t) do { w32(x, 0, sg); w32(x, 4, o); w32(x, 8, k); w64(x, 16, t); x += 24; } while (0)
    REL(0, 4, AGX_RPL_REL_U32, 0x58000);
    REL(2, 0x20, AGX_RPL_REL_Q64, 0x10000118168ull);
    REL(2, 0x40, AGX_RPL_REL_ESL, 0x10000118000ull); /* points into its own segment */
    REL(2, 0x60, AGX_RPL_REL_ESL, 0x10000040320ull); /* target in no segment */
    REL(AGX_RPL_REC_SEG, 0, AGX_RPL_REL_Q64, 0x18000);
    REL(AGX_RPL_REC_SEG, 0x60, AGX_RPL_REL_Q64, 0x58980);
    REL(AGX_RPL_REC_SEG, 0x398, AGX_RPL_REL_Q64, 0x10000118400ull);
#undef REL
    w64(f, rec_off + 0, 0x18000); w64(f, rec_off + 0x60, 0x58980); w64(f, rec_off + 0x398, 0x10000118400ull);
    w32(f, d0 + 4, 0x58000);
    w32(f, d0 + 0, 0x600);
    w64(f, d2 + 0x20, 0x10000118168ull);
    memcpy(f + d2 + 0x40, esl_a, 16);
    memcpy(f + d2 + 0x60, esl_a, 16);
    w32(f, d2 + 0x60 + 1, 0x80); /* keep the second pair a valid pair that decodes to 0x100_00118000, but the site says 0x10000040320 -> refused as bad only if it decodes differently */
    return total;
}

TEST(replay_esl_pair)
{
    uint8_t a[16] = {0x2c, 0x80, 0x02, 0x00, 0x00, 0x00, 0x8c, 0x00, 0x3c, 0x80, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00}, b[16];
    static const uint8_t blk2[16] = {0x2c, 0xa0, 0x42, 0x00, 0x0c, 0x00, 0x20, 0x00, 0x3c, 0x80, 0x42, 0x00, 0x04, 0x00, 0x00, 0x00}; /* r_clear: driver table + 0x320, b2 = 0x42 */

    CHECK_EQ(agx_esl_pair_get(a), 0x10000118000ull);
    CHECK_EQ(agx_esl_pair_get(blk2), 0x10000040320ull);
    memcpy(b, a, 16);
    agx_esl_pair_set(b, 0x10000118000ull);
    CHECK(memcmp(b, a, 16) == 0);
    memcpy(b, blk2, 16);
    agx_esl_pair_set(b, 0x10000040320ull);
    CHECK(memcmp(b, blk2, 16) == 0);
    agx_esl_pair_set(b, 0x7204123456ull);
    CHECK_EQ(agx_esl_pair_get(b), 0x7204123456ull);
    CHECK_EQ(b[0], 0x2c);
    CHECK_EQ(b[2], 0x42); /* op and b2 kept */
    CHECK_EQ(b[8], 0x3c);
    agx_esl_pair_set(b, 0x1ffffffffffull);
    CHECK_EQ(agx_esl_pair_get(b), 0x1ffffffffffull);
}

TEST(replay_container)
{
    static uint8_t f[0x4000], stage[0x20000], rec[RPL_REC];
    struct agx_rpl r;
    struct agx_rpl_stats st;
    uint64_t dst[4];
    uint32_t off[4], total;
    size_t n = rpl_build(f, sizeof f);

    CHECK_EQ(agx_rpl_open(&r, f, n), AGX_OK);
    CHECK_EQ(r.nseg, 4);
    CHECK_EQ(r.nrel, 7);
    /* identity */
    CHECK_EQ(agx_rpl_plan(&r, 0, 0, dst, off, &total), AGX_OK);
    CHECK_EQ(dst[0], 0x18000);
    CHECK_EQ(dst[2], 0x10000118000ull);
    CHECK_EQ(total, 4 * 0x8000);
    CHECK_EQ(agx_rpl_apply(&r, dst, off, stage, rec, &st), AGX_OK);
    CHECK_EQ(st.unresolved, 1);
    CHECK_EQ(st.relocs, 6);
    CHECK_EQ(st.bad, 0);
    CHECK_EQ(r64(rec, 0), 0x18000);
    CHECK_EQ(r32(stage + off[0], 4), 0x58000);
    CHECK_EQ(r64(stage + off[2], 0x20), 0x10000118168ull);
    CHECK_EQ(agx_esl_pair_get(stage + off[2] + 0x40), 0x10000118000ull);
    /* rebase: each class moves by one constant (captured distances kept): low heap from 16 MiB, the rest from 0x7300000000 */
    CHECK_EQ(agx_rpl_plan(&r, 0x1000000, 0x7300000000ull, dst, off, &total), AGX_OK);
    CHECK_EQ(dst[0], 0x1000000);
    CHECK_EQ(dst[1], 0x1040000);
    CHECK_EQ(dst[2], 0x7300098000ull);
    CHECK_EQ(dst[3], 0x7300000000ull);
    CHECK_EQ(agx_rpl_apply(&r, dst, off, stage, rec, &st), AGX_OK);
    CHECK_EQ(r64(rec, 0), 0x1000000);
    CHECK_EQ(r64(rec, 0x60), 0x1040980);
    CHECK_EQ(r64(rec, 0x398), 0x7300098400ull);
    CHECK_EQ(r32(stage + off[0], 4), 0x1040000);
    CHECK_EQ(r32(stage + off[0], 0), 0x600); /* data around the site untouched */
    CHECK_EQ(r64(stage + off[2], 0x20), 0x7300098168ull);
    CHECK_EQ(agx_esl_pair_get(stage + off[2] + 0x40), 0x7300098000ull);
    CHECK_EQ(st.relocs, 6);
    /* the zero fill is zero, the second ESL site (target in no segment) stays as it was */
    CHECK_EQ(r64(stage + off[1], 0), 0);
    CHECK_EQ(agx_esl_pair_get(stage + off[2] + 0x60), 0x10000118000ull);
    /* a low-heap base that pushes the u32 sites past 4 GiB is refused in plan */
    CHECK_EQ(agx_rpl_plan(&r, 0xffff0000ull, 0, dst, off, &total), AGX_EINVAL);
    /* corrupt containers */
    f[0] = 'X';
    CHECK_EQ(agx_rpl_open(&r, f, n), AGX_EINVAL);
    f[0] = 'A';
    CHECK_EQ(agx_rpl_open(&r, f, n - 1), AGX_EINVAL);
    CHECK_EQ(agx_rpl_open(&r, f, 0x20), AGX_EINVAL);
    w32(f, 0x14, 100000); /* nrel too big */
    CHECK_EQ(agx_rpl_open(&r, f, n), AGX_EINVAL);
    w32(f, 0x14, 7);
    w32(f, 0x40 + 8, 0x1234); /* mapped size not page aligned */
    CHECK_EQ(agx_rpl_open(&r, f, n), AGX_EINVAL);
    w32(f, 0x40 + 8, 0x8000);
    CHECK_EQ(agx_rpl_open(&r, f, n), AGX_OK);
    /* an ESL site whose bytes do not decode to the recorded target is refused */
    f[0x2000 + 0x40 + 1] = 0x81;
    CHECK_EQ(agx_rpl_open(&r, f, n), AGX_OK);
    CHECK_EQ(agx_rpl_plan(&r, 0, 0, dst, off, &total), AGX_OK);
    CHECK_EQ(agx_rpl_apply(&r, dst, off, stage, rec, &st), AGX_EINVAL);
    CHECK_EQ(st.bad, 1);
}

TEST(replay_knobs_and_mirror)
{
    static uint8_t rec[RPL_REC], r3d[0x2240];
    struct agx_rnd_cfg c;
    uint64_t val[AGX_RK_COUNT];
    struct agx_rnd_lay l = lay();

    memset(rec, 0, sizeof rec);
    w64(rec, 0x000, 0x18000);
    w64(rec, 0x060, 0x68980);
    w64(rec, 0x068, 0x680c0);
    w64(rec, 0x0b8, 0x003a0012006b0003ull);
    w32(rec, 0x0c0, 1);
    w64(rec, 0x168, 0x54b);
    w64(rec, 0x228, 0x68000);
    w32(rec, 0x230, 1);
    w64(rec, 0x238, 0x1c);
    w64(rec, 0x2d0 + 0xc8, 0x10000138400ull);
    w64(rec, 0x2d0 + 0xd8, 0x10000138580ull);
    w64(rec, 0x2d0 + 0x1c0, 0x10c000);
    w64(rec, 0x2d0 + 0x1c8, 0x2500000032ull);
    w64(rec, 0x2d0 + 0x1d8, 0x10000250000ull);
    w64(rec, 0x2d0 + 0x2a8, 0x104054b);
    w64(rec, 0x2d0 + 0xe0, 0x10000148000ull);
    w64(rec, 0x2d0 + 0xe8, 0x100002a0000ull);
    w32(rec, 0x890, 32);
    w32(rec, 0x894, 32);
    reset_legacy(&c);
    CHECK(agx_rpl_knobs(rec, sizeof rec, &c) > 70);
    CHECK_EQ(agx_rpl_knobs(rec, 0x100, &c), 0);
    CHECK_EQ(c.v[AGX_RK_U0], 0x18000);
    CHECK_EQ(c.v[AGX_RK_U17], 0x003a0012006b0003ull);
    CHECK_EQ(c.v[AGX_RK_U18], 1);
    CHECK_EQ(c.v[AGX_RK_C_C8], 0x10000138400ull);
    CHECK_EQ(c.v[AGX_RK_C_1C0], 0x10c000);
    CHECK_EQ(c.v[AGX_RK_RT_W], 0x32);
    CHECK_EQ(c.v[AGX_RK_RT_H], 0x25);
    CHECK_EQ(c.v[AGX_RK_TILE_W], 32);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_D_T1C950], 0x68000ull | 1ull << 50);
    CHECK_EQ(val[AGX_RK_C_1D8], 0x10000250000ull);
    /* mirror: the scissor / depth-bias words swap places (rec+0x2d0+0xe8 -> record +0x1d20, +0xe0 -> +0x1d30) */
    memset(r3d, 0, sizeof r3d);
    agx_rpl_mirror(rec, sizeof rec, r3d);
    CHECK_EQ(r64(r3d, 0x1d20), 0x100002a0000ull);
    CHECK_EQ(r64(r3d, 0x1d30), 0x10000148000ull);
    CHECK_EQ(r64(r3d, 0x1f7c), 0x10000138400ull);
    CHECK_EQ(r64(r3d, 0x1f40), 0x10c000);
    agx_rpl_mirror(rec, 0x10, r3d); /* too short: nothing written, no crash */
    /* the defaults after the capture: no scissor arrays in the TA words, the context-switch words as macOS sets them, size from the render target knobs */
    defaults(val);
    CHECK_EQ(val[AGX_RK_U50], 0);
    CHECK_EQ(val[AGX_RK_C_3B0], 0);
    CHECK_EQ(val[AGX_RK_U0C], AGX_RND_R6_BASE + 0x100000ull * (AGX_RB_CSW + 1) + 0x980);
    CHECK_EQ(val[AGX_RK_C_1C8], 0x4000000040ull);
    CHECK_EQ(val[AGX_RK_C_1C0], 0x10c000);
    CHECK_EQ(val[AGX_RK_TA_R876], 0xffffffffull);
    CHECK_EQ(agx_rnd_knob_label(AGX_RK_U17), 'C');
}

/* optional: AGX_RPL_FILE=<container from tools/agxcap/gen_replay.py> runs the real captured pass through open / plan / apply (identity and rebase) and the knob fill */
TEST(replay_real_file)
{
    const char *path = getenv("AGX_RPL_FILE");
    FILE *f = path ? fopen(path, "rb") : NULL;
    static uint8_t img[0x200000], rec[0x9d0];
    static uint8_t *stage;
    struct agx_rpl r;
    struct agx_rpl_stats st;
    uint64_t dst[64];
    uint32_t off[64], total;
    struct agx_rnd_cfg c;
    size_t n;

    CHECK(path == NULL || f != NULL); /* unset: nothing to do */
    if (!f)
        return;
    n = fread(img, 1, sizeof img, f);
    fclose(f);
    CHECK_EQ(agx_rpl_open(&r, img, n), AGX_OK);
    CHECK(r.nseg < 64);
    CHECK_EQ(agx_rpl_plan(&r, 0, 0, dst, off, &total), AGX_OK);
    stage = malloc(total);
    CHECK(stage != NULL);
    CHECK_EQ(agx_rpl_apply(&r, dst, off, stage, rec, &st), AGX_OK);
    CHECK_EQ(st.bad, 0);
    CHECK(memcmp(rec, agx_rpl_rec(&r), sizeof rec) == 0); /* identity leaves the block as captured */
    printf("replay %s: %u segments, %u sites relocated (identity), %u unresolved, staging %u bytes\n", path, r.nseg, st.relocs, st.unresolved, total);
    CHECK_EQ(agx_rpl_plan(&r, 0x2000000, AGX_RND_RPL_HI, dst, off, &total), AGX_OK); /* the mode-2 placement */
    CHECK_EQ(agx_rpl_apply(&r, dst, off, stage, rec, &st), AGX_OK);
    CHECK_EQ(st.bad, 0);
    for (unsigned i = 0; i < r.nrel; i++) { /* clear-nothing-report.md: every shifted site decodes to its new target (r_clear: 2 vdm6 + 4 sh4) */
        struct agx_rpl_rel x;
        struct agx_rpl_seg g, t;
        unsigned ti = 0;

        agx_rpl_rel_get(&r, i, &x);
        if (x.kind != AGX_RPL_REL_SH4 && x.kind != AGX_RPL_REL_VDM6)
            continue;
        for (unsigned k = 0; k < r.nseg; k++) {
            agx_rpl_seg_get(&r, k, &t);
            if (x.target >= t.gpu && x.target - t.gpu < t.size)
                ti = k;
        }
        agx_rpl_seg_get(&r, ti, &t);
        agx_rpl_seg_get(&r, x.seg, &g);
        if (x.kind == AGX_RPL_REL_SH4)
            CHECK_EQ((r64(stage, off[x.seg] + x.off) & AGX_RPL_SH4_MASK) << 4, dst[ti] + (x.target - t.gpu));
        else
            CHECK_EQ(agx_rpl_vdm6_get(stage + off[x.seg] + x.off), dst[ti] + (x.target - t.gpu));
    }
    printf("replay rebase: %u sites relocated, %u unresolved, VDM stream rec+0 = 0x%llx\n", st.relocs, st.unresolved, (unsigned long long)r64(rec, 0));
    reset_legacy(&c);
    printf("replay knobs set from the user block: %u\n", agx_rpl_knobs(rec, sizeof rec, &c));
    free(stage);
}

/* Triangle pieces (tools/agxtri/mkpieces.py): AGX_TRI_DIR=<dir> AGX_TRI_SET=tri_t0,tri_usc,tri_pipe merges the pieces like `render 11 6` (agx_rpl_append), then every
 * relocation site of the merged container must decode to its new target in identity placement (bytes unchanged) and in both rebased placements (USC heap at 2^40, one
 * constant per class), the user block must still hold the captured size, and the merge must not change segments or data of any piece. Prints the site table summary. */
static uint64_t site_get(const struct agx_rpl_rel *x, const uint8_t *p, uint64_t orig_word)
{
    switch (x->kind) {
    case AGX_RPL_REL_ESL: return agx_esl_pair_get(p);
    case AGX_RPL_REL_SH4: return (r64(p, 0) & AGX_RPL_SH4_MASK) << 4;
    case AGX_RPL_REL_VDM6: return agx_rpl_vdm6_get(p);
    case AGX_RPL_REL_SHDR: return agx_rpl_shdr_get(p);
    case AGX_RPL_REL_JMP: return agx_rpl_jmp_get(p);
    case AGX_RPL_REL_U32: return r32(p, 0);
    default: return r64(p, 0) - orig_word + x->target; /* q64 keeps the bits around the address */
    }
}

TEST(tri_pieces_merge_and_every_site_relocates)
{
    const char *dir = getenv("AGX_TRI_DIR"), *set = getenv("AGX_TRI_SET");
    static uint8_t buf[0x100000], piece[0x100000], rec[0x9d0];
    static uint8_t stage[0x1000000];
    char names[256], *tok, *save = NULL, path[512];
    size_t len = 0;
    unsigned npieces = 0, kinds[8] = {0};
    struct agx_rpl r;

    if (!dir || !set) { /* optional: needs the staged pieces */
        CHECK(1);
        return;
    }
    snprintf(names, sizeof names, "%s", set);
    for (tok = strtok_r(names, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        FILE *f;
        size_t n;

        snprintf(path, sizeof path, "%s/%s.rpl", dir, tok);
        f = fopen(path, "rb");
        CHECK(f != NULL);
        if (!f)
            return;
        if (npieces == 0) {
            len = fread(buf, 1, sizeof buf, f);
            CHECK_EQ(agx_rpl_open(&r, buf, len), AGX_OK);
        } else {
            n = fread(piece, 1, sizeof piece, f);
            CHECK_EQ(agx_rpl_append(buf, sizeof buf, &len, piece, n), AGX_OK);
            /* the same piece twice overlaps: refused, nothing changed */
            CHECK_EQ(agx_rpl_append(buf, sizeof buf, &len, piece, n), AGX_EINVAL);
        }
        fclose(f);
        npieces++;
    }
    CHECK_EQ(agx_rpl_open(&r, buf, len), AGX_OK);
    {
        uint64_t dst[64];
        uint32_t off[64], total;
        struct agx_rpl_stats st;
        unsigned bases[3][2] = {{0, 0}, {1, 1}, {1, 1}};

        CHECK(r.nseg < 64);
        for (unsigned pass = 0; pass < 2; pass++) {
            CHECK_EQ(agx_rpl_plan(&r, pass ? 0x2000000 : 0, pass ? AGX_RND_RPL_HI : 0, dst, off, &total), AGX_OK);
            CHECK(total <= sizeof stage);
            CHECK_EQ(agx_rpl_apply(&r, dst, off, stage, rec, &st), AGX_OK);
            CHECK_EQ(st.bad, 0);
            CHECK_EQ(st.unresolved, 0); /* every site finds its segment now that the heap pieces are merged */
            CHECK_EQ(st.relocs, r.nrel);
            for (unsigned i = 0; i < r.nrel; i++) {
                struct agx_rpl_rel x;
                struct agx_rpl_seg t;
                uint64_t want, got, orig = 0;
                unsigned ti = r.nseg;
                const uint8_t *site, *osite;

                agx_rpl_rel_get(&r, i, &x);
                for (unsigned k = 0; k < r.nseg; k++) {
                    agx_rpl_seg_get(&r, k, &t);
                    if (x.target >= t.gpu && x.target - t.gpu < t.size)
                        ti = k;
                }
                CHECK(ti < r.nseg);
                agx_rpl_seg_get(&r, ti, &t);
                want = dst[ti] + (x.target - t.gpu);
                site = x.seg == AGX_RPL_REC_SEG ? rec + x.off : stage + off[x.seg] + x.off;
                if (x.seg == AGX_RPL_REC_SEG) {
                    osite = agx_rpl_rec(&r) + x.off;
                } else {
                    struct agx_rpl_seg g;

                    agx_rpl_seg_get(&r, x.seg, &g);
                    osite = r.img + g.data_off + (x.off - g.data_start);
                }
                orig = r64(osite, 0);
                got = site_get(&x, site, orig);
                if (x.kind == AGX_RPL_REL_Q64)
                    CHECK_EQ(r64(site, 0), orig - x.target + want);
                else
                    CHECK_EQ(got, want);
                if (!pass)
                    CHECK(memcmp(site, osite, x.kind == AGX_RPL_REL_U32 ? 4 : 8) == 0); /* identity leaves every site as captured */
                kinds[x.kind]++;
                if (pass && ti < r.nseg && t.gpu == 0x10000000000ull)
                    CHECK_EQ(dst[ti], 0x10000000000ull); /* the USC heap stays at 2^40 */
            }
            if (pass) { /* one constant per class: captured distances between all segments of a class are kept; 2^40 heap and VA-0 table stay */
                unsigned ref[2] = {r.nseg, r.nseg};

                for (unsigned a = 0; a < r.nseg; a++) {
                    struct agx_rpl_seg g0, g1;
                    unsigned c;

                    agx_rpl_seg_get(&r, a, &g1);
                    c = g1.gpu >= (1ull << 32);
                    if (g1.gpu == 0x10000000000ull || g1.gpu < AGX_RPL_PIN_LOW) {
                        CHECK_EQ(dst[a], g1.gpu);
                        continue;
                    }
                    if (ref[c] == r.nseg)
                        ref[c] = a;
                    agx_rpl_seg_get(&r, ref[c], &g0);
                    CHECK_EQ(dst[a] - dst[ref[c]], g1.gpu - g0.gpu);
                }
            }
        }
        (void)bases;
    }
    /* user block: the target width (64 for the triangle sets; AGX_TRI_W for the gate 12 sets of other sizes: g12_scis48 256, g12_tri50 50) */
    CHECK_EQ(r64(agx_rpl_rec(&r), 0x498) & 0xffffffffu, getenv("AGX_TRI_W") ? (uint64_t)strtoul(getenv("AGX_TRI_W"), NULL, 0) : 64u);
    printf("tri pieces %s: %u pieces merged, %u segments, %u sites (q64 %u esl %u u32 %u sh4 %u vdm6 %u shdr %u jmp %u), %zu bytes; identity + rebase check ok, 0 unresolved\n", set, npieces,
           r.nseg, r.nrel, kinds[0], kinds[1], kinds[2], kinds[3], kinds[4], kinds[5], kinds[6], len);
}

/* the merge itself (synthetic): sites into the piece resolve, overlap and user blocks are refused */
TEST(rpl_append_synthetic)
{
    static uint8_t a[0x4000], p[0x2000];
    size_t alen, plen;
    struct agx_rpl r;

    memset(a, 0, sizeof a);
    memset(p, 0, sizeof p);
    /* base: 1 segment (0x18000, 0x1000 data page at 0x100), 0 sites, rec_len 0x9d0? keep rec 0: agx_rpl_open allows it */
    memcpy(a, "AGXRPL01", 8);
    w32(a, 8, 1); w32(a, 0x10, 1); w32(a, 0x14, 0); w32(a, 0x18, 0x40 + 32); w32(a, 0x1c, 0); w32(a, 0x20, 0x40); w32(a, 0x24, 0x40 + 32);
    w64(a, 0x40, 0x18000); w32(a, 0x48, 0x1000); w32(a, 0x4c, 0x100); w32(a, 0x50, 0x1000); w32(a, 0x54, 0); w32(a, 0x58, 0); w32(a, 0x5c, 7);
    alen = 0x1100;
    w32(a, 0x28, (uint32_t)alen);
    a[0x100] = 0xaa;
    memcpy(p, "AGXRPL01", 8);
    w32(p, 8, 1); w32(p, 0x10, 1); w32(p, 0x14, 0); w32(p, 0x18, 0x40 + 32); w32(p, 0x1c, 0); w32(p, 0x20, 0x40); w32(p, 0x24, 0x40 + 32);
    w64(p, 0x40, 0x10000090000ull); w32(p, 0x48, 0x2000); w32(p, 0x4c, 0x100); w32(p, 0x50, 0x1000); w32(p, 0x54, 0); w32(p, 0x58, 3); w32(p, 0x5c, 9);
    plen = 0x1100;
    w32(p, 0x28, (uint32_t)plen);
    p[0x100] = 0xbb;
    CHECK_EQ(agx_rpl_append(a, sizeof a, &alen, p, plen), AGX_OK);
    CHECK_EQ(agx_rpl_open(&r, a, alen), AGX_OK);
    CHECK_EQ(r.nseg, 2u);
    {
        struct agx_rpl_seg s;

        agx_rpl_seg_get(&r, 1, &s);
        CHECK_EQ(s.gpu, 0x10000090000ull);
        CHECK_EQ(s.kind, 3u);
        CHECK_EQ(a[s.data_off], 0xbb);
        agx_rpl_seg_get(&r, 0, &s);
        CHECK_EQ(a[s.data_off], 0xaa);
    }
    CHECK_EQ(agx_rpl_append(a, sizeof a, &alen, p, plen), AGX_EINVAL); /* overlap */
    {
        size_t small = alen;

        w64(p, 0x40, 0x10000100000ull);
        CHECK_EQ(agx_rpl_append(a, alen + 0x100, &small, p, plen), AGX_EINVAL); /* no room */
        CHECK_EQ(small, alen);
        w32(p, 0x1c, 8); /* a piece with a user block */
        CHECK_EQ(agx_rpl_append(a, sizeof a, &small, p, plen), AGX_EINVAL);
    }
}

/* clear-nothing-report.md: shifted relocation forms, the macOS pre-pass tag plane, the tag verdict, the memory-change scan, hand-set knobs over replay knobs */
TEST(clear_nothing_helpers)
{
    static uint8_t b[0x8000], h8[16], cmd[16] = {0x40, 0, 0, 1, 0, 0x4a, 0, 0};
    uint32_t h[0x80], rng[4][2];
    unsigned n = 0;
    struct agx_rnd_tag_res t;
    struct agx_rnd_cfg c;
    static uint8_t rec[RPL_REC];

    CHECK_EQ(agx_rpl_vdm6_get(cmd), 0x10000128000ull); /* r_clear stream +0x48: 0x01000040 0x00004a00 */
    agx_rpl_vdm6_set(cmd, AGX_RND_RPL_HI + 0x80100);
    CHECK_EQ(agx_rpl_vdm6_get(cmd), AGX_RND_RPL_HI + 0x80100);
    CHECK_EQ(cmd[3], 1); /* the flag byte of the word stays */
    w64(h8, 0, 0x8000001000008000ull); /* attachment +0x28 */
    CHECK_EQ((r64(h8, 0) & AGX_RPL_SH4_MASK) << 4, 0x10000080000ull);
    agx_rnd_rt_prefill(b, sizeof b, 0x4000, 0xdeadbeef, 1);
    CHECK_EQ(r32(b, 0), 0xdeadbeef);
    CHECK_EQ(r32(b, 0x3ffc), 0xdeadbeef);
    CHECK_EQ(b[0x4000], 0x7f);
    CHECK_EQ(b[0x407f], 0x7f);
    CHECK_EQ(b[0x4080], 0);
    agx_rnd_tag_check(b + 0x4000, 0x80, &t);
    CHECK_EQ(t.t7f, 0x80);
    agx_rnd_rt_prefill(b, sizeof b, 0x4000, 0xdeadbeef, 0);
    CHECK_EQ(r32(b, 0x4000), 0xdeadbeef);
    agx_rnd_snap(b, sizeof b, h);
    CHECK_EQ(agx_rnd_snap_diff(b, sizeof b, h, rng, 4, &n), 0);
    CHECK_EQ(n, 0);
    for (unsigned k = 0; k < 16; k++) { /* the macOS clear: 32 bytes of colour per 1 KiB block, 128 tag bytes 0x03 */
        w32(b, k * 0x400, 0x44332211);
    }
    memset(b + 0x4000, 3, 0x80);
    CHECK_EQ(agx_rnd_snap_diff(b, sizeof b, h, rng, 4, &n), 17);
    CHECK_EQ(n, 4);
    CHECK_EQ(rng[0][0], 0);
    CHECK_EQ(rng[0][1], 0x100);
    CHECK_EQ(rng[1][0], 0x400);
    agx_rnd_tag_check(b + 0x4000, 0x80, &t);
    CHECK_EQ(t.t03, 0x80);
    CHECK_EQ(t.first[0], 3);
    reset_legacy_nonforms(&c); /* RPL_KEEP logic lives in agx_rnd_replay; here only: the replay knob table does not touch the PM / GTP / binding knobs */
    memset(rec, 0xff, sizeof rec);
    (void)agx_rpl_knobs(rec, sizeof rec, &c);
    CHECK(!c.set[AGX_RK_PML_F_TA] && !c.set[AGX_RK_PML_F_TA2] && !c.set[AGX_RK_PML_F_3D] && !c.set[AGX_RK_GTP] && !c.set[AGX_RK_PB_BIND] && !c.set[AGX_RK_PM_VAFORM]);
    CHECK(!c.set[AGX_RK_SKIP_TA] && !c.set[AGX_RK_SKIP_3D] && !c.set[AGX_RK_RT_SENTINEL]);
    reset_legacy(&c); /* RPL_KEEP: a hand-set user knob keeps its value, the others come from the block */
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_U0, 0x1234), AGX_OK);
    (void)agx_rpl_knobs_keep(rec, sizeof rec, &c, 1);
    CHECK_EQ(c.v[AGX_RK_U0], 0x1234);
    CHECK_EQ(c.v[AGX_RK_U2], 0xffffffffffffffffull);
    (void)agx_rpl_knobs_keep(rec, sizeof rec, &c, 0);
    CHECK_EQ(c.v[AGX_RK_U0], 0xffffffffffffffffull);
}

/* LAYERED5 (kext kext and kext, user flag byte rec + 0x820 bit 0 = R3+0x8c5 = R+0x1176 as b9102c:1353-1355; Apple's layered records
 * g8_layer_vs_rgba32f / g8_layer_vs_rgba8 / g9_layer_vs_level1 have rec + 0x898 = 8 / 4 / 8 and rec + 0x820 = 1): the 3D word 0x10038 carries `1 < layers` in bit 0, the TA word 0x10168
 * carries | 0x4000 | 0x2000 for a layered pass with the flag (0x1000 without); one layer stays as before */
TEST(layered_pass_words_10038_bit0_and_10168_follow_the_kext)
{
    static uint8_t rec[0x9d0];
    uint64_t val[AGX_RK_COUNT];
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();

    memset(rec, 0, sizeof rec);
    w32(rec, 0x890, 32);
    w32(rec, 0x894, 32);
    w32(rec, 0x898, 8);
    w32(rec, 0x820, 1);
    reset_legacy(&c);
    (void)agx_rpl_knobs(rec, sizeof rec, &c);
    CHECK_EQ(c.v[AGX_RK_K3_10038], 0x10281);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_D_T10168], (7u | 0x8000u | 0x4000u | 0x2000u));
    w32(rec, 0x820, 0);                                  /* no flag: 0x1000, bit 16 clear */
    reset_legacy(&c);
    (void)agx_rpl_knobs(rec, sizeof rec, &c);
    CHECK_EQ(c.v[AGX_RK_K3_10038], 0x281);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_D_T10168], (7u | 0x8000u | 0x4000u | 0x1000u));
    {   /* the records that go to the firmware carry the words (the 3D list-0 value of 0x10038, the TA list-0 value of 0x1c9e8 = 0x10168 & 0x47ff) */
        static uint8_t r3[AGX_3D_REC_BYTES], rt[AGX_TA_REC_BYTES];
        uint64_t v;

        w32(rec, 0x898, 8);
        w32(rec, 0x820, 1);
        reset_legacy(&c);
        (void)agx_rpl_knobs(rec, sizeof rec, &c);
        CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
        CHECK_EQ(agx_ksm_3d_record(val, AGX_RND_R6_BASE + 0x600000, r3), AGX_OK);
        CHECK_EQ(agx_rnd_list_value(r3, 1, 0x10038, 0, &v), 1);
        CHECK_EQ(v, 0x10281);
        CHECK_EQ(agx_ksm_ta_record(val, AGX_RND_R6_BASE + 0x600000, rt), AGX_OK);
        CHECK_EQ(agx_rnd_list_value(rt, 0, 0x1c9e8, 0, &v), 1);
        CHECK_EQ(v, 0x4007);
    }
    w32(rec, 0x898, 1);                                  /* one layer (every other captured record): unchanged */
    w32(rec, 0x820, 1);
    reset_legacy(&c);
    (void)agx_rpl_knobs(rec, sizeof rec, &c);
    CHECK_EQ(c.v[AGX_RK_K3_10038], 0x10280);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_D_T10168], 0x8000);
}

/* render-recipe-report.md: the built clear. unorm8 -> float, the shader-load codec, and (AGX_CLR_DIR, default the round-2 replay containers) every captured RGBA8
 * fast clear rebuilt from formulas over a zeroed copy of its own container: the generated user block and pass objects must equal the capture byte for byte. */
static int seg_at(const struct agx_rpl *r, uint64_t va, struct agx_rpl_seg *s)
{
    for (unsigned i = 0; i < r->nseg; i++) {
        agx_rpl_seg_get(r, i, s);
        if (va >= s->gpu && va - s->gpu < s->size)
            return 1;
    }
    return 0;
}
static const uint8_t *va_ptr(const struct agx_rpl *r, uint64_t va)
{
    struct agx_rpl_seg s;

    if (!seg_at(r, va, &s) || !s.data_off || va - s.gpu < s.data_start || va - s.gpu - s.data_start >= s.data_len)
        return NULL;
    return r->img + s.data_off + (va - s.gpu - s.data_start);
}

static unsigned clr_one(const char *path, int verbose)
{
    FILE *f = fopen(path, "rb");
    static uint8_t a[0x200000], b[0x200000];
    struct agx_rpl r;
    struct agx_clr_blob bl;
    struct agx_clr_params p = {0};
    struct agx_clr_info in;
    struct agx_rpl_seg rt;
    const uint8_t *rec, *d3;
    size_t n;
    unsigned bad = 0;

    CHECK(f != NULL);
    if (!f)
        return 1;
    n = fread(a, 1, sizeof a, f);
    fclose(f);
    memcpy(b, a, n);
    CHECK_EQ(agx_rpl_open(&r, a, n), AGX_OK);
    CHECK_EQ(agx_clr_blob_get(b, n, &bl), AGX_OK);
    rec = agx_rpl_rec(&r);
    p.w = r32(rec, 0x498);
    p.h = r32(rec, 0x49c);
    p.rgba8 = 0x44332211;
    p.passid = r32(rec, 0x810);
    p.flag247 = 2;
    p.eot = 1;
    d3 = va_ptr(&r, r64(rec, 0x398) - 0x400);
    p.bg_shader = d3 ? agx_rpl_shdr_get(d3 + 0x86) : 0; /* the pipeline heap of that process (environment, not a formula) */
    CHECK(seg_at(&r, r64(rec, 0x4a8), &rt)); /* any segment: only to find the RT below */
    for (unsigned i = 0; i < r.nseg; i++) {
        agx_rpl_seg_get(&r, i, &rt);
        if (rt.kind == AGX_RPL_SEG_RT)
            break;
    }
    {
        const uint8_t *d0e8 = va_ptr(&r, r64(rec, 0x398) - 0x400 - 0x30000 + 0xe8); /* D0 = D3 - 0x30000 in every r2 layout */
        p.rt_off = d0e8 ? (uint32_t)(r64(d0e8, 0) - rt.gpu) : 0;
    }
    {
        agx_status s = agx_clr_build(b, n, &p, &bl, &in);

        CHECK_EQ(s, AGX_OK);
        if (s != AGX_OK) {
            printf("clear %ux%u from %s: build refused (%d), rt_off 0x%x, rt segment 0x%x\n", p.w, p.h, path, (int)s, p.rt_off, rt.size);
            return 1;
        }
    }
    for (size_t o = 0; o < n; o++)
        if (a[o] != b[o]) {
            if (verbose && bad < 12)
                printf("  %s: +0x%zx built %02x captured %02x\n", path, o, b[o], a[o]);
            bad++;
        }
    printf("clear %ux%u from %s: blob heap k1 +0x%x k2 +0x%x eot +0x%x, table +0x%x/+0x%x/+0x%x, tiles32 %u, blocks %ux%u, tag bytes %u: %u bytes differ\n",
           p.w, p.h, path, bl.k1, bl.k2, bl.eot, bl.t1, bl.t2, bl.tbg, in.tiles32, in.bw, in.bh, in.tag_bytes, bad);
    if (p.w == 64 && p.h == 64) /* clear-fix: the CLR_STREAM bisect forms relocate (the cut stream sites are zero and skipped), in both placements */
        for (uint32_t form = 1; form <= 2; form++) {
            static uint8_t c[0x200000], stage[0x400000], rec2[0x9d0];
            struct agx_rpl rc;
            struct agx_rpl_stats st;
            uint64_t dst[64];
            uint32_t off[64], total;

            memcpy(c, a, n);
            p.stream = form;
            CHECK_EQ(agx_clr_build(c, n, &p, &bl, &in), AGX_OK);
            CHECK_EQ(agx_rpl_open(&rc, c, n), AGX_OK);
            for (int m = 0; m < 2; m++) {
                CHECK_EQ(agx_rpl_plan(&rc, m ? 0x2000000ull : 0, m ? AGX_RND_RPL_HI : 0, dst, off, &total), AGX_OK);
                CHECK(total <= sizeof stage);
                CHECK_EQ(agx_rpl_apply(&rc, dst, off, stage, rec2, &st), AGX_OK);
                CHECK(st.zero >= 1 && st.bad == 0);
                for (unsigned i = 0; i < rc.nseg; i++) { /* the USC heap keeps its VA (the USC execution base) in both placements */
                    struct agx_rpl_seg g;

                    agx_rpl_seg_get(&rc, i, &g);
                    if (g.gpu == 1ull << 40) {
                        CHECK_EQ(g.kind, AGX_RPL_SEG_HEAP);
                        CHECK_EQ(dst[i], 1ull << 40);
                    }
                }
            }
        }
    return bad;
}

#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(clear_built_vs_capture)
{
    const char *dir = getenv("AGX_CLR_DIR") ? getenv("AGX_CLR_DIR") : "./scratch/agxcap-m5-2026-11-20/replay/clr";
    static const uint8_t ld[10] = {0x07, 0x00, 0x58, 0x0e, 0, 0, 0, 0, 0, 0};
    uint8_t x[10];
    DIR *d;
    struct dirent *e;
    unsigned files = 0, exact = 0;

    CHECK_EQ(agx_clr_unorm8_f32(0x11), 0x3d888889); /* the r2 clear colour as floats in the attachment descriptor (C) */
    CHECK_EQ(agx_clr_unorm8_f32(0x22), 0x3e088889);
    CHECK_EQ(agx_clr_unorm8_f32(0x33), 0x3e4ccccd);
    CHECK_EQ(agx_clr_unorm8_f32(0x44), 0x3e888889);
    for (unsigned k = 0; k < 256; k++) {
        float fv = (float)k / 255.0f;
        uint32_t u;

        memcpy(&u, &fv, 4);
        CHECK_EQ(agx_clr_unorm8_f32(k), u);
    }
    CHECK_EQ(agx_clr_pad(31), 32);
    CHECK_EQ(agx_clr_pad(33), 64);
    CHECK_EQ(agx_clr_pad(100), 128);
    CHECK_EQ(agx_clr_pad(1080), 1088);
    memcpy(x, ld, 10); /* Apple's encoder: 0x1000000cd80 -> 87 cd 58 0e 00 00 00 00 00 01, 0x12345678940 -> 47 89 .. 67 45 23 01 */
    agx_rpl_shdr_set(x, 0x1000000cd80ull);
    CHECK(x[0] == 0x87 && x[1] == 0xcd && x[6] == 0 && x[9] == 1);
    agx_rpl_shdr_set(x, 0x12345678940ull);
    CHECK(x[0] == 0x47 && x[1] == 0x89 && x[6] == 0x67 && x[7] == 0x45 && x[8] == 0x23 && x[9] == 1);
    CHECK_EQ(agx_rpl_shdr_get(x), 0x12345678940ull);
    d = opendir(dir);
    if (!d) {
        printf("clear_built_vs_capture: %s not present, capture comparison skipped\n", dir);
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char path[512];
        unsigned bad;
        size_t l = strlen(e->d_name);

        if (l < 5 || strcmp(e->d_name + l - 4, ".rpl") || strncmp(e->d_name, "r2_clrsz_", 9)) /* sizes only: r2_clrfmt_* are other formats */
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        bad = clr_one(path, 1);
        files++;
        exact += bad == 0;
        CHECK_EQ(bad, 0);
    }
    closedir(d);
    printf("clear_built_vs_capture: %u of %u captured clears rebuilt byte-exact\n", exact, files);
}
#endif

/* tri-3d-empty-report.md: the kext forms of 0x160a8 / 0x16068 / 0x10038 (K3_FORM), lists 1-3 as copies (R3_LCOPY), the region-header decoder */
TEST(tri_3d_empty_forms_lists_regions)
{
    uint64_t val[AGX_RK_COUNT], v;
    static uint8_t rec[AGX_3D_REC_BYTES];
    uint8_t slot[AGX_KSM_ENTRY_BYTES];
    const uint64_t gpu = AGX_RND_R6_BASE + 0x600000;
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();

    defaults(val); /* K3_FORM 1 at 64x64, 32x32 tiles: the trf-4 value of 0x16068 and the R3+0x8cb = 0 value of 0x160a8 */
    CHECK_EQ(val[AGX_RK_K3_16068], 0x1006a000036011ull);
    CHECK_EQ(val[AGX_RK_K3_160A8], 0);
    CHECK_EQ(val[AGX_RK_K3_10038], 0x280);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, rec), AGX_OK);
    CHECK_EQ(agx_rnd_list_value(rec, 1, 0x16068, 0, &v), 1);
    CHECK_EQ(v, 0x1006a000036011ull);
    CHECK_EQ(agx_rnd_list_value(rec, 1, 0x160a8, 0, &v), 1);
    CHECK_EQ(v, 0);
    reset_legacy(&c); /* K3_FORM 2: the memoryless pair; a knob set by hand wins */
    agx_rnd_cfg_set(&c, AGX_RK_K3_FORM, 2);
    agx_rnd_cfg_set(&c, AGX_RK_K3_10038, 0x10280);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_K3_160A8], 0x20);
    CHECK_EQ(val[AGX_RK_K3_16068], 0x1006a000076011ull);
    CHECK_EQ(val[AGX_RK_K3_10038], 0x10280);
    reset_legacy(&c); /* K3_FORM 0: the old constants */
    agx_rnd_cfg_set(&c, AGX_RK_K3_FORM, 0);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_K3_160A8], 0x20);
    CHECK_EQ(val[AGX_RK_K3_16068], 0x36011);
    CHECK_EQ(val[AGX_RK_K3_10038], 0);
    /* R3_LCOPY: lists 1-3 hold the 88-entry kick segment and the kick entry names them */
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_R3_LCOPY, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, rec), AGX_OK);
    for (unsigned i = 1; i < 4; i++) {
        CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(i) + 0x708), 88);
        CHECK_EQ(memcmp(rec + AGX_3D_LIST_OFF(i), rec + AGX_3D_LIST_OFF(0), 88 * 12), 0);
    }
    CHECK_EQ(r16(rec, 0x80), 88);
    CHECK_EQ(agx_ksm_3d_kick(val, gpu, 0xfffffc2000600000ull, 0xfffffc2000400000ull, 7, 6, 5, rec, slot), AGX_OK);
    CHECK_EQ(agx_rnd_lw_va(r64(slot, 0x158)), gpu + AGX_3D_LIST_OFF(1));
    CHECK_EQ(agx_rnd_lw_count(r64(slot, 0x168)), 88);
    CHECK_EQ(slot[0x148] & 3, 0); /* the kext's selector: a vendor constant low u32 = 0 */
    /* region headers: the trf-3 bytes (5-byte entries 0x7204108002) */
    {
        static const uint8_t b[] = {0x02, 0x80, 0x10, 0x04, 0x72, 0x02, 0x80, 0x10, 0x04, 0x72, 0x02, 0x80, 0x10, 0x04, 0x72, 0, 0, 0, 0, 0, 0x02};
        uint64_t e[4] = {9, 9, 9, 9};

        CHECK_EQ(agx_rnd_rgn_decode(b, sizeof b, e, 4), 3);
        CHECK_EQ(e[0], 0x7204108002ull);
        CHECK_EQ(e[2], 0x7204108002ull);
        CHECK_EQ(e[3], 0);
        CHECK_EQ(agx_rnd_rgn_decode(b, 4, e, 4), 0);
    }
}

/* knob FBC_UNCOMP bit 0 on the built clear (fb-compress-report.md section 6): the attachment descriptors take the uncompressed form (w0 bit 61, w1 bit 63, tag word 0);
 * everything else of the pass stays as built. The scanner of agx_fbc_rt sees the two marked descriptors of the compressed build and none of the uncompressed one. */
#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(clear_built_uncompressed_descriptor_form)
{
    const char *path = getenv("AGX_CLR_FILE") ? getenv("AGX_CLR_FILE") : "./scratch/agxcap-m5-2026-11-20/replay/r2_clrsz_64x64.rpl";
    static uint8_t a[0x200000], b[0x200000];
    FILE *f = fopen(path, "rb");
    struct agx_rpl r;
    struct agx_clr_blob bl;
    struct agx_clr_params p = {0};
    struct agx_clr_info in;
    struct agx_rpl_seg rt = {0};
    struct agx_fbc_rt_stat st;
    const uint8_t *rec;
    size_t n;
    unsigned diff = 0;

    if (!f) {
        printf("clear_built_uncompressed_descriptor_form: %s absent, skipped\n", path);
        return;
    }
    n = fread(a, 1, sizeof a, f);
    fclose(f);
    memcpy(b, a, n);
    CHECK_EQ(agx_rpl_open(&r, a, n), AGX_OK);
    CHECK_EQ(agx_clr_blob_get(a, n, &bl), AGX_OK);
    rec = agx_rpl_rec(&r);
    p.w = r32(rec, 0x498), p.h = r32(rec, 0x49c), p.rgba8 = 0x44332211, p.passid = r32(rec, 0x810), p.flag247 = 2, p.eot = 1;
    for (unsigned i = 0; i < r.nseg; i++) {
        agx_rpl_seg_get(&r, i, &rt);
        if (rt.kind == AGX_RPL_SEG_RT)
            break;
    }
    CHECK_EQ(agx_clr_build(a, n, &p, &bl, &in), AGX_OK);
    CHECK_EQ(agx_fbc_rt_desc_scan(a, (uint32_t)(n & ~7u), rt.gpu, rt.size, 0, &st), AGX_OK);
    CHECK_EQ(st.seen, 2); /* the two attachment descriptor sets of the build, texture state form */
    CHECK_EQ(st.n_tex, 2);
    p.uncomp = 1;
    CHECK_EQ(agx_clr_build(b, n, &p, &bl, &in), AGX_OK);
    CHECK_EQ(agx_fbc_rt_desc_scan(b, (uint32_t)(n & ~7u), rt.gpu, rt.size, 0, &st), AGX_OK);
    CHECK_EQ(st.seen, 0);
    for (size_t o = 0; o < n; o++)
        diff += a[o] != b[o];
    CHECK_EQ(diff, 2 * (1 + 1 + 2)); /* per descriptor set: word 0x24 (bit 29), w1 (bit 63), the two nonzero bytes of the tag word 0x1000008400 */
}
#endif

/* R3_SPM (partial-render-report.md): 3D lists 1-3 in the order and with the values of write3DRCEBufferSPMPhase kext, fed with the user words of
 * r3_geo_100k_256 (no depth: partial end-of-tile 0x10000170400, resume background {0xffff800000000040, 0x10000170000}, UB+0x7d8 = 1) plus a depth plane for the bits */
TEST(render_spm_lists)
{
    uint64_t val[AGX_RK_COUNT], v;
    static uint8_t rec[AGX_3D_REC_BYTES];
    uint8_t slot[AGX_KSM_ENTRY_BYTES];
    const uint64_t gpu = AGX_RND_R6_BASE + 0x600000;
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();
    uint32_t reg;
    static const uint32_t r1[17] = {0x15379, 0x15381, 0x153b1, 0x153b9, 0x10039, 0x15331, 0x153c9, 0x15341, 0x153d9, 0x15421, 0x15431, 0x15429, 0x15439, 0x15221, 0x15229, 0x15319, 0x15349};
    static const uint32_t r2[24] = {0x15379, 0x15381, 0x153b1, 0x153b9, 0x15369, 0x15371, 0x10039, 0x15331, 0x153c9, 0x15341, 0x153d9, 0x15421,
                                    0x15431, 0x15429, 0x15439, 0x15221, 0x15229, 0x15309, 0x15329, 0x153c1, 0x15339, 0x153d1, 0x15319, 0x15349};
    static const uint32_t r3[12] = {0x15369, 0x15371, 0x10039, 0x15309, 0x153b1, 0x153b9, 0x15329, 0x153c1, 0x15339, 0x153d1, 0x15319, 0x15349};

    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_R3_SPM, 1);
    agx_rnd_cfg_set(&c, AGX_RK_K3_10038, 0x10280);
    agx_rnd_cfg_set(&c, AGX_RK_UB_6E8, 0xffff800000000040ull);
    agx_rnd_cfg_set(&c, AGX_RK_UB_6F0, 0x10000170000ull);
    agx_rnd_cfg_set(&c, AGX_RK_UB_710, 0x10000170400ull);
    agx_rnd_cfg_set(&c, AGX_RK_C_C8, 0x10000170400ull);
    agx_rnd_cfg_set(&c, AGX_RK_C_100, 0x04044444ull);
    agx_rnd_cfg_set(&c, AGX_RK_UB_7D8, 1);
    agx_rnd_cfg_set(&c, AGX_RK_X_7DC, 0x300);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, rec), AGX_OK);
    CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(1) + 0x708), 17);
    CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(2) + 0x708), 24);
    CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(3) + 0x708), 12);
    for (unsigned i = 0; i < 17; i++)
        CHECK_EQ(r32(rec, AGX_3D_LIST_OFF(1) + 12 * i), r1[i]);
    for (unsigned i = 0; i < 24; i++)
        CHECK_EQ(r32(rec, AGX_3D_LIST_OFF(2) + 12 * i), r2[i]);
    for (unsigned i = 0; i < 12; i++)
        CHECK_EQ(r32(rec, AGX_3D_LIST_OFF(3) + 12 * i), r3[i]);
    entry(rec, AGX_3D_LIST_OFF(1), 1, &reg, &v);
    CHECK_EQ(v, 0x10000170400ull); /* partial end-of-tile */
    entry(rec, AGX_3D_LIST_OFF(1), 4, &reg, &v);
    CHECK_EQ(v, 0x210280ull); /* phase 1: bit 16 from UB+0x7d8 byte 0, bit 21 set */
    entry(rec, AGX_3D_LIST_OFF(2), 6, &reg, &v);
    CHECK_EQ(v, 0x200280ull); /* phase 2: bit 16 clear */
    entry(rec, AGX_3D_LIST_OFF(2), 5, &reg, &v);
    CHECK_EQ(v, 0x10000170000ull); /* the resume background loads the target */
    entry(rec, AGX_3D_LIST_OFF(2), 23, &reg, &v);
    CHECK_EQ(v, 0x04040404ull); /* 0x15348 & ~0x4040 */
    entry(rec, AGX_3D_LIST_OFF(3), 2, &reg, &v);
    CHECK_EQ(v, 0x200280ull); /* phase 3: bit 16 = UB+0x7d8 byte 1 = 0 */
    entry(rec, AGX_3D_LIST_OFF(3), 3, &reg, &v);
    CHECK_EQ(v, 0x300ull | 0x200);
    entry(rec, AGX_3D_LIST_OFF(3), 5, &reg, &v);
    CHECK_EQ(v, 0x10000170400ull); /* final end-of-tile = the list-0 pair common+0xc0 / +0xc8 */
    CHECK_EQ(agx_ksm_3d_kick(val, gpu, 0xfffffc2000600000ull, 0xfffffc2000400000ull, 7, 6, 5, rec, slot), AGX_OK);
    for (unsigned i = 1; i < 4; i++)
        CHECK_EQ(agx_rnd_lw_va(r64(slot, 0x150 + 8 * i)), gpu + AGX_3D_LIST_OFF(i));
    CHECK_EQ(agx_rnd_lw_count(r64(slot, 0x158)), 17);
    CHECK_EQ(agx_rnd_lw_count(r64(slot, 0x168)), 12);
    /* depth plane: list 1 sets 0x15318 bit 19 and 0x10038 bit 16; the memoryless bit empties every phase */
    agx_rnd_cfg_set(&c, AGX_RK_UB_7A8, 0x10000090000ull);
    agx_rnd_cfg_set(&c, AGX_RK_UB_7D8, 0);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, rec), AGX_OK);
    entry(rec, AGX_3D_LIST_OFF(1), 4, &reg, &v);
    CHECK_EQ(v, 0x210280ull);
    entry(rec, AGX_3D_LIST_OFF(1), 15, &reg, &v);
    CHECK_EQ(v, 0x80000ull);
    agx_rnd_cfg_set(&c, AGX_RK_TA_PMFLAG, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, rec), AGX_OK);
    for (unsigned i = 1; i < 4; i++) {
        CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(i) + 0x708), 2);
        CHECK_EQ(r32(rec, AGX_3D_LIST_OFF(i)), 0x160a8);
        CHECK_EQ(r64(rec, AGX_3D_LIST_OFF(i) + 16), 0x40000);
    }
}

/* the task notes item 1: with the gate on (TA_PMFLAG 1 = the growth gate) the kext's memoryless rule empties lists 1-3, so a partial pass after a REFUSED growth request stores and loads
 * nothing (hardware g-343: all 5 chunks still pre-pass). R3_SPM 3 keeps lists 1-3 populated as the gate-off job has them; the default (0) is the old rule, unchanged */
TEST(render_spm_lists_keep_populated_with_the_gate_at_r3_spm_3)
{
    uint64_t val[AGX_RK_COUNT];
    static uint8_t rec[AGX_3D_REC_BYTES], ref[AGX_3D_REC_BYTES];
    const uint64_t gpu = AGX_RND_R6_BASE + 0x600000;
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();

    CHECK_EQ(agx_rnd_knob_default(AGX_RK_R3_SPM), 1u);
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_R3_SPM, 1);
    agx_rnd_cfg_set(&c, AGX_RK_K3_10038, 0x10280);
    agx_rnd_cfg_set(&c, AGX_RK_UB_6E8, 0xffff800000000040ull);
    agx_rnd_cfg_set(&c, AGX_RK_UB_6F0, 0x10000170000ull);
    agx_rnd_cfg_set(&c, AGX_RK_UB_710, 0x10000170400ull);
    agx_rnd_cfg_set(&c, AGX_RK_C_C8, 0x10000170400ull);
    agx_rnd_cfg_set(&c, AGX_RK_UB_7D8, 1);
    agx_rnd_cfg_set(&c, AGX_RK_X_7DC, 0x300);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, ref), AGX_OK); /* gate off: the populated lists */
    CHECK_EQ(r16(ref, AGX_3D_LIST_OFF(1) + 0x708), 17);
    agx_rnd_cfg_set(&c, AGX_RK_TA_PMFLAG, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, rec), AGX_OK); /* gate on, R3_SPM 1: empty (the old rule) */
    for (unsigned i = 1; i < 4; i++)
        CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(i) + 0x708), 2);
    agx_rnd_cfg_set(&c, AGX_RK_R3_SPM, 3);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_3d_record(val, gpu, rec), AGX_OK); /* gate on, R3_SPM 3: the same lists as with the gate off */
    for (unsigned i = 1; i < 4; i++) {
        CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(i) + 0x708), r16(ref, AGX_3D_LIST_OFF(i) + 0x708));
        for (unsigned b = 0; b < 12u * r16(ref, AGX_3D_LIST_OFF(i) + 0x708); b++)
            CHECK_EQ(rec[AGX_3D_LIST_OFF(i) + b], ref[AGX_3D_LIST_OFF(i) + b]);
    }
    CHECK_EQ(r16(rec, AGX_3D_LIST_OFF(2) + 0x708), 24);
}

/* render-open3-report.md item 1: user +0x248 bit 0 (object shader) -> TA reg 0x1ca48 = payload buffer VA & ~0x3ff | 0x200 << 48, written right before 0x1c830 in the kick
 * segment (K:0xbe94a8:747-756); absent without the bit (every other captured pass) */
TEST(render_object_payload_buffer)
{
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();
    uint64_t val[AGX_RK_COUNT], v;
    static uint8_t rec[AGX_TA_REC_BYTES], ub[0x9d0];
    const uint64_t gpu = AGX_RND_R6_BASE + 0x500000;
    uint32_t reg;
    unsigned at = 0, n = 0;

    reset_legacy(&c);
    CHECK_EQ(agx_rnd_buf_bytes(&c, AGX_RB_OPB), 0x100000u);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_D_OPB], l.gpu[AGX_RB_OPB] | 0x200ull << 48);
    CHECK_EQ(agx_ksm_ta_record(val, gpu, rec), AGX_OK);
    CHECK_EQ(r16(rec, 0x38), 87);
    CHECK_EQ(agx_rnd_list_value(rec, 0, 0x1ca48, 0, &v), 0);
    /* the replay fills UB_248 from the user block */
    memset(ub, 0, sizeof ub);
    ub[0x248] = 1;
    CHECK(agx_rpl_knobs(ub, sizeof ub, &c) > 0);
    CHECK_EQ(c.v[AGX_RK_UB_248], 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_ksm_ta_record(val, gpu, rec), AGX_OK);
    CHECK_EQ(r16(rec, 0x38), 88);
    CHECK_EQ(r16(rec, 0x768), AGX_RND_TA_ENTRIES + 1);
    CHECK_EQ(agx_rnd_list_value(rec, 0, 0x1ca48, 0, &v), 1);
    CHECK_EQ(v, (l.gpu[AGX_RB_OPB] & ~0x3ffull) | 0x200ull << 48);
    for (unsigned i = 0; i < 88; i++) {
        entry(rec, AGX_TA_LIST0_OFF, i, &reg, &v);
        if (reg == 0x1ca48)
            at = i, n++;
    }
    CHECK_EQ(n, 1);
    entry(rec, AGX_TA_LIST0_OFF, at - 1, &reg, &v);
    CHECK_EQ(reg, 0x10798 | 1);
    entry(rec, AGX_TA_LIST0_OFF, at + 1, &reg, &v);
    CHECK_EQ(reg, 0x1c830);
    /* OPB_F 1: the 'for user process' form */
    agx_rnd_cfg_set(&c, AGX_RK_OPB_F, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(val[AGX_RK_D_OPB], ((l.gpu[AGX_RB_OPB] - AGX_RND_PG_ALIAS) & ~0x3ffull) | 0x200ull << 48);
}

/* ---- a parallel work stream-fixes, defect 3: the GTP buffer (RTM + AGX_RND_GTP_OFF, size R+0x11a8) must lie inside the RTM buffer and clear of regions A / B / C ----
 * 3840x2160 (run bv-d322): GTP 0x28000 bytes at +0x8000 ran past the 0x10000-byte RTM buffer and region A (0xd000 + C) overlapped it. 1920x1080: GTP 0xc000 at +0x8000 also
 * ended past the buffer (+0x14000). The sizes below are the ladder of the generated / big sets. */
static void gtp_geometry(unsigned w, unsigned h, unsigned layers, uint64_t *gtp_off, uint64_t *gtp_bytes, uint64_t *regions_end, uint64_t *rtm_bytes)
{
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();
    struct agx_rnd_geom g;
    uint64_t val[AGX_RK_COUNT];

    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_RT_W, w);
    agx_rnd_cfg_set(&c, AGX_RK_RT_H, h);
    agx_rnd_cfg_set(&c, AGX_RK_LAYERS, layers);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_rnd_geom(val, &g), AGX_OK);
    *gtp_off = val[AGX_RK_R1188] - l.gpu[AGX_RB_RTM];
    *gtp_bytes = val[AGX_RK_R11A8];
    *regions_end = val[AGX_RK_RC_OFF] + g.c_bytes;
    if (val[AGX_RK_RA_OFF] + g.a_bytes > *regions_end)
        *regions_end = val[AGX_RK_RA_OFF] + g.a_bytes;
    *rtm_bytes = agx_rnd_buf_bytes(&c, AGX_RB_RTM);
}

TEST(gtp_lies_inside_the_rtm_buffer_and_clear_of_the_regions_for_every_target_up_to_4k) {
    static const struct { unsigned w, h, layers; } t[] = {{64, 64, 1}, {128, 128, 1}, {256, 256, 1}, {1000, 600, 1}, {1920, 1080, 1}, {2048, 2048, 1}, {3840, 2160, 1}, {64, 64, 4}, {1920, 1080, 2}};

    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        uint64_t off, sz, end, rtm;

        gtp_geometry(t[i].w, t[i].h, t[i].layers, &off, &sz, &end, &rtm);
        printf("  %ux%u x%u layer(s): regions end +0x%llx, GTP at +0x%llx size 0x%llx (ends +0x%llx), RTM buffer 0x%llx\n", t[i].w, t[i].h, t[i].layers, (unsigned long long)end,
               (unsigned long long)off, (unsigned long long)sz, (unsigned long long)(off + sz), (unsigned long long)rtm);
        CHECK(off >= end);          /* no overlap with A / B / C */
        CHECK(off + sz <= rtm);     /* every byte the tiler writes is in the mapped buffer */
    }
}

/* every resolved value of every target whose regions end at or below +0x8000 is bit for bit what it was before the RTM layout fix (only the RTM_BYTES knob's own default moved,
 * 0x10000 -> 0x40000: its slot is left out of the hash). FNV-1a 64 over val[] of the whole case list; the constant was recorded with the code of e82e6b9e (the commit this branch
 * started from) by the same loop; a case whose regions end above +0x8000 is not in the list (its GTP moves by design: next test) */
static uint64_t fnv64(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;

    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

TEST(small_targets_keep_every_resolved_value_bit_for_bit) {
    static const struct { unsigned w, h, layers; } t[] = {{64, 64, 1}, {50, 37, 1}, {96, 80, 1}, {100, 70, 1}, {128, 128, 1}, {192, 192, 1}, {256, 256, 1}, {512, 64, 1}, {1000, 600, 1},
                                                          {1920, 1080, 1}, {1000, 600, 2}, {64, 64, 4}, {2048, 2048, 1}};
    uint64_t h = 0xcbf29ce484222325ull, h1 = 0xcbf29ce484222325ull;
    unsigned n = 0;

    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        struct agx_rnd_cfg c;
        struct agx_rnd_lay l = lay();
        struct agx_rnd_geom g;
        uint64_t val[AGX_RK_COUNT];

        reset_legacy(&c);
        agx_rnd_cfg_set(&c, AGX_RK_RT_W, t[i].w);
        agx_rnd_cfg_set(&c, AGX_RK_RT_H, t[i].h);
        agx_rnd_cfg_set(&c, AGX_RK_LAYERS, t[i].layers);
        CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
        CHECK_EQ(agx_rnd_geom(val, &g), AGX_OK);
        if (val[AGX_RK_RC_OFF] + g.c_bytes > AGX_RND_GTP_OFF || val[AGX_RK_RA_OFF] + g.a_bytes > AGX_RND_GTP_OFF)
            continue; /* regions reach the old GTP offset: layout changes by design */
        CHECK_EQ(val[AGX_RK_D_TA5A0], 0x6000400020ull); /* UMA: no UMA word, no knob: the reset value as before */
        CHECK_EQ(val[AGX_RK_D_T3_A5A8], 0x6000400020ull);
        val[AGX_RK_RTM_BYTES] = 0;
        h = fnv64(h, val, sizeof val);
        n++;
        { /* CHAIN3 review: PB_TAG 1 (the rollback) resolves to the values of before the default change */
            struct agx_rnd_cfg c1 = c;
            uint64_t val1[AGX_RK_COUNT];

            agx_rnd_cfg_set(&c1, AGX_RK_PB_TAG, 1);
            CHECK_EQ(agx_rnd_resolve(&c1, &l, val1), AGX_OK);
            val1[AGX_RK_RTM_BYTES] = 0;
            h1 = fnv64(h1, val1, sizeof val1);
        }
    }
    printf("  small targets hashed: %u of %zu, FNV-1a %016llx (PB_TAG 1: %016llx)\n", n, sizeof t / sizeof t[0], (unsigned long long)h, (unsigned long long)h1);
    CHECK_EQ(h1, 0x0a80a3a75ee9aeb9ull); /* CHAIN3 review: the pre-CHAIN3 constant, byte-equal with PB_TAG 1 */
    CHECK_EQ(n, 13u); /* every one of them: regions end below +0x8000 up to 2048x2048 with one layer */
    CHECK_EQ(h, 0x6660efac12257ac4ull); /* CHAIN3: PB_TAG default 1 -> 0 (auto: a fresh tag per binding, RE-ANSWER-CHAIN2; a firmware-assert fix, the old value is PB_TAG 1): 0x0a80a3a75ee9aeb9 before; */ /* UMABIND added three zero knob slots (UMA_BIND, UMA_PLIST, UMA_BLIST): 0x7dc3bc4ac0ea1779 before; */ /* recorded at e82e6b9e as 0x775e7272db607139; UMA added two knob slots (TA_PTC, UMA_FIXED, both 0 here): hashing val[] without those two slots gives the old constant */
}

/* the layout rule over a sweep: the GTP is clear of the regions and inside need <= the default buffer for every target up to 3840x2160 (any size in 64 steps, 1..4 layers
 * up to 1920x1080); a target whose regions end at or below +0x8000 keeps the offset 0x8000 */
TEST(rtm_layout_sweep_no_overlap_fits_the_default_buffer_and_keeps_0x8000_for_small_targets) {
    unsigned n = 0, moved = 0, tight = 0;

    for (unsigned w = 64; w <= 3840; w += 64)
        for (unsigned h = 64; h <= 2160; h += 72)
            for (unsigned layers = 1; layers <= (w * h <= 1920u * 1080u ? 4u : 1u); layers++) {
                struct agx_rnd_cfg c;
                struct agx_rnd_lay l = lay();
                struct agx_rnd_rtm_lay rl;
                uint64_t val[AGX_RK_COUNT];

                reset_legacy(&c);
                agx_rnd_cfg_set(&c, AGX_RK_RT_W, w);
                agx_rnd_cfg_set(&c, AGX_RK_RT_H, h);
                agx_rnd_cfg_set(&c, AGX_RK_LAYERS, layers);
                if (agx_rnd_resolve(&c, &l, val) != AGX_OK || agx_rnd_rtm_layout(val, &rl) != AGX_OK) {
                    CHECK(0);
                    continue;
                }
                n++;
                CHECK(rl.gtp_off >= rl.regions_end);
                CHECK_EQ(rl.gtp_off & 0x3fff, 0u);
                CHECK(rl.gtp_off + rl.gtp_bytes <= rl.need);
                CHECK_EQ(val[AGX_RK_R1188] - l.gpu[AGX_RB_RTM], rl.gtp_off);
                CHECK_EQ(val[AGX_RK_R11A8], rl.gtp_bytes);
                if (rl.need > agx_rnd_buf_bytes(&c, AGX_RB_RTM)) {
                    tight++; /* a refusal before the kick, not a fault: set RTM_BYTES before render 3 */
                    CHECK(layers > 1);
                }
                if (rl.regions_end <= AGX_RND_GTP_OFF)
                    CHECK_EQ(rl.gtp_off, (uint64_t)AGX_RND_GTP_OFF);
                else
                    moved++;
            }
    printf("  sweep: %u targets, %u with the GTP moved behind the regions, %u need more than the default RTM buffer\n", n, moved, tight);
    CHECK(n > 1000);
    CHECK(tight < 40); /* only multi-layer targets above ~1 MPixel */
}

TEST(rtm_layout_with_clusters_and_hand_set_regions) {
    struct agx_rnd_cfg c;
    struct agx_rnd_lay l = lay();
    struct agx_rnd_rtm_lay rl;
    uint64_t val[AGX_RK_COUNT];

    /* TA_2CL: the cluster buffers occupy +0x10000..+0x23080: a small GTP stays at 0x8000, one that would reach 0x10000 goes behind them */
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_TA_2CL, 1);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_rnd_rtm_layout(val, &rl), AGX_OK);
    CHECK_EQ(rl.gtp_off, 0x8000u);
    CHECK_EQ(rl.need, 0x24000u);
    agx_rnd_cfg_set(&c, AGX_RK_RT_W, 3840);
    agx_rnd_cfg_set(&c, AGX_RK_RT_H, 2160);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_rnd_rtm_layout(val, &rl), AGX_OK);
    CHECK_EQ(rl.gtp_off, 0x24000u);
    CHECK_EQ(rl.need, 0x24000u + 0x28000u + 0x0u); /* 0x4c000 */
    CHECK(rl.need <= agx_rnd_buf_bytes(&c, AGX_RB_RTM) || agx_rnd_buf_bytes(&c, AGX_RB_RTM) == 0x40000u); /* the default 0x40000 does NOT hold it: the kick would be refused */
    CHECK(rl.need > agx_rnd_buf_bytes(&c, AGX_RB_RTM));
    agx_rnd_cfg_set(&c, AGX_RK_RTM_BYTES, 0x80000);
    CHECK(rl.need <= agx_rnd_buf_bytes(&c, AGX_RB_RTM));
    /* hand-set region offsets are honoured: a region C placed high pushes the GTP behind it */
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_RB_OFF, 0x1000);
    agx_rnd_cfg_set(&c, AGX_RK_RC_OFF, 0x9000);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_rnd_rtm_layout(val, &rl), AGX_OK);
    CHECK_EQ(rl.regions_end, 0x9200u);
    CHECK_EQ(rl.gtp_off, 0xc000u);
    /* GTP knob 0: no GTP buffer at all */
    reset_legacy(&c);
    agx_rnd_cfg_set(&c, AGX_RK_GTP, 0);
    CHECK_EQ(agx_rnd_resolve(&c, &l, val), AGX_OK);
    CHECK_EQ(agx_rnd_rtm_layout(val, &rl), AGX_OK);
    CHECK_EQ(rl.gtp_bytes, 0u);
    CHECK_EQ(rl.need, 0x4000u);
}

/* ---- the heap-growth service as the monitor's default (agx_rnd_grow_plan / _apply / _hand; the task notes) ---- */
static struct agx_rnd_grow_in gin(const struct agx_rnd_cfg *c, const uint8_t *autos, uint64_t free_mb)
{
    struct agx_rnd_grow_in in = {.cfg = c, .autos = autos, .pool_known = 1, .pool_free = free_mb << 20, .reserve = (uint64_t)AGX_RND_GROW_RESERVE_MB << 20, .share = 1};

    return in;
}

TEST(grow_plan_maximum_follows_the_pool_and_is_capped) {
    struct agx_rnd_cfg c;
    uint8_t autos[AGX_RK_COUNT] = {0};
    struct agx_rnd_grow_in in;
    struct agx_rnd_grow_plan p;

    agx_rnd_cfg_reset(&c);
    /* the numbers of the doc: 2 blocks per MiB over the 48 MiB reserve; the usual image (EXTRA_MB 64: 73 MiB free at render 3) gives 50, EXTRA_MB 128 the cap */
    in = gin(&c, autos, 73);
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.hand, 0u);
    CHECK_EQ(p.blocks, 50u);
    CHECK_EQ(p.limit, AGX_GROW_LIM_POOL);
    CHECK_EQ(p.expose, 4u);
    CHECK(p.on && p.gate == 1 && p.reply == 1);
    CHECK_EQ(p.block_bytes, 0x80000u);
    in = gin(&c, autos, 137);
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 128u);
    CHECK_EQ(p.limit, AGX_GROW_LIM_CAP);
    in = gin(&c, autos, 112); /* break-even: exactly the cap */
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 128u);
    in = gin(&c, autos, 111);
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 126u);
    /* no room: below 8 blocks the service stays off and says why (limit = pool) */
    in = gin(&c, autos, 51);
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 6u);
    CHECK(!p.on);
    CHECK_EQ(p.limit, AGX_GROW_LIM_POOL);
    in = gin(&c, autos, 10);
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 0u);
    CHECK(!p.on);
    in = gin(&c, autos, 52); /* exactly 8 blocks: on */
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 8u);
    CHECK(p.on);
    /* pool unknown (a test fixture, the driver): the cap alone */
    in = gin(&c, autos, 0);
    in.pool_known = 0;
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 128u);
    CHECK(p.on);
    /* two instances still to allocate share what is left */
    in = gin(&c, autos, 73);
    in.share = 2;
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 25u);
}

TEST(grow_plan_window_and_list_bound_the_maximum) {
    struct agx_rnd_cfg c;
    uint8_t autos[AGX_RK_COUNT] = {0};
    struct agx_rnd_grow_in in;
    struct agx_rnd_grow_plan p;
    uint64_t others = 0;

    agx_rnd_cfg_reset(&c);
    for (unsigned b = 0; b < AGX_RB_COUNT; b++)
        if (b != AGX_RB_PMB)
            others += agx_rnd_buf_bytes(&c, b);
    in = gin(&c, autos, 4096);
    in.window = AGX_RND_S6_STRIDE;
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.others, others);
    CHECK_EQ(p.by_window, (AGX_RND_S6_STRIDE - others - AGX_RND_GROW_WIN_SLACK) / 0x80000u);
    CHECK(p.by_window >= 100 && p.by_window < 128); /* a 64 MiB window cannot hold 128 blocks beside the other buffers */
    CHECK_EQ(p.blocks, p.by_window);
    CHECK_EQ(p.limit, AGX_GROW_LIM_WINDOW);
    CHECK(AGX_RND_GROW_CAP <= p.by_list); /* the 16 KiB page list holds 192 blocks, the block list 256 */
    CHECK_EQ(p.by_list, 192u);
    /* the heap of a window instance plus the others really fits the window (the check agx_rnd_alloc makes) */
    CHECK(others + AGX_RND_GROW_WIN_SLACK + (uint64_t)p.blocks * 0x80000u <= AGX_RND_S6_STRIDE);
}

TEST(grow_plan_a_knob_of_the_group_set_by_hand_keeps_all_four) {
    static const unsigned ids[4] = {AGX_RK_PM_BLOCKS, AGX_RK_PM_EXPOSE, AGX_RK_TA_PMFLAG, AGX_RK_GROW};

    for (unsigned i = 0; i < 4; i++) {
        struct agx_rnd_cfg c;
        uint8_t autos[AGX_RK_COUNT] = {0};
        struct agx_rnd_grow_in in;
        struct agx_rnd_grow_plan p;
        struct agx_rnd_cfg before;

        agx_rnd_cfg_reset(&c);
        agx_rnd_cfg_set(&c, ids[i], 1);
        before = c;
        in = gin(&c, autos, 4096);
        agx_rnd_grow_plan(&in, &p);
        CHECK_EQ(p.hand, 1u << i);
        CHECK(!p.on);
        agx_rnd_grow_apply(&c, autos, &p, 0);
        CHECK_MEM(&c, &before, sizeof c);
    }
    { /* the same knob with the value 0 is still "set by hand" (TA_PMFLAG 0 = the old gate off) */
        struct agx_rnd_cfg c;
        uint8_t autos[AGX_RK_COUNT] = {0};
        struct agx_rnd_grow_in in = {0};
        struct agx_rnd_grow_plan p;

        agx_rnd_cfg_reset(&c);
        agx_rnd_cfg_set(&c, AGX_RK_TA_PMFLAG, 0);
        in = gin(&c, autos, 4096);
        agx_rnd_grow_plan(&in, &p);
        CHECK_EQ(p.hand, (unsigned)AGX_GROW_HAND_GATE);
    }
}

TEST(grow_apply_sets_the_four_knobs_marks_them_and_gives_way_to_the_operator) {
    struct agx_rnd_cfg c;
    uint8_t autos[AGX_RK_COUNT] = {0};
    struct agx_rnd_grow_in in;
    struct agx_rnd_grow_plan p;

    agx_rnd_cfg_reset(&c);
    in = gin(&c, autos, 137);
    agx_rnd_grow_plan(&in, &p);
    agx_rnd_grow_apply(&c, autos, &p, 0);
    CHECK(c.set[AGX_RK_PM_BLOCKS] && c.v[AGX_RK_PM_BLOCKS] == 128);
    CHECK(c.set[AGX_RK_PM_EXPOSE] && c.v[AGX_RK_PM_EXPOSE] == 4);
    CHECK(c.set[AGX_RK_TA_PMFLAG] && c.v[AGX_RK_TA_PMFLAG] == 1);
    CHECK(c.set[AGX_RK_GROW] && c.v[AGX_RK_GROW] == 1);
    CHECK(autos[AGX_RK_PM_BLOCKS] && autos[AGX_RK_PM_EXPOSE] && autos[AGX_RK_TA_PMFLAG] && autos[AGX_RK_GROW]);
    /* planned again: its own values are not "by hand" */
    in = gin(&c, autos, 137);
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.hand, 0u);
    CHECK(p.on);
    /* the operator then sets the gate to 0: from now on all four are his, the policy applies nothing */
    agx_rnd_cfg_set(&c, AGX_RK_TA_PMFLAG, 0);
    agx_rnd_grow_hand(autos, AGX_RK_TA_PMFLAG);
    in = gin(&c, autos, 137);
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.hand, (unsigned)AGX_GROW_HAND_GATE);
    CHECK(!p.on);
    agx_rnd_grow_apply(&c, autos, &p, 1); /* the values of the policy's own go (also PM_BLOCKS of an allocated heap), the operator's gate 0 stays */
    CHECK(!c.set[AGX_RK_PM_BLOCKS] && !c.set[AGX_RK_PM_EXPOSE] && !c.set[AGX_RK_GROW]);
    CHECK(c.set[AGX_RK_TA_PMFLAG] && c.v[AGX_RK_TA_PMFLAG] == 0);
    /* the heap was allocated with 128 blocks: planning again keeps that as the maximum, whatever the pool says now */
    agx_rnd_cfg_reset(&c);
    for (unsigned i = 0; i < AGX_RK_COUNT; i++)
        autos[i] = 0;
    in = gin(&c, autos, 137);
    agx_rnd_grow_plan(&in, &p);
    agx_rnd_grow_apply(&c, autos, &p, 0);
    in = gin(&c, autos, 10);
    in.allocated = 1;
    in.pmb_bytes = 128u * 0x80000u;
    agx_rnd_grow_plan(&in, &p);
    CHECK_EQ(p.blocks, 128u);
    CHECK_EQ(p.limit, AGX_GROW_LIM_ALLOC);
    CHECK(p.on);
    /* off (the old behaviour, or the operator took the group): every value the policy put there goes, PM_BLOCKS of an allocated heap too (it then lists the old 4 blocks) */
    p.on = 0;
    agx_rnd_grow_apply(&c, autos, &p, 1);
    CHECK(!c.set[AGX_RK_PM_EXPOSE] && !c.set[AGX_RK_TA_PMFLAG] && !c.set[AGX_RK_GROW] && !c.set[AGX_RK_PM_BLOCKS]);
    CHECK(!autos[AGX_RK_PM_BLOCKS] && !autos[AGX_RK_GROW]);
    /* on again over an allocated heap: PM_BLOCKS comes back as the allocation says */
    in = gin(&c, autos, 10);
    in.allocated = 1;
    in.pmb_bytes = 128u * 0x80000u;
    agx_rnd_grow_plan(&in, &p);
    agx_rnd_grow_apply(&c, autos, &p, 1);
    CHECK(c.set[AGX_RK_PM_BLOCKS] && c.v[AGX_RK_PM_BLOCKS] == 128 && c.set[AGX_RK_GROW]);
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_PM_BLOCKS), 4u); /* the table (the driver's) defaults are untouched */
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_TA_PMFLAG), 0u);
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_GROW), 0u);
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_PM_EXPOSE), 0u);
}

TEST(a_container_load_never_sets_the_growth_group_knobs) {
    uint8_t rec[0x9d8];
    struct agx_rnd_cfg c;

    memset(rec, 0xa5, sizeof rec);
    agx_rnd_cfg_reset(&c);
    (void)agx_rpl_knobs_keep(rec, sizeof rec, &c, 1);
    CHECK(!c.set[AGX_RK_PM_BLOCKS] && !c.set[AGX_RK_PM_EXPOSE] && !c.set[AGX_RK_TA_PMFLAG] && !c.set[AGX_RK_GROW] && !c.set[AGX_RK_PM_BLOCK_BYTES]);
    (void)agx_rpl_knobs_keep(rec, sizeof rec, &c, 0);
    CHECK(!c.set[AGX_RK_PM_BLOCKS] && !c.set[AGX_RK_PM_EXPOSE] && !c.set[AGX_RK_TA_PMFLAG] && !c.set[AGX_RK_GROW]);
    /* and what the policy put there survives the load and the unload bookkeeping of a container (cfg_pre / cfg_post only restore the knobs the load changed) */
    agx_rnd_cfg_set(&c, AGX_RK_GROW, 1);
    (void)agx_rpl_knobs_keep(rec, sizeof rec, &c, 1);
    CHECK(c.set[AGX_RK_GROW] && c.v[AGX_RK_GROW] == 1);
}

/* PERF.md item 1 (RtmZeroNeed): the zeroed / cleaned part of the RTM buffer */
TEST(rtm_zero_span_is_the_whole_buffer_unless_switched_on_with_a_known_history) {
    const uint64_t buf = 0x400000;

    CHECK_EQ(agx_rnd_rtm_zero_span(buf, 0, 1, 0x14000, 1, 0), buf);        /* switch off: as before */
    CHECK_EQ(agx_rnd_rtm_zero_span(buf, 1, 0, 0x14000, 1, 0), buf);        /* no valid layout */
    CHECK_EQ(agx_rnd_rtm_zero_span(buf, 1, 1, 0x14000, 0, 0), buf);        /* first job of this buffer: content unknown */
    CHECK_EQ(agx_rnd_rtm_zero_span(buf, 1, 1, 0x14000, 1, 0x14000), 0x14000u); /* 1920x1080 after 1920x1080 */
    CHECK_EQ(agx_rnd_rtm_zero_span(buf, 1, 1, 0x14000, 1, 0x38000), 0x38000u); /* smaller after a 3840x2160 job: what that one wrote is zeroed too */
    CHECK_EQ(agx_rnd_rtm_zero_span(buf, 1, 1, 0x14001, 1, 0), 0x18000u);   /* rounded up to the 16 KiB page */
    CHECK_EQ(agx_rnd_rtm_zero_span(buf, 1, 1, 0x500000, 1, 0), buf);       /* never past the buffer */
}

/* UMA: the per-job MAX_COUNT of the page-reserve registers 0xa5a8 (3D) / 0xa5a0 (TA) = clamp(word2 / 3, 0x60, 0x200), packed with RELOAD 0x40 and MIN 0x20 */
TEST(uma_page_reserve_max_count_is_clamped_word2_over_three_and_packed) {
    struct agx_rnd_cfg c;
    uint8_t rec[0xa00];

    CHECK_EQ(agx_rpl_ptc_max(0), 0x60u);
    CHECK_EQ(agx_rpl_ptc_max(0x2ab), 0xe3u); /* 683 / 3 = 227 */
    CHECK_EQ(agx_rpl_ptc_max(0x30b), 0x103u);
    CHECK_EQ(agx_rpl_ptc_max(0x1ea), 0xa3u);
    CHECK_EQ(agx_rpl_ptc_max(0x120), 0x60u);       /* exactly 0x60 * 3 */
    CHECK_EQ(agx_rpl_ptc_max(0x11f), 0x60u);       /* below: the floor */
    CHECK_EQ(agx_rpl_ptc_max(0x600), 0x200u);      /* exactly the cap */
    CHECK_EQ(agx_rpl_ptc_max(0xffffffffu), 0x200u);
    CHECK_EQ(agx_rnd_ptc_reg(0), 0x6000400020ull); /* 0 = the reset value */
    CHECK_EQ(agx_rnd_ptc_reg(0x60), 0x6000400020ull);
    CHECK_EQ(agx_rnd_ptc_reg(0xe3), 0x000000e300400020ull);
    CHECK_EQ(agx_rnd_ptc_reg(0x103), 0x0000010300400020ull);
    CHECK_EQ(agx_rnd_ptc_reg(0xa3), 0x000000a300400020ull);
    /* the user block: 3D word at rec + 0x560, TA word at rec + 0x150 */
    memset(rec, 0, sizeof rec);
    rec[0x560] = 0x0b; rec[0x561] = 0x03; /* 0x30b */
    rec[0x150] = 0xea; rec[0x151] = 0x01; /* 0x1ea */
    memset(&c, 0, sizeof c);
    (void)agx_rpl_knobs(rec, sizeof rec, &c);
    CHECK(c.set[AGX_RK_K3_828] && c.v[AGX_RK_K3_828] == 0x103);
    CHECK(c.set[AGX_RK_TA_PTC] && c.v[AGX_RK_TA_PTC] == 0xa3);
    /* UmaReserveFixed: neither knob is derived, both stay at the constant */
    memset(&c, 0, sizeof c);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_UMA_FIXED, 1), AGX_OK);
    (void)agx_rpl_knobs(rec, sizeof rec, &c);
    CHECK(!c.set[AGX_RK_K3_828] && !c.set[AGX_RK_TA_PTC]);
    /* UmaReserveFixed >= 2: both forced, clamped */
    memset(&c, 0, sizeof c);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_UMA_FIXED, 0x200), AGX_OK);
    (void)agx_rpl_knobs(rec, sizeof rec, &c);
    CHECK(c.v[AGX_RK_K3_828] == 0x200 && c.v[AGX_RK_TA_PTC] == 0x200);
    memset(&c, 0, sizeof c);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_UMA_FIXED, 5), AGX_OK);
    (void)agx_rpl_knobs(rec, sizeof rec, &c);
    CHECK(c.v[AGX_RK_K3_828] == 0x60 && c.v[AGX_RK_TA_PTC] == 0x60);
    /* a hand-set value wins with keep */
    memset(&c, 0, sizeof c);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_K3_828, 0x200), AGX_OK);
    (void)agx_rpl_knobs_keep(rec, sizeof rec, &c, 1);
    CHECK_EQ(c.v[AGX_RK_K3_828], 0x200);
}
