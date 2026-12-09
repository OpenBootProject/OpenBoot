// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_gg: the GLOBALGEN support-bit mask (a safety switch: a path whose bit is clear must stay off). */
#include <stddef.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "agx3c.h"

TEST(gg_default_is_the_proven_set_until_set)
{
    /* GGBITS (package 201): the 34 bits that were in the default of packages 199 and 200 are retired.  GGRETIRE2: the 20 bits that were in the default of both package 202 and
     * package 203 with no OUT / NEUTRAL / regression note are retired too (RTVIEW, OCCL, GENMIPS, COPYFMT, GENMIPS3D, LAYOUT3D, MRTFIX, DROPZ, D24BIAS, RTVLAYER1, INSTBASE, LOADZERO,
     * D16COPY, SOSTREAMS, CLIPCULLU, LOADMX, ZONLYPIPE, PSATOM, PSUAVF, LOOPSTW: unconditional code, #retired lines in gg_bits.tsv).  Rollback of one bit = the default minus the bit;
     * rollback of a retirement itself = swap to package 203.  What is left in the default: package 203's FMTALL, ALULINK, ZCMPREF, ZVALSTRIDE, IOREG, SOCOUNT, SAMPTEX, ARRPAGES,
     * ARRSLICE, ONED2D, SRGBRD, RTV3DTYPE2D and MSAA3's MSAAFIX3.  Whole-suite hwtry run ht1129T074909 (package 203): 141 / 22 / 2 against 132 / 31 / 2, no test worse.  TSLOOP
     * (depth_stencil_sampling 24 -> 28, gather_c 27 -> 28), the MSAA set (R11), LOAD32CLR / TEXPASS838 / HIRES / MSBLW6 / DEPTHUP / ZCLRPASS / ZPLACE / ZVALLOAD / ZVALCLAMP / ZVALCUBE /
     * ZNULLPS / the UAV bits stay opt-in. */
    /* PKG204 (RULES R9): 17 bits join the default on the whole-suite hwtry run ht1129T122739 (installed package 203 + the trunk KMD, 153 / 10 / 2 against 143 / 20 / 2, no test worse):
     * UAV set PSIMGRO PSBUFSZ PSIMGSZ PSUAVTILE, MRTVIEW H5SUB, ZVAL set DEPTHUP ZPLACE ZCLRPASS ZCLRSPLIT ZVALLOAD ZVALCLAMP ZVALCUBE ZNULLPS, PTVS0 TESS TSLOOP.  AGX_GG_D203 = the
     * default of package 203 after GGRETIRE2 (0x23ff01400000): the base of the host tests that pin the bit-clear shape. */
    CHECK_EQ(AGX_GG_D202, 0ull);
    /* GGRETIRE3: FMTALL, ALULINK, IOREG, SOCOUNT, SAMPTEX, ARRPAGES, ARRSLICE, ONED2D, SRGBRD, RTV3DTYPE2D (default of both package 203 and 204, no OUT / NEUTRAL note) are unconditional; D203 = what is left of 203's default. */
    CHECK_EQ(AGX_GG_D203, AGX_GG_ZCMPREF | AGX_GG_ZVALSTRIDE);
    CHECK_EQ(AGX_GG_DEFAULT, 0x8ef00072abdecdcull);   /* DEF219: the DEF218 default 0x4e00072abdecdc plus POOLFIT UPFAST VIDGPU RETWBOX (by NAME).  Before: 0x4e00072abdecdc = DEF218: the DEF217 default 0x4e000708adacdc plus SHAREDPLAIN HUDDEPTH MSDEPTH FRAGW (by NAME).  Before: 0x4e000708adacdc = DEF217: the DEF216 default 0x440007008000d4 plus MSAA SMPLUT S1SAMPID MSLATE MSSTORE2 BLENDAPL MSBLW6 MSRG16 MSWM0 INTRT MSBCWIN LIVESKIP (by NAME).  Before: 0x440007008000d4 = DEF216: the GGRETIRE7 default 0x44000700800000 plus PSINARR TEX3DMIP CSIMGATOM MRT4U (by NAME).  Before: 0x44000700800000 = GGRETIRE7: the 36 bits that were in the default of two or more installed packages are unconditional; what is left is TSLOOP ZCMPREF ZVALSTRIDE PSUAVTILE (kept for their notes) + LOADSRGB PIXTAB (too new).  Before: 0x3ff573f7f7905ed4 = DEF215: SPRITEFIX default 0x3fb573f7f7d05ed4 minus ALPHASPLIT plus PIXTAB (PIPESWITCH2).  Before: 0x3fb573f7f7d05ed4 = SPRITEFIX: the 214 default + LOADSRGB.  Before: 0x3fb573f3f7d05ed4 = DEF214: 212 default 0x3fb573f3f6905ed4 + PVASWAIT ALPHASPLIT (lead decision: hover / labels over ~8% DM3 fps); before that DEF212: 211 default 0x3fb573f3f6805cd4 + REGIONSPLIT BLENDSRGB; before that DEF210B: PKG210 default 0x3fb573f3f6805ed4 without BLENDSRGB (tk_shadertest_ctest hang, P210-HW); PKG210: + BLENDSRGB OPENPITCH BLITSCISSOR DEADLD; before that GGRETIRE6: PKG209's 0x3ff573fff7d05ed4 without the 10 bits retired (HIRES TEXPASS838 LDIDXENC NV12PLANES NPOT_UAV UPLOADPLAIN GSLAYER GSLAYERPS GSLAYERHW LAYERPASS), see the default comment of gg_bits.tsv */
    CHECK_EQ(AGX_GG_DEFAULT & 0x4000300800000ull, 0x4000300800000ull);   /* the 208 default 0x44000f01d01e00 without the retired numbers */
    /* PKG205 (RULES R9): LDLEVELREG LDARRREG CUBEARR (SAMPLING3), ZARRPACK ZCUBESRV (ZVAL4), VPARRAY (GEO4) join the default on the whole-suite hwtry run ht1129T155214: 159 / 4 / 2 against 153 / 10 / 2. */
    CHECK_EQ(AGX_GG_DEFAULT & AGX_GG_D203, AGX_GG_D203);
    CHECK_EQ(AGX_GG_DEFAULT & (AGX_GG_PSUAVTILE | AGX_GG_TSLOOP), AGX_GG_PSUAVTILE | AGX_GG_TSLOOP);   /* the 208 extras that stay; the other ten are retired (GGRETIRE6); PKG209's 30 bits are pinned by the exact mask above */
    CHECK_EQ(AGX_GG_DEFAULT & (AGX_GG_MSBLW6 | AGX_GG_MSAA), AGX_GG_MSBLW6 | AGX_GG_MSAA);   /* DEF217: MSAA joins (R11 met: msblend 13/13) */
    CHECK_EQ(AGX_GG_DEFAULT & (AGX_GG_MSAA | AGX_GG_SMPLUT | AGX_GG_S1SAMPID | AGX_GG_MSLATE | AGX_GG_MSSTORE2 | AGX_GG_BLENDAPL | AGX_GG_MSBLW6 | AGX_GG_MSRG16 | AGX_GG_MSWM0 | AGX_GG_INTRT | AGX_GG_MSBCWIN | AGX_GG_LIVESKIP), AGX_GG_MSAA | AGX_GG_SMPLUT | AGX_GG_S1SAMPID | AGX_GG_MSLATE | AGX_GG_MSSTORE2 | AGX_GG_BLENDAPL | AGX_GG_MSBLW6 | AGX_GG_MSRG16 | AGX_GG_MSWM0 | AGX_GG_INTRT | AGX_GG_MSBCWIN | AGX_GG_LIVESKIP);
    CHECK_EQ(AGX_GG_DEFAULT & AGX_GG_HOMECPU, 0);   /* HOMECPU stays out */
    CHECK_EQ(AGX_GG_DEFAULT & (AGX_GG_SHAREDPLAIN | AGX_GG_HUDDEPTH | AGX_GG_MSDEPTH | AGX_GG_FRAGW), AGX_GG_SHAREDPLAIN | AGX_GG_HUDDEPTH | AGX_GG_MSDEPTH | AGX_GG_FRAGW);   /* DEF218 */
    CHECK_EQ(AGX_GG_DEFAULT & (AGX_GG_POOLFIT | AGX_GG_UPFAST | AGX_GG_VIDGPU | AGX_GG_RETWBOX), AGX_GG_POOLFIT | AGX_GG_UPFAST | AGX_GG_VIDGPU | AGX_GG_RETWBOX);   /* DEF219 */
    CHECK_EQ(AGX_GG_DEFAULT & (AGX_GG_PRESENTALL | AGX_GG_SYNCTOKEN | AGX_GG_TSTEX | AGX_GG_OITCHAIN | AGX_GG_HSSPLIT | AGX_GG_VKD3DCSLOC | AGX_GG_VKD3DPSNOTEX | AGX_GG_VKD3DUAVFIRST), 0);   /* DEF218: these stay opt-in (VKD3DB: the three vkd3d bits) */
    CHECK_EQ(agx_gg_bits() & AGX_GG_GPUCLEAR, 0);
    CHECK_EQ(agx_gg_bits(), AGX_GG_DEFAULT);
    CHECK_EQ(agx_gg_bits() & AGX_GG_ZONLY_PS, 0);
    agx_gg_set(0);
    CHECK_EQ(agx_gg_bits(), 0);
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_gg_bits(), AGX_GG_DEFAULT);
}

TEST(gg_parse_takes_hex_and_decimal_and_keeps_the_default_on_garbage)
{
    CHECK_EQ(agx_gg_parse("0x1f", 7), 0x1f);
    CHECK_EQ(agx_gg_parse("5", 7), 5);
    CHECK_EQ(agx_gg_parse("0", 7), 0);
    CHECK_EQ(agx_gg_parse(NULL, 7), 7);
    CHECK_EQ(agx_gg_parse("", 7), 7);
    CHECK_EQ(agx_gg_parse("on", 7), 7);
    CHECK_EQ(agx_gg_parse("3x", 7), 7);
}

TEST(gg_mask_is_64_bits_parse_and_bit_values)
{
    CHECK_EQ(sizeof(agx_gg_bits()), 8);
    CHECK_EQ(agx_gg_parse("0x100000000", 7), 0x100000000ull);
    CHECK_EQ(agx_gg_parse("0xffffffffffffffff", 7), 0xffffffffffffffffull);
    CHECK_EQ(agx_gg_parse("4294967296", 7), 4294967296ull);
    CHECK_EQ(agx_gg_parse("0x10000000000000000", 7), 7);              /* 65 bits: out of range = the default */
    /* every bit that is still registered keeps the value it always had (a retired number is free and has no define) */
    CHECK_EQ(AGX_GG_ZONLY_PS, 1u << 1); CHECK_EQ(AGX_GG_MSAA, 1u << 15);
    CHECK_EQ(AGX_GG_GPUCLEAR, 1u << 17); CHECK_EQ(AGX_GG_INTRT, 1u << 27);
    CHECK_EQ(agx_gg_parse("0x1000000000", 7), 0x1000000000ull);
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_gg_bits(), AGX_GG_DEFAULT);
}

TEST(gg_dword_registry_value_keeps_its_low_bits_only)
{
    /* the Windows glue (agxumd_blob_win.c) widens a REG_DWORD through (uint64_t)(uint32_t): a rollback value 0xd3d stays 0xd3d, a DWORD with bit 31 does not sign-extend */
    uint32_t dw = 0x80000d3du;
    uint64_t widened = (uint64_t)(uint32_t)dw;
    CHECK_EQ(widened, 0x80000d3dull);
    CHECK_EQ((uint64_t)(uint32_t)0xd3d, 0xd3dull);
}

TEST(gg_agx3c_key_carries_the_high_bits)
{
    struct agx3c_key k;
    memset(&k, 0, sizeof k);
    CHECK_EQ(sizeof k.gg_mask, 8);
    agx_gg_set(AGX_GG_DEFAULT | (1ull << 63));
    k.gg_mask = agx_gg_bits();                                     /* what agxumd_rtc.c compile_now does */
    CHECK_EQ(k.gg_mask & 0xffffffffull, AGX_GG_DEFAULT & 0xffffffffull);
    CHECK_EQ(k.gg_mask >> 32, (AGX_GG_DEFAULT >> 32) | 0x80000000ull);
    agx_gg_set(AGX_GG_DEFAULT);
}

TEST(gg_capimpl_is_bit_42_opt_in_and_free_of_the_other_bits)
{
    CHECK_EQ(AGX_GG_CAPIMPL, 1ull << 42);
    CHECK_EQ(AGX_GG_DEFAULT & AGX_GG_CAPIMPL, 0);
    CHECK_EQ(agx_gg_parse("0x40000000000", 0), AGX_GG_CAPIMPL);
}
