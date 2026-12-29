// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Render jobs (gate 10), see agx_render.h. Static RE only: every value that is not a kext constant is a knob, labelled P / H / U. */
#include "agx_render.h"
#include "agx_render_replay.h"
#include "agx_mm.h"
#include "agx_uat.h"
#include "agx_rtkit.h"
#include "agx_winram.h"
#include <string.h>
#ifndef AGX_FBC_OFF
#include "agx_fbc_rt.h"
#endif
#ifdef AGX_HOST_TEST
#include <stdio.h>
#endif

/* AGX_RND_NO_TEXT (the EL2 image, whose .data / .bss budget is tight): the explanations and source expressions of the tables are left out; names, labels and values stay */
#ifdef AGX_RND_NO_TEXT
#ifdef AGX_HOST_TEST
#error "the host tests print the explanation strings"
#endif
#define TXT(s)
#define TXTMEM(m)
#else
#define TXT(s) s
#define TXTMEM(m) m
#endif
#define V(id) val[AGX_RK_##id]
#define NONE 0xffffu
#define ALL 0xffffffffffffffffull

/* ---- little-endian field writers ---- */
static void p8(uint8_t *b, size_t o, uint8_t v) { b[o] = v; }
static void p16(uint8_t *b, size_t o, uint32_t v) { b[o] = (uint8_t)v; b[o + 1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *b, size_t o, uint32_t v) { p16(b, o, v); p16(b, o + 2, v >> 16); }
static void p64(uint8_t *b, size_t o, uint64_t v) { p32(b, o, (uint32_t)v); p32(b, o + 4, (uint32_t)(v >> 32)); }
static uint32_t g16(const uint8_t *b, size_t o) { return b[o] | (uint32_t)b[o + 1] << 8; }
static void put(uint8_t *b, size_t o, unsigned w, uint64_t v)
{
    if (w == 1)
        p8(b, o, (uint8_t)v);
    else if (w == 2)
        p16(b, o, (uint32_t)v);
    else if (w == 4)
        p32(b, o, (uint32_t)v);
    else
        p64(b, o, v);
}

/* ---- knob table ---- */
static const struct knob_info { uint64_t dflt; char lab; TXTMEM(const char *txt;) } knobs[AGX_RK_NKNOB] = {
#define X(id, dflt, lab, txt) {(uint64_t)(dflt), lab, TXT(txt)},
    AGX_RND_KNOBS(X)
#undef X
};
/* the names are one packed string (a pointer per knob cost a relocation each in the EL2 image), found by walking */
static const char knob_names[] =
#define X(id, dflt, lab, txt) #id "\0"
    AGX_RND_KNOBS(X)
#undef X
    ;
static const char *knob_name(unsigned id)
{
    const char *p = knob_names;

    while (id--)
        while (*p++)
            ;
    return p;
}
static const struct { const char *name; char lab; TXTMEM(const char *txt;) } dinfo[] = {
    {"D_RA", 'P', TXT("GPU VA of RTM region A = RTM buffer + RA_OFF (R+0x1198 = RTM+0x2a8 + base, kext)")},
    {"D_RB", 'P', TXT("region B VA (R+0x11b0)")}, {"D_RC", 'P', TXT("region C VA (R+0x11c0)")},
    {"D_G18", 'P', TXT("RTM+0x18 = (uVar9 >> 6), kext")}, {"D_G28", 'P', TXT("RTM+0x28")}, {"D_GF0", 'P', TXT("RTM+0xf0 tile bits | teAADepthModes")},
    {"D_GF8", 'P', TXT("RTM+0xf8")}, {"D_G100", 'P', TXT("RTM+0x100 = (h-1)<<16 | (w-1)")}, {"D_G104", 'P', TXT("RTM+0x104 tiles")}, {"D_G108", 'P', TXT("RTM+0x108")}, {"D_G108L", 'P', TXT("RTM+0x108 low u32 (R+0x1240)")}, {"D_G108H", 'P', TXT("RTM+0x108 high u32 (R+0x1244)")},
    {"D_G110", 'P', TXT("RTM+0x110")}, {"D_G118", 'P', TXT("RTM+0x118 = tiles x * tiles y")}, {"D_GB8", 'P', TXT("RTM+0xb8 = samples")}, {"D_GBC", 'P', TXT("RTM+0xbc")},
    {"D_T10140", 'P', TXT("TA reg 0x10140 from the sample mode (kext)")}, {"D_T1C030", 'P', TXT("region C VA & ~0x3f | feature bit 63")},
    {"D_T1C950", 'C', TXT("user[0x45] & ~0x3f | user[0x46] << 50 (macOS 27.3 r_clear: U45 = the context-switch allocation base, U46 = 1)")}, {"D_T10150", 'C', TXT("user[0x3e]-gated value (macOS 27.3 r_clear: no depth plane, 0)")}, {"D_T10120", 'P', TXT("0x600e/2 | feature bits")},
    {"D_T10168", 'H', TXT("(layers - 1) | 0x8000 | ...")}, {"D_TA5A0", 'P', TXT("0x6000400020")}, {"D_T1C8F8", 'P', TXT("0x10c08860 (as the proven compute 0x1a458)")},
    {"D_JOBID", 'P', TXT("job id (rec +0x8ce, 3D +0x2168)")}, {"D_JOBREG", 'P', TXT("job id | JOBHI << 32 (regs 0x1ca10 0x14a0 0xa348)")},
    {"D_CTXREG", 'P', TXT("ctx << 8 | flush & 0x3f (as the proven compute 0x10200)")}, {"D_PMLIST", 'P', TXT("PM page list VA = S2+0x28 (u32 entries, 16 per 512 KiB block, buildPageList kext)")},
    {"D_PMDESC", 'P', TXT("reg 0x1c910 page-list descriptor word")}, {"D_PMN", 'U', TXT("pages in the PM list")}, {"D_HWM", 'P', TXT("HW-metrics VA | 1 (as compute 0x14070)")},
    {"D_NOTE_TA", 'P', TXT("FW VA of the TA notifier")}, {"D_NOTE_3D", 'P', TXT("FW VA of the 3D notifier")},
    {"D_PM_S1", 'P', TXT("FW VA of the PM struct at TA +0x20")}, {"D_PM_S2", 'P', TXT("FW VA of the PM struct at TA +0x28 (and 3D +0x28 when PM_SHARE)")},
    {"D_PM_S3", 'P', TXT("unused (3D +0x30 is S2)")}, {"D_PM_S4", 'P', TXT("unused (3D +0x28 is S1)")},
    {"D_PM_B8", 'P', TXT("FW VA of PM+0xb8 (TA +0x30, 3D +0x38, never read)")},
    {"D_STAMP_A_TA", 'P', TXT("stamp word A FW VA of the TA queue")}, {"D_STAMP_B_TA", 'P', TXT("stamp word B")}, {"D_STAMP_A_3D", 'P', TXT("3D stamp A")}, {"D_STAMP_B_3D", 'P', TXT("3D stamp B")},
    {"D_VAL_TA", 'P', TXT("stamp value TA")}, {"D_VAL_3D", 'P', TXT("stamp value 3D")}, {"D_TS_TA", 'P', TXT("kick TS of the TA entry (rec +0x8c6)")}, {"D_TS_3D", 'P', TXT("kick TS of the 3D entry (rec +0x2160)")},
    {"D_COUNT_TA", 'P', TXT("record counter")}, {"D_COUNT_3D", 'P', TXT("record counter")}, {"D_T3_10790", 'P', TXT("3D reg 0x10790")}, {"D_T3_A5A8", 'P', TXT("3D reg 0xa5a8")}, {"D_X4F8NZ", 'C', TXT("R3+0x4f8 != 0 (macOS 27.3 r_clear: X_4F8 = 0)")}, {"D_PMLIST_TA", 'P', TXT("reg 0x1ca30 = D_PMLIST in form PML_F_TA")}, {"D_PMLIST_TA2", 'P', TXT("reg 0x16c38 = D_PMLIST in form PML_F_TA2")}, {"D_PMLIST_3D", 'P', TXT("reg 0x1ca28 = D_PMLIST in form PML_F_3D")}, {"D_TRA", 'P', TXT("TA region A word in form TA_RFORM")}, {"D_TRB", 'P', TXT("TA region B word in form TA_RFORM")},
    {"D_OPB", 'P', TXT("TA reg 0x1ca48 = object payload buffer VA (form OPB_F) & ~0x3ff | OPB_KB << 48 (K:0xbe94a8:747-756, written when UB_248 bit 0)")},
};
_Static_assert(sizeof(dinfo) / sizeof(dinfo[0]) == AGX_RK_COUNT - AGX_RK_NKNOB, "derived table");

const char *agx_rnd_knob_name(unsigned id) { return id < AGX_RK_NKNOB ? knob_name(id) : id < AGX_RK_COUNT ? dinfo[id - AGX_RK_NKNOB].name : "?"; }
char agx_rnd_knob_label(unsigned id) { return id < AGX_RK_NKNOB ? knobs[id].lab : id < AGX_RK_COUNT ? dinfo[id - AGX_RK_NKNOB].lab : '?'; }
const char *agx_rnd_knob_text(unsigned id)
{
#ifdef AGX_RND_NO_TEXT
    (void)id;
    return "";
#else
    return id < AGX_RK_NKNOB ? knobs[id].txt : id < AGX_RK_COUNT ? dinfo[id - AGX_RK_NKNOB].txt : "";
#endif
}
uint64_t agx_rnd_knob_default(unsigned id) { return id < AGX_RK_NKNOB ? knobs[id].dflt : 0; }

void agx_rnd_cfg_reset(struct agx_rnd_cfg *c)
{
    for (unsigned i = 0; i < AGX_RK_COUNT; i++) {
        c->v[i] = 0;
        c->set[i] = 0;
    }
}

agx_status agx_rnd_cfg_set(struct agx_rnd_cfg *c, unsigned id, uint64_t v)
{
    if (!c || id >= AGX_RK_COUNT)
        return AGX_EINVAL;
    c->v[id] = v;
    c->set[id] = 1;
    return AGX_OK;
}

uint32_t agx_rnd_buf_bytes(const struct agx_rnd_cfg *c, unsigned b)
{
    uint64_t w = c->set[AGX_RK_RT_W] ? c->v[AGX_RK_RT_W] : knobs[AGX_RK_RT_W].dflt, h = c->set[AGX_RK_RT_H] ? c->v[AGX_RK_RT_H] : knobs[AGX_RK_RT_H].dflt;
    uint64_t nb = c->set[AGX_RK_PM_BLOCKS] ? c->v[AGX_RK_PM_BLOCKS] : knobs[AGX_RK_PM_BLOCKS].dflt;
    uint64_t bb = c->set[AGX_RK_PM_BLOCK_BYTES] ? c->v[AGX_RK_PM_BLOCK_BYTES] : knobs[AGX_RK_PM_BLOCK_BYTES].dflt;
    uint64_t rt = (w * h * 4 + AGX_UAT_PAGE - 1) & ~(AGX_UAT_PAGE - 1);

    switch (b) {
    case AGX_RB_KQ_TA:
    case AGX_RB_KQ_3D:
        return AGX_KSM_QUEUE_BYTES;
    case AGX_RB_PMB:
        return (uint32_t)((nb * bb + AGX_UAT_PAGE - 1) & ~(AGX_UAT_PAGE - 1));
    case AGX_RB_RTM: {
        uint64_t rb = c->set[AGX_RK_RTM_BYTES] ? c->v[AGX_RK_RTM_BYTES] : knobs[AGX_RK_RTM_BYTES].dflt;

        if (((c->set[AGX_RK_TA_2CL] ? c->v[AGX_RK_TA_2CL] : knobs[AGX_RK_TA_2CL].dflt) & 1) && rb < 0x40000u)
            rb = 0x40000u; /* TA_2CL: room for the cluster buffers at RTM+0x10000..+0x23080 */
        return rb >= 0x10000u && rb <= 0x400000u ? (uint32_t)((rb + AGX_UAT_PAGE - 1) & ~(AGX_UAT_PAGE - 1)) : 0x10000u;
    }
    case AGX_RB_CSW:
    case AGX_RB_USER:
        return 0x10000u;
    case AGX_RB_RT:
        return (uint32_t)(rt ? rt : AGX_UAT_PAGE);
    case AGX_RB_OPB: {
        uint64_t ob = c->set[AGX_RK_OPB_BYTES] ? c->v[AGX_RK_OPB_BYTES] : knobs[AGX_RK_OPB_BYTES].dflt;

        return ob >= AGX_UAT_PAGE && ob <= 0x400000u ? (uint32_t)((ob + AGX_UAT_PAGE - 1) & ~(AGX_UAT_PAGE - 1)) : (uint32_t)AGX_UAT_PAGE;
    }
    default:
        return (uint32_t)AGX_UAT_PAGE;
    }
}

/* IEEE float32 bits of 1.732051f / (float)n (n < 2^24), round to nearest even, integer arithmetic only (no FP in the EL2 build); n = 0 gives the constant the kext
 * stores in that case (0x38ddb3d7, kext). 1.732051f = 0x3fddb3d9, mantissa 0xddb3d9 (24 bits with the hidden one). */
static uint32_t f32_sqrt3_div(uint32_t n)
{
    const uint64_t a = 0xddb3d9ull;
    uint64_t num = a << 40, q, rem, mant, low;
    unsigned m = 0, sh;

    if (n == 0)
        return 0x38ddb3d7u;
    q = num / n;
    rem = num % n;
    for (unsigned i = 0; i < 64; i++)
        if (q >> i)
            m = i;
    sh = m - 23; /* q >= 2^47 for n < 2^24, so m >= 47 */
    mant = q >> sh;
    low = q & ((1ull << sh) - 1);
    if (low > (1ull << (sh - 1)) || (low == (1ull << (sh - 1)) && (rem || (mant & 1))) )
        mant++;
    if (mant == (1ull << 24)) {
        mant >>= 1;
        m++;
    }
    /* value = a * 2^-23 / n = q * 2^-63 / ... : q = a * 2^40 / n, so value = q * 2^-63 */
    return (uint32_t)(((m - 63 + 127) << 23) | (mant & 0x7fffff));
}

/* ---- geometry: halComputeGeometry kext, one sample, one pass ---- */
agx_status agx_rnd_geom(const uint64_t *val, struct agx_rnd_geom *g)
{
    uint32_t w = (uint32_t)V(RT_W), h = (uint32_t)V(RT_H), tw = (uint32_t)V(TILE_W), th = (uint32_t)V(TILE_H), layers = (uint32_t)V(LAYERS);
    uint32_t u11, u12, u1, u2, u3, u4, i34, u9, u10, t3, t4;

    uint32_t smp = (uint32_t)V(SAMPLES), l2 = smp == 2 ? 1 : smp == 4 ? 2 : smp == 8 ? 3 : 0;

    if ((smp != 1 && smp != 2 && smp != 4 && smp != 8) || V(PASSES) != 1 || (tw != 16 && tw != 32) || (th != 16 && th != 32) || !w || !h || !layers || w > 0x8000 || h > 0x8000)
        return AGX_EINVAL;
    u11 = (w + 0x1f) >> 5;
    u12 = (h + 0x1f) >> 5;
    u1 = ((u11 + 3) >> 2) + 3;
    u3 = u1 & 0x7fffffc;
    u2 = ((u12 + 3) >> 2) + 3;
    u4 = u2 & 0x7fffffc;
    i34 = (u3 << 2) << (tw == 16);
    u9 = i34 * ((u4 * 4) << (th == 16)) * 5;
    u10 = (u4 * 4 * i34) << (th == 16);
    g->r18 = u9 >> 6;
    g->a_bytes = (uint64_t)layers * u9;
    g->r28 = (u10 >> 3) & 0x3ffffff;
    g->b_bytes = layers < 2 ? 0 : 0x100;
    g->c_bytes = ((uint32_t)(V(ACCEL6B8) >> 11) ^ 0xffffffffu) & 0x200u;
    g->r100 = h * 0x10000u - 0x10000u | (w - 1);
    g->r104 = u12 * 0x1000u - 0x1000u | (u11 - 1);
    g->r114 = g->r104;
    g->r118 = u12 * u11;
    g->r110 = u4 * u3;
    g->rf0 = (th == 32 ? 0x8000u : 0x4000u) | (tw == 32 ? 0x2000u : 0x1000u) | (V(GEO_AA) ? V(GEO_AA) : l2); /* teAADepthModes[log2 samples] = {0,1,2,3} */
    g->rf8 = V(GEO_4C) | V(GEO_50) << 4 | (smp > 1 ? V(GEO_SPOS) & ~0xffull : 0); /* sample 0 in bits 7:0, samples 1..7 in the bytes above (be8104) */
    /* RTM+0x108 (NEON ushl with {11,20} / {20,11}, kext/e0, OR 3x): per 32-bit lane x << 11 | x << 20 | 3x, x = u3 (low) / u4 (high) */
    g->r108 = V(GEO_108) ? V(GEO_108) : ((uint64_t)(u3 << 11 | u3 << 20 | u3 * 3) | (uint64_t)(u4 << 20 | u4 << 11 | u4 * 3) << 32);
    g->rc8 = f32_sqrt3_div(w);
    g->rcc = f32_sqrt3_div(h);
    t3 = u3 << (tw == 16);
    t4 = u4 << (th == 16);
    g->rb8 = (uint32_t)V(SAMPLES);
    g->rbc = ((t3 < 2 ? 1 : t3) & 0x7fd) << 16 | ((t4 < 2 ? 1 : t4) & 0x7fd);
    return AGX_OK;
}

/* ---- resolve ---- */
agx_status agx_rnd_resolve(const struct agx_rnd_cfg *c, const struct agx_rnd_lay *lay, uint64_t val[AGX_RK_COUNT])
{
    struct agx_rnd_geom g;
    uint64_t v, desc, pmn, rcva;
    agx_status st;
    unsigned qta, q3d;

    if (!c || !lay || !val)
        return AGX_EINVAL;
    for (unsigned i = 0; i < AGX_RK_COUNT; i++)
        val[i] = i < AGX_RK_NKNOB ? knobs[i].dflt : 0;
    /* layout defaults of knobs */
    val[AGX_RK_U0] = lay->gpu[AGX_RB_STREAM];
    /* the context-switch words as macOS 27.3 sets them (r_clear): U45 = allocation base, U0C = base + 0x980, U0D = base + 0xc0 (VAs inside one allocation) */
    val[AGX_RK_U0C] = lay->gpu[AGX_RB_CSW] + 0x980;
    val[AGX_RK_U0D] = lay->gpu[AGX_RB_CSW] + 0xc0;
    val[AGX_RK_U45] = lay->gpu[AGX_RB_CSW];
    val[AGX_RK_C_1D8] = lay->gpu[AGX_RB_CSW] + 0x8000;
    val[AGX_RK_RT_VA] = lay->gpu[AGX_RB_RT];
    val[AGX_RK_R3_21E1] = c->set[AGX_RK_CTX] ? c->v[AGX_RK_CTX] : 0;
    for (unsigned i = 0; i < AGX_RK_NKNOB; i++)
        if (c->set[i])
            val[i] = c->v[i];
    if (V(TA_PAIR)) { /* TA rec +0x79c / +0x7a8 = the 3D kick of this pass (processRender kext; recovery F:0xf99c) */
        if (!c->set[AGX_RK_TA_R79C])
            val[AGX_RK_TA_R79C] = V(Q_3D);
        if (!c->set[AGX_RK_TA_R7A8])
            val[AGX_RK_TA_R7A8] = lay->ts_3d & 0xffffffffffull;
        if (!c->set[AGX_RK_TA_R7B0])
            val[AGX_RK_TA_R7B0] = (lay->ts_3d >> 40) & 0xff;
    }
    if (V(TA_2CL) & 1) { /* the macOS two-cluster TA: every value only when its knob is not set */
        static const struct { uint16_t k; uint32_t off; } cb[] = {{AGX_RK_R11C8, 0x10000}, {AGX_RK_R11E8, 0x20000}, {AGX_RK_R11F0, 0x21000}, {AGX_RK_R11F8, 0x22000}, {AGX_RK_TA_XV0, 0x23000}};

        for (unsigned i = 0; i < sizeof cb / sizeof cb[0]; i++)
            if (!c->set[cb[i].k])
                val[cb[i].k] = lay->gpu[AGX_RB_RTM] + cb[i].off;
        if (!c->set[AGX_RK_TA_XR0])
            val[AGX_RK_TA_XR0] = 0x1c920;
        if (!c->set[AGX_RK_RTM_D8])
            val[AGX_RK_RTM_D8] = 0x200440;
        if (!c->set[AGX_RK_RTM_E0])
            val[AGX_RK_RTM_E0] = 4;
        if ((V(TA_2CL) & 2) && !c->set[AGX_RK_ACCEL6B8])
            val[AGX_RK_ACCEL6B8] |= 1ull << 21;
    }
    if ((int32_t)V(UMA_SLOT) >= 0) { /* UMA_ST: the records' UMA pool firmware state (F:0x1e8d8 reads +0x7c of it on a kind-2 completion without a null check) */
        if ((V(UMA_ST) & 1) && !c->set[AGX_RK_TA_R92E])
            val[AGX_RK_TA_R92E] = lay->fw[AGX_RB_PMS] + AGX_RND_PM_UMAST;
        if ((V(UMA_ST) & 2) && !c->set[AGX_RK_R3_21C8])
            val[AGX_RK_R3_21C8] = lay->fw[AGX_RB_PMS] + AGX_RND_PM_UMAST3;
    }
    if (!c->set[AGX_RK_C_1C8]) /* macOS 27.3: {width, height} u32 each */
        val[AGX_RK_C_1C8] = V(RT_H) << 32 | (V(RT_W) & 0xffffffffull);
    /* geometry and the derived values; a set derived id overrides */
    st = agx_rnd_geom(val, &g);
    if (st != AGX_OK)
        g = (struct agx_rnd_geom){0};
    /* region offsets in the RTM ring resource, first job (updateRenderTarget kext): A at the cursor, B after A (rounded to 4 KiB), C after B */
    if (st == AGX_OK) {
        if (!c->set[AGX_RK_RB_OFF])
            val[AGX_RK_RB_OFF] = V(RA_OFF) + ((g.a_bytes + 0xfffull) & ~0xfffull);
        if (!c->set[AGX_RK_RC_OFF])
            val[AGX_RK_RC_OFF] = V(RB_OFF) + g.b_bytes;
        if (!c->set[AGX_RK_RTM_C8])
            val[AGX_RK_RTM_C8] = g.rc8;
        if (!c->set[AGX_RK_RTM_CC])
            val[AGX_RK_RTM_CC] = g.rcc;
        if (!c->set[AGX_RK_RTM_B0])
            val[AGX_RK_RTM_B0] = g.rf8; /* one sample: RTM+0xb0 and +0xf8 are the same expression */
    }
    if (V(K3_FORM) && st == AGX_OK) { /* the kext's 3D words (generateRegisterListFor3D kext); a K3_ knob set by hand wins */
        uint64_t tb = (V(TILE_W) == 32 ? 0x2000u : 0x1000u) | (V(TILE_H) == 32 ? 0x8000u : 0x4000u);   /* R3+0x4d4 / +0x4d8 == 0x20 (bdb114:166-173) */
        uint64_t w = (V(K3_FORM) == 2 ? 0x76011ull : 0x36011ull) | (V(ACCEL6B8) & 0x100000ull) | (V(LAYERS) > 1 ? 1ull << 32 : 0) | (tb >> 12) << 38 |
                     0x200ull << 28 /* R3+0x980 neither 2 nor 3 (one sample) */ | (V(X_4F8) ? 0x400000000ull : 0) | ((uint64_t)g.r114 & 0x3ff) << 42 |
                     ((uint64_t)(g.r114 >> 12) & 0x3ff) << 52;

        if (!c->set[AGX_RK_K3_16068])
            val[AGX_RK_K3_16068] = w;
        if (!c->set[AGX_RK_K3_10008]) /* tile-size bits | log2 samples from R3+0x900 = RTM+0xb8 (kext: 2 -> |1, 4 -> |2, 8 -> |3): 0xa000 at 32x32 1x, 0x6002 at 32x16 4x */
            val[AGX_RK_K3_10008] = tb | (V(SAMPLES) == 2 ? 1u : V(SAMPLES) == 4 ? 2u : V(SAMPLES) == 8 ? 3u : 0u);
        if (!c->set[AGX_RK_K3_160A8]) /* R3+0x8cb = 0: the accel+0x11544 / +0x1154c formula; both words have no writer in the static analysis (I: 0) */
            val[AGX_RK_K3_160A8] = V(K3_FORM) == 2 ? 0x20 : 0;
        if (!c->set[AGX_RK_K3_10038]) /* 0x200 | 0x80 (R3+0x980 / +0x981 neither 2 nor 3) | layers > 1; bits 16..21 = R3+0x8c5 / 0x8c8.. user flags stay 0 (set K3_10038 by hand) */
            val[AGX_RK_K3_10038] = 0x280 | (V(LAYERS) > 1);
    }
    pmn = (V(PM_EXPOSE) && V(PM_EXPOSE) < V(PM_BLOCKS) ? V(PM_EXPOSE) : V(PM_BLOCKS)) * V(PM_BLOCK_BYTES) / 0x1000;
    rcva = lay->gpu[AGX_RB_RTM] + V(RC_OFF);
    val[AGX_RK_D_RA] = lay->gpu[AGX_RB_RTM] + V(RA_OFF);
    val[AGX_RK_D_RB] = lay->gpu[AGX_RB_RTM] + V(RB_OFF);
    val[AGX_RK_D_RC] = rcva;
    val[AGX_RK_D_G18] = g.r18;
    val[AGX_RK_D_G28] = g.r28;
    val[AGX_RK_D_GF0] = g.rf0;
    val[AGX_RK_D_GF8] = g.rf8;
    val[AGX_RK_D_G100] = g.r100;
    val[AGX_RK_D_G104] = g.r104;
    val[AGX_RK_D_G108] = g.r108;
    val[AGX_RK_D_G108L] = g.r108 & 0xffffffffull;
    val[AGX_RK_D_G108H] = g.r108 >> 32;
    val[AGX_RK_D_G110] = g.r110;
    val[AGX_RK_D_G118] = g.r118;
    val[AGX_RK_D_GB8] = g.rb8;
    val[AGX_RK_D_GBC] = g.rbc;
    val[AGX_RK_D_T10140] = 0x200; /* R+0x980 == 1 sample: neither 2 nor 3 */
    {
        uint64_t tsub = V(TA_RFORM) == 1 ? AGX_RND_PG_ALIAS : 0; /* TA_RFORM 1: the TA's "for user process" form, VA - 0x1000000000 */

        val[AGX_RK_D_TRA] = val[AGX_RK_D_RA] - tsub;
        val[AGX_RK_D_TRB] = val[AGX_RK_D_RB] - tsub;
        val[AGX_RK_D_T1C030] = ((rcva - tsub) & ~0x3full) | ((uint64_t)(~(uint32_t)(V(ACCEL6B8) >> 21) & 1)) << 63;
    }
    val[AGX_RK_D_T1C950] = (V(U45) & ~0x3full) | (V(U46) & 0xffffffffull) << 50;
    val[AGX_RK_D_T10150] = V(U3E) == 0 ? 0 : (V(U44) << 8 | 1);
    val[AGX_RK_D_T10120] = 2 | ((V(ACCEL6B8) >> 7) & 0x200);
    /* TA reg 0x10168 (kext): (R+0x11b8 - 1) | 0x8000, and for more than one layer | 0x4000 | (R+0x1176 bit 0 ? 0x2000 : 0x1000); R+0x1176 and R3+0x8c5 are both the user flag byte rec + 0x820 bit 0
     * (b9102c:1353-1355), which is bit 16 of K3_10038 here (LAYERED5: the 0x1000 was assumed for every layered pass, Apple's passes have the bit set, 113 of 145 captured records) */
    val[AGX_RK_D_T10168] = (uint64_t)(V(LAYERS) - 1) | 0x8000 | (V(LAYERS) > 1 ? 0x4000 | ((val[AGX_RK_K3_10038] >> 16) & 1 ? 0x2000 : 0x1000) : 0);
    val[AGX_RK_D_TA5A0] = agx_rnd_ptc_reg(V(TA_PTC)); /* UMA: MAX_COUNT from the user block (0 = the reset value 0x60) */
    val[AGX_RK_D_T1C8F8] = 0x10c08860ull;
    /* reg 0x1ca48 (K:0xbe94a8:747-756): (R+0x15e0 & ~0x3ff) | R+0x15e8 << 48; R+0x15e0 = payload buffer VA, R+0x15e8 = per-mGPU KiB (bindAndRetainMeshRenderingBuffers K:0xc25eb0) */
    val[AGX_RK_D_OPB] = ((lay->gpu[AGX_RB_OPB] - (V(OPB_F) == 1 ? AGX_RND_PG_ALIAS : 0)) & ~0x3ffull) | (V(OPB_KB) & 0xffffull) << 48;
    val[AGX_RK_D_JOBID] = lay->job;
    val[AGX_RK_D_JOBREG] = (lay->job & 0xffffffffull) | V(JOBHI) << 32;
    val[AGX_RK_D_CTXREG] = V(CTX) << 8 | (V(FLUSH) & 0x3f);
    val[AGX_RK_D_PMLIST] = (lay->gpu[AGX_RB_PML] + (V(PM_SS) ? AGX_RND_PML_SS : 0x1000)) & ~0x3full; /* S2+0x28 & ~0x3f: the PM scene state (PM_SS 0: the page list, the old guess) */
    /* reg 0x1c910 = the 40-bit form of S2+0 | 1 (kext); S2+0 = PM_V, else the PML+0 word in the PM_VAFORM form (agx_rnd_pm_fill writes the same) */
    v = c->set[AGX_RK_PM_V] ? c->v[AGX_RK_PM_V] : agx_rnd_pm_addr(val, lay->gpu[AGX_RB_PML], lay->fw[AGX_RB_PML]);
    desc = (agx_rnd_hw40(v) & 0xfffffffffeull) | 1;
    val[AGX_RK_D_PMDESC] = desc;
    val[AGX_RK_D_PMN] = pmn;
    if (!c->set[AGX_RK_PM_LIMIT])
        val[AGX_RK_PM_LIMIT] = pmn;
    val[AGX_RK_D_HWM] = (lay->hwm_gpu & 0x7ffffffffc0ull) | 1;
    val[AGX_RK_D_NOTE_TA] = lay->fw[AGX_RB_TA] + AGX_RND_TA_NOTE;
    val[AGX_RK_D_NOTE_3D] = lay->fw[AGX_RB_3D] + AGX_RND_3D_NOTE;
    val[AGX_RK_D_PM_S1] = lay->fw[AGX_RB_PMS] + AGX_RND_PM_S1;
    val[AGX_RK_D_PM_S2] = lay->fw[AGX_RB_PMS] + AGX_RND_PM_S2;
    val[AGX_RK_D_PM_S3] = lay->fw[AGX_RB_PMS] + AGX_RND_PM_S3;
    val[AGX_RK_D_PM_S4] = lay->fw[AGX_RB_PMS] + AGX_RND_PM_S4;
    val[AGX_RK_D_PM_B8] = lay->fw[AGX_RB_PMS] + AGX_RND_PM_B8;
    qta = (unsigned)V(Q_TA);
    q3d = (unsigned)V(Q_3D);
    val[AGX_RK_D_STAMP_A_TA] = lay->stamp_fw + 4ull * qta;
    val[AGX_RK_D_STAMP_B_TA] = lay->stamp_fw + AGX_KSM_STAMP_B + 4ull * qta;
    val[AGX_RK_D_STAMP_A_3D] = lay->stamp_fw + 4ull * q3d;
    val[AGX_RK_D_STAMP_B_3D] = lay->stamp_fw + AGX_KSM_STAMP_B + 4ull * q3d;
    val[AGX_RK_D_VAL_TA] = lay->val_ta;
    val[AGX_RK_D_VAL_3D] = lay->val_3d;
    val[AGX_RK_D_TS_TA] = lay->ts_ta;
    val[AGX_RK_D_TS_3D] = lay->ts_3d;
    val[AGX_RK_D_COUNT_TA] = lay->count_ta;
    val[AGX_RK_D_COUNT_3D] = lay->count_3d;
    val[AGX_RK_D_X4F8NZ] = V(X_4F8) != 0;
    val[AGX_RK_D_T3_10790] = V(K3_10790);
    val[AGX_RK_D_T3_A5A8] = agx_rnd_ptc_reg(V(K3_828));
    for (unsigned i = AGX_RK_NKNOB; i < AGX_RK_COUNT; i++)
        if (c->set[i])
            val[i] = c->v[i];
    { /* the three PM-list registers from one base (D_PMLIST), each in its own form (ta-forms-report.md) */
        static const uint16_t reg[3] = {AGX_RK_D_PMLIST_TA, AGX_RK_D_PMLIST_TA2, AGX_RK_D_PMLIST_3D}, form[3] = {AGX_RK_PML_F_TA, AGX_RK_PML_F_TA2, AGX_RK_PML_F_3D};

        for (unsigned i = 0; i < 3; i++)
            if (!c->set[reg[i]])
                val[reg[i]] = val[form[i]] == 2 ? 0 : val[form[i]] == 1 ? agx_rnd_hw40(V(D_PMLIST)) : V(D_PMLIST);
    }
    if (V(GTP) && st == AGX_OK) { /* updateGtpOnlyBuffers + loadRenderTargetMemoryData kext */
        uint64_t tiles = (uint64_t)g.r28 << 3; /* ex * ey (RTM+0x28 = that >> 3) */
        struct agx_rnd_rtm_lay rl;

        if (!c->set[AGX_RK_R11A8])
            val[AGX_RK_R11A8] = V(NCORE) * V(LAYERS) * (tiles << 3);
        if (agx_rnd_rtm_layout(val, &rl) != AGX_OK)
            rl.gtp_off = AGX_RND_GTP_OFF; /* cannot happen after agx_rnd_geom succeeded above */
        if (!c->set[AGX_RK_R1180])
            val[AGX_RK_R1180] = lay->gpu[AGX_RB_RTM] + rl.gtp_off - (V(TA_RFORM) == 1 ? AGX_RND_PG_ALIAS : 0); /* TA_RFORM: R+0x1180 is a vt+0x160 value too */
        if (!c->set[AGX_RK_R1188])
            val[AGX_RK_R1188] = lay->gpu[AGX_RB_RTM] + rl.gtp_off; /* kext: the full GPU VA (kext); the FW VA form stays reachable through the R1188 knob */
    }
    return st;
}

uint64_t agx_rnd_rtm_zero_span(uint64_t buf_bytes, _Bool on, _Bool lay_ok, uint64_t need, _Bool hw_ok, uint64_t hw)
{
    uint64_t z;

    if (!on || !lay_ok || !hw_ok)
        return buf_bytes;
    z = need > hw ? need : hw;
    z = (z + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1);
    return z < buf_bytes ? z : buf_bytes;
}

agx_status agx_rnd_rtm_layout(const uint64_t *val, struct agx_rnd_rtm_lay *l)
{
    struct agx_rnd_geom g;
    uint64_t ea, eb, ec, end, off, need;
    agx_status st = agx_rnd_geom(val, &g);

    if (st != AGX_OK || !l)
        return st != AGX_OK ? st : AGX_EINVAL;
    ea = V(RA_OFF) + g.a_bytes;
    eb = V(RB_OFF) + g.b_bytes;
    ec = V(RC_OFF) + g.c_bytes;
    end = ea > eb ? ea : eb;
    end = end > ec ? end : ec;
    l->regions_end = end;
    l->gtp_bytes = V(GTP) ? V(R11A8) : 0;
    off = (end + 0x3fffull) & ~0x3fffull;
    if (off < AGX_RND_GTP_OFF)
        off = AGX_RND_GTP_OFF;
    if ((V(TA_2CL) & 1) && l->gtp_bytes && off + l->gtp_bytes > 0x10000ull && off < 0x24000ull)
        off = 0x24000ull; /* the cluster buffers (RTM+0x10000..+0x23080) come first */
    l->gtp_off = off;
    need = end;
    if (l->gtp_bytes && off + l->gtp_bytes > need)
        need = off + l->gtp_bytes;
    if ((V(TA_2CL) & 1) && need < 0x24000ull)
        need = 0x24000ull;
    l->need = (need + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1);
    return AGX_OK;
}

/* ---- the record and list tables ---- */
struct ent { uint32_t reg; uint8_t flag; uint16_t k; uint64_t m; uint16_t k2; uint8_t sh2; uint64_t c; TXTMEM(const char *src;) };
#define E(reg, f, k, s) {reg, f, AGX_RK_##k, ALL, NONE, 0, 0, s}
#define EM(reg, f, k, m, s) {reg, f, AGX_RK_##k, m, NONE, 0, 0, s}
#define EC(reg, f, c, s) {reg, f, NONE, 0, NONE, 0, c, s}
#define E2(reg, f, k, m, k2, sh, s) {reg, f, AGX_RK_##k, m, AGX_RK_##k2, sh, 0, s}

static uint64_t ent_val(const struct ent *e, const uint64_t *val)
{
    uint64_t v = e->c;

    if (e->k != NONE)
        v |= val[e->k] & e->m;
    if (e->k2 != NONE)
        v |= val[e->k2] << e->sh2;
    return v;
}
static char ent_label(const struct ent *e)
{
    char a = e->k == NONE ? 'P' : agx_rnd_knob_label(e->k), b = e->k2 == NONE ? 'P' : agx_rnd_knob_label(e->k2);

    return a == 'U' || b == 'U' ? 'U' : a == 'H' || b == 'H' ? 'H' : a == 'C' || b == 'C' ? 'C' : 'P';
}

/* TA list: kext order of kext (0x1c920 only with more than one pass: not built); entries 0..86 are the kick segment (rec+0x38), 87..89 the tail */
static const struct ent ta_list[] = {
    E(0x10140, 1, D_T10140, TXT("R+0x980 sample mode")),
    E(0x1c038, 1, D_TRA, TXT("R+0x1198 = RTM+0x2a8 region A (form TA_RFORM)")), E(0x1c9c8, 0, D_TRA, TXT("same")), E(0x1c040, 1, R11C8, TXT("R+0x11c8 (multi-pass)")), E(0x1c9d0, 0, R11C8, TXT("same")),
    E(0x1c0a0, 1, R1180, TXT("R+0x1180")),
    E(0x1c030, 1, D_T1C030, TXT("R+0x11c0 & ~0x3f | feature<<63")), E(0x1c9c0, 0, D_T1C030, TXT("same")),
    E(0x1c050, 1, U17, TXT("user[0x17]")), EM(0x1c060, 1, U18, 0xffff, TXT("user[0x18] u16")),
    E(0x10148, 1, D_GF0, TXT("R+0x1228 = RTM+0xf0")), E(0x10138, 1, D_GF8, TXT("R+0x1230 = RTM+0xf8")),
    E(0x10110, 1, U0C, TXT("user[0xc]")), E(0x1c9b0, 0, U0C, TXT("user[0xc]")), E(0x10118, 1, U0D, TXT("user[0xd]")), E(0x1c9b8, 0, U0D, TXT("user[0xd]")),
    EC(0x1c958, 0, 1, TXT("const")), E(0x1c950, 0, D_T1C950, TXT("user[0x45] & ~0x3f | user[0x46]lo << 50")), EC(0x1c930, 0, 0, TXT("const")),
    EM(0x1c880, 0, U0, ~3ull, TXT("user[0] & ~3: VDM stream VA")),
    E(0x1c948, 0, R11E8, TXT("R+0x11e8")), E(0x1c888, 0, R11F0, TXT("R+0x11f0")), E(0x1c890, 0, RTM_D8, TXT("R+0x1210 = RTM+0xd8")), E(0x1c918, 0, RTM_E0, TXT("R+0x1218 = RTM+0xe0")),
    E(0x1c078, 1, D_TRB, TXT("R+0x11b0 = RTM+0x2b0 region B (form TA_RFORM)")), E(0x1c9d8, 0, D_TRB, TXT("same")), E(0x1c088, 1, R11D0, TXT("R+0x11d0")), E(0x1c9e0, 0, R11D0, TXT("same")),
    EM(0x16c40, 1, R11F8, ~0x7full, TXT("R+0x11f8 & ~0x7f")), EM(0x1ca40, 0, R11F8, ~0x7full, TXT("same")), E(0x1c9a8, 0, RTM_E8, TXT("R+0x1220 = RTM+0xe8")),
    E(0x10150, 1, D_T10150, TXT("user[0x3e] gate, user[0x44] << 8 | 1")),
    EM(0x1c198, 1, U3E, ~0xffull, TXT("user[0x3e] & ~0xff")), EM(0x1c1a0, 1, U3F, ~0xffull, TXT("user[0x3f]")), EM(0x1c1a8, 1, U40, ~0xffull, TXT("user[0x40]")),
    EM(0x1c1b0, 1, U41, ~0xffull, TXT("user[0x41]")), EM(0x1c1b8, 1, U42, ~0xffull, TXT("user[0x42]")),
    E(0x0d498, 1, U2D, TXT("user[0x2d]")),
    EC(0x0d418, 1, 1ull | 2ull << 32, TXT("accel vt+0x1100/0x1108 (dupm 1/2, as compute)")),
    E(0x0a5a0, 1, D_TA5A0, TXT("R+0x1160 == 0")),
    E(0x1c8f8, 0, D_T1C8F8, TXT("0x10c08860 + flags")),
    E(0x1c0b0, 1, D_G18, TXT("R+0x11a0 = RTM+0x18")), E(0x1c850, 0, D_G18, TXT("same")),
    EC(0x10130, 1, 0x88, TXT("const")),
    E(0x10120, 1, D_T10120, TXT("0x600e/2 | accel bits")),
    E(0x10128, 1, D_G100, TXT("R+0x1238 = RTM+0x100")), E(0x101b8, 1, D_G104, TXT("R+0x123c = RTM+0x104")), E(0x1c068, 1, D_G108L, TXT("R+0x1240 = RTM+0x108 lo")),
    E(0x1c070, 1, D_G108H, TXT("R+0x1244 = RTM+0x108 hi")), E(0x1c080, 1, D_G110, TXT("R+0x1248 = RTM+0x110")), E(0x1c0a8, 1, D_G28, TXT("R+0x1190 = RTM+0x28")),
    E(0x1ca50, 0, D_G104, TXT("R+0x123c")), E(0x1ca58, 0, D_GF0, TXT("R+0x1228")), E(0x1ca60, 0, D_T10140, TXT("= 0x10140")), E(0x1ca70, 0, D_G108L, TXT("R+0x1240")),
    E(0x1ca78, 0, D_G108H, TXT("R+0x1244")), E(0x1ca68, 0, D_G110, TXT("R+0x1248")),
    EC(0x10170, 1, 0x100, TXT("const")), E(0x10168, 1, D_T10168, TXT("(R+0x11b8 - 1) | 0x8000 | ...")),
    EC(0x1c8e0, 0, ALL, TXT("const ~0")), EC(0x1c8e8, 0, ALL, TXT("const ~0")), EM(0x101e0, 1, U47, 0x7f, TXT("user[0x47] & 0x7f")), EM(0x1c9e8, 0, D_T10168, 0x47ff, TXT("0x10168 & 0x47ff")),
    E(0x1a098, 1, U50, TXT("user[0x50]")), E(0x1a0a0, 1, U51, TXT("user[0x51]")), E(0x1a068, 1, U52, TXT("user[0x52]")), E(0x1a070, 1, U53, TXT("user[0x53]")), E(0x1a0c8, 1, U54, TXT("user[0x54]")),
    E(0x1a0d0, 1, U55, TXT("user[0x55]")),
    E(0x101c8, 1, TA_101C8, TXT("R+0x1558 & ~0x1f0000 | R+0x1560 << 16")), E(0x0d470, 1, TA_D470, TXT("R+0x1568")),
    EM(0x1a0f0, 1, TA_1A0F0, ~7ull, TXT("R+0x157c & ~7")), {0x1a148, 1, AGX_RK_U56, 0xffffff, AGX_RK_TA_1574, 24, 0, TXT("user[0x56] & 0xffffff | (R+0x1574 >> 3) << 24")},
    E(0x10798, 1, TA_10798, TXT("R+0x1590 flag clear: 0xff0000")),
    E(0x1c830, 0, PM_PAGES, TXT("R+0x1250")),
    E(0x1ca30, 0, D_PMLIST_TA, TXT("*(R+0x1268)+0x28 & ~0x3f, form PML_F_TA")), E(0x16c38, 1, D_PMLIST_TA2, TXT("same, form PML_F_TA2")), E(0x1c910, 0, D_PMDESC, TXT("page-list descriptor word")),
    E(0x1ca10, 0, D_JOBREG, TXT("job id | R+0x8a4 << 32")), E(0x014a0, 1, D_JOBREG, TXT("same")), E(0x0a348, 1, D_JOBREG, TXT("same")),
    E(0x0a738, 1, TA_A738, TXT("R+0xfb0 flag clear")),
    E(0x10208, 1, D_CTXREG, TXT("R+0x12a0 & 0x3f | ctx << 8")), E(0x1c9f0, 0, D_CTXREG, TXT("same")), E(0x14320, 0, D_CTXREG, TXT("same")),
    E(0x14308, 0, UMA_SLOT, TXT("s32 R+0x1418 UMA slot")), E(0x14318, 0, D_HWM, TXT("HW metrics FW VA | 1")),
    /* tail, after rec+0x38 */
    EC(0x0a738, 1, 0, TXT("const 0")), EM(0x1c880, 0, U0C, ~3ull, TXT("user[0xc] & ~3 (second write of 0x1c880)")), {0x1c898, 0, AGX_RK_TA_R85E, ALL, NONE, 0, 1, TXT("rec+0x85e | 1")},
};
#define TA_N (sizeof(ta_list) / sizeof(ta_list[0]))
#define TA_KICK 87u

/* 3D list 0, kext; entries 0..87 = rec+0x80, 88..89 = rec+0x82/0x84 (90 in all), 90..91 tail (rec+0x88 = 92) */
static const struct ent r3_list[] = {
    EC(0x01738, 1, 1, TXT("const")),
    E(0x10008, 1, K3_10008, TXT("5th argument lost: tile-size bits")),
    E(0x15378, 1, C_C0, TXT("common+0xc0")), E(0x15380, 1, C_C8, TXT("common+0xc8")), E(0x153b0, 1, C_D0, TXT("common+0xd0")), E(0x153b8, 1, C_D8, TXT("common+0xd8")), E(0x15368, 1, C_A0, TXT("common+0xa0")), E(0x15370, 1, C_A8, TXT("common+0xa8")),
    E(0x15130, 1, RTM_C8, TXT("R3+0x918 = RTM+0xc8")), E(0x15138, 1, RTM_CC, TXT("R3+0x91c = RTM+0xcc")),
    E(0x100a0, 1, D_X4F8NZ, TXT("R3+0x4f8 != 0")), EM(0x15068, 1, X_4F8, ~0xffull, TXT("R3+0x4f8 & ~0xff")), EM(0x15070, 1, X_500, ~0xffull, TXT("R3+0x500 & ~0xff")), EM(0x16058, 0, X_508, ~0xffull, TXT("R3+0x508 & ~0xff")),
    E(0x10018, 1, RTM_B0, TXT("R3+0x8f0 = RTM+0xb0")), E(0x16468, 1, D_GBC, TXT("R3+0x908 = RTM+0xbc")), E(0x16030, 0, D_GBC, TXT("same")),
    E(0x16470, 1, D_G104, TXT("R3+0x90c = RTM+0x114 = (tiles y - 1) << 12 | (tiles x - 1) (K:0xbdb114:297-300, set by K:0xb55a2c:28)")),
    E(0x10790, 1, D_T3_10790, TXT("0x200000ff0200 | R3+0xb80 << 24 | R3+0x838 << 25")),
    EM(0x16098, 0, D_RC, ~0x3full, TXT("R3+0x8e8 & ~0x3f = region C")),
    E(0x15020, 1, C_1C0, TXT("common+0x1c0")), E(0x15210, 1, C_1C8, TXT("common+0x1c8")), E(0x15048, 1, C_1D0, TXT("common+0x1d0")), E(0x10050, 1, C_1B8, TXT("common+0x1b8")),
    E(0x0d490, 1, C_2A8, TXT("common+0x2a8")), EC(0x0d428, 1, 1ull | 2ull << 32, TXT("dupm min | max << 32")), E(0x0a5a8, 1, D_T3_A5A8, TXT("R3+0x828")),
    E(0x15320, 1, C_110, TXT("common+0x110")), E(0x15300, 1, C_368, TXT("common+0x368 u32")), E(0x15308, 1, X_7DC, TXT("R3+0x7dc")), EM(0x15310, 1, X_4F0, ~0xfull, TXT("R3+0x4f0 & ~0xf")),
    E(0x15318, 1, C_F8, TXT("common+0xf8")), E(0x15348, 1, C_100, TXT("common+0x100")), E(0x15350, 1, C_108, TXT("common+0x108")),
    E(0x15328, 1, C_118, TXT("common+0x118")), E(0x15330, 1, C_140, TXT("common+0x140")), E(0x15338, 1, C_168, TXT("common+0x168")), E(0x15340, 1, C_190, TXT("common+0x190")),
    E(0x15230, 1, C_120, TXT("common+0x120")), E(0x15220, 1, C_148, TXT("common+0x148")), E(0x15238, 1, C_170, TXT("common+0x170")), E(0x15228, 1, C_198, TXT("common+0x198")),
    E(0x15400, 1, C_128, TXT("common+0x128")), E(0x15420, 1, C_150, TXT("common+0x150")), E(0x15408, 1, C_178, TXT("common+0x178")), E(0x15428, 1, C_1A0, TXT("common+0x1a0")),
    E(0x153c0, 1, C_130, TXT("common+0x130")), E(0x15410, 1, C_138, TXT("common+0x138")), E(0x153c8, 1, C_158, TXT("common+0x158")),
    E(0x15430, 1, C_160, TXT("common+0x160")), E(0x153d0, 1, C_180, TXT("common+0x180")), E(0x15418, 1, C_188, TXT("common+0x188")),
    E(0x153d8, 1, C_1A8, TXT("common+0x1a8 = stencil tag plane, store (K:0xbdb114 writes reg 87000 = 0x153d8 from R3+0x748; was mis-read as 0x15458)")), E(0x15438, 1, C_1B0, TXT("common+0x1b0")),
    E(0x16428, 1, D_RA, TXT("R3+0x8d8 = region A")), E(0x16060, 0, D_RB, TXT("R3+0x8e0 = region B")), {0x16430, 1, NONE, 0, AGX_RK_D_G18, 26, 0, TXT("R3+0x92c << 26 (RTM+0x18)")},
    E(0x10038, 1, K3_10038, TXT("packed flags and sample bits")),
    EC(0x16020, 0, 0, TXT("const")), EC(0x16450, 1, 0, TXT("const")), EC(0x15358, 1, 0, TXT("const")),
    E(0x16138, 0, K3_16138, TXT("R3+0x830 ? 0x8a60 : ... | flags")), E(0x16460, 1, C_1D8, TXT("common+0x1d8")), E(0x16090, 0, C_1D8, TXT("same")),
    EM(0x101e8, 1, K3_AC8, 0x7f, TXT("R3+0xac8 & 0x7f")), E(0x160a8, 0, K3_160A8, TXT("tile-config word")), E(0x16068, 0, K3_16068, TXT("mode word 0x76011 / 0x36011 | ...")),
    E(0x1a0a8, 1, C_3A0, TXT("common+0x3a0")), E(0x1a0b0, 1, C_3A8, TXT("common+0x3a8")), E(0x1a078, 1, C_3B0, TXT("common+0x3b0")), E(0x1a080, 1, C_3B8, TXT("common+0x3b8")),
    E(0x1a0d8, 1, C_3C0, TXT("common+0x3c0")), E(0x1a0e0, 1, C_3C8, TXT("common+0x3c8")),
    E2(0x101c0, 1, K3_B48, ~0x1f0000ull, K3_B50, 16, TXT("R3+0xb48 & ~0x1f0000 | R3+0xb50 << 16")), E(0x0d468, 1, K3_B58, TXT("R3+0xb58")), EM(0x1a0f8, 1, K3_B6C, ~7ull, TXT("R3+0xb6c & ~7")),
    {0x1a150, 1, AGX_RK_C_3D0, 0xffffff, AGX_RK_K3_B64, 24, 0, TXT("common+0x3d0 & 0xffffff | (R3+0xb64 >> 3) << 24")},
    E(0x160e0, 0, D_JOBREG, TXT("job id | R3+0x8a4 << 32")), E(0x01498, 1, D_JOBREG, TXT("same")), E(0x0a340, 1, D_JOBREG, TXT("same")),
    E(0x1c838, 0, PM_PAGES, TXT("R3+0x938")), EM(0x1ca28, 0, D_PMLIST_3D, ~0xfull, TXT("*(R3+0x950)+0x28 & ~0xf, form PML_F_3D")),
    EC(0x0a740, 1, 0, TXT("(R3+0x448 & 1) flag clear")),
    E(0x10210, 1, D_CTXREG, TXT("ctx << 8 | flush id")), E(0x10420, 0, D_CTXREG, TXT("same")), E(0x14048, 0, UMA_SLOT, TXT("s32 R3+0xb98")), E(0x14080, 0, D_HWM, TXT("HW metrics | 1")),
    EC(0x01730, 1, 1, TXT("const")),
    /* after rec+0x80 */
    EC(0x0a740, 1, 0, TXT("const 0")), EC(0x16020, 0, 1, TXT("const 1")),
    EC(0x160a8, 0, 0x20, TXT("const 0x20")), EC(0x16068, 0, 0x40000, TXT("const 0x40000")),
};
#define R3_N (sizeof(r3_list) / sizeof(r3_list[0]))
#define R3_KICK 88u

static const struct fld { uint16_t off; uint8_t w; uint16_t k; TXTMEM(const char *src;) } ta_rec[] = {
    {0x004, 8, AGX_RK_D_COUNT_TA, TXT("cmdqueue+0x628 counter")}, {0x00c, 4, AGX_RK_CTX, TXT("R+0x1294 context id")}, {0x010, 8, AGX_RK_D_NOTE_TA, TXT("R+0x198 notifier FW VA")},
    {0x018, 4, AGX_RK_PM_PAGES, TXT("R+0x1250")}, {0x01c, 4, AGX_RK_PM_1D4, TXT("R+0x1278 = PM+0x1d4")},
    {0x020, 8, AGX_RK_D_PM_S1, TXT("S1 = translate(R+0x1258)")}, {0x028, 8, AGX_RK_D_PM_S2, TXT("S2 = translate(R+0x1260)")}, {0x030, 8, AGX_RK_D_PM_B8, TXT("translate(R+0x1270) = PM+0xb8")},
    {0x048, 4, AGX_RK_TA_R48, TXT("R+0x12a0")},
    {0x780, 8, AGX_RK_R1188, TXT("R+0x1188")}, {0x788, 8, AGX_RK_R11A8, TXT("R+0x11a8")}, {0x79c, 8, AGX_RK_TA_R79C, TXT("R+0x1510")}, {0x7a4, 4, AGX_RK_TA_R7A4, TXT("R+0x1518 & 1")},
    {0x7a8, 8, AGX_RK_TA_R7A8, TXT("R+0x1520 & 0xffffffffff")}, {0x7b0, 1, AGX_RK_TA_R7B0, TXT("R+0x1520 >> 40")}, {0x7b1, 1, AGX_RK_TA_R7B0, TXT("same")},
    {0x7b6, 8, AGX_RK_U2, TXT("user[2]")}, {0x7be, 8, AGX_RK_U3, TXT("user[3]")}, {0x7d6, 8, AGX_RK_U0C, TXT("user[0xc]")},
    {0x85e, 8, AGX_RK_TA_R85E, TXT("computed from RTM geometry")},
    {0x86a, 4, AGX_RK_TA_R86A, TXT("R+0x8a0 & 1")}, {0x86e, 4, AGX_RK_TA_R86E, TXT("R+0x8a4")}, {0x872, 4, AGX_RK_TA_R872, TXT("R+0x8a8")}, {0x876, 4, AGX_RK_TA_R876, TXT("R+0x8ac")},
    {0x892, 4, AGX_RK_TA_PMFLAG, TXT("R+0x1174 & 1")}, {0x89a, 4, AGX_RK_TA_R89A, TXT("R+0x1177 & 1")}, {0x89e, 4, AGX_RK_TA_R89E, TXT("mode")},
    {0x8a6, 8, AGX_RK_D_STAMP_A_TA, TXT("stamp word A FW VA")}, {0x8ae, 8, AGX_RK_D_STAMP_B_TA, TXT("stamp word B FW VA")}, {0x8b6, 4, AGX_RK_D_VAL_TA, TXT("stamp value")},
    {0x8ba, 4, AGX_RK_Q_TA, TXT("stamp index = chan+0x18")}, {0x8be, 4, AGX_RK_TA_R8BE, TXT("chan+0x38")}, {0x8c2, 4, AGX_RK_TA_R8C2, TXT("R+0x48 != 0")},
    {0x8c6, 8, AGX_RK_D_TS_TA, TXT("R+0xe60 HW TS | payload << 40")}, {0x8ce, 8, AGX_RK_D_JOBID, TXT("R+0xe38 job id")}, {0x8d6, 4, AGX_RK_TA_R8D6, TXT("R+0x1290")},
    {0x8fe, 8, AGX_RK_TA_R8FE, TXT("R+0x8b0 min start time pointer")}, {0x906, 8, AGX_RK_TA_R906, TXT("read by firmware, no kext writer")},
    {0x92e, 8, AGX_RK_TA_R92E, TXT("R+0x1428 UMA pool FW state")}, {0x947, 8, AGX_RK_TA_R947, TXT("R+0x1298")}, {0x98f, 1, AGX_RK_TA_R98F, TXT("flags byte")},
};
static const struct fld r3_rec[] = {
    {0x004, 8, AGX_RK_D_COUNT_3D, TXT("cmdqueue+0x628 counter")}, {0x00c, 4, AGX_RK_CTX, TXT("R3+0x154 context id")}, {0x020, 8, AGX_RK_D_NOTE_3D, TXT("R3+0x198 notifier FW VA")},
    {0x028, 8, AGX_RK_D_PM_S1, TXT("translate(R3+0x940) = TA R+0x1258 = S1 (same struct as TA +0x20, kext)")}, {0x030, 8, AGX_RK_D_PM_S2, TXT("translate(R3+0x948) = *(PM+0xa8)[PM+0x2c] = S2 (same as TA +0x28, kext)")}, {0x038, 8, AGX_RK_D_PM_B8, TXT("translate(R3+0x958) = PM+0xb8")},
    {0x040, 8, AGX_RK_D_RA, TXT("R3+0x8d8")}, {0x048, 8, AGX_RK_RTM_B0, TXT("R3+0x8f0")}, {0x050, 4, AGX_RK_D_GB8, TXT("R3+0x900")}, {0x054, 4, AGX_RK_D_GBC, TXT("R3+0x908")},
    {0x060, 4, AGX_RK_RTM_C0, TXT("R3+0x910")}, {0x064, 4, AGX_RK_RTM_C4, TXT("R3+0x914")}, {0x068, 4, AGX_RK_RTM_C8, TXT("R3+0x918")}, {0x06c, 4, AGX_RK_RTM_CC, TXT("R3+0x91c")},
    {0x070, 4, AGX_RK_RTM_D0, TXT("R3+0x920")}, {0x074, 4, AGX_RK_RTM_D4, TXT("R3+0x924")}, {0x078, 4, AGX_RK_D_G118, TXT("R3+0x930 = RTM+0x118")},
    {0x2110, 4, AGX_RK_R3_2110, TXT("R3+0x8ac")}, {0x2140, 8, AGX_RK_D_STAMP_A_3D, TXT("stamp word A FW VA")}, {0x2148, 8, AGX_RK_D_STAMP_B_3D, TXT("stamp word B")},
    {0x2150, 4, AGX_RK_D_VAL_3D, TXT("stamp value")}, {0x2154, 4, AGX_RK_Q_3D, TXT("stamp index")}, {0x2158, 4, AGX_RK_R3_CHAN38, TXT("chan+0x38")}, {0x2160, 8, AGX_RK_D_TS_3D, TXT("HW TS | payload << 40")},
    {0x2168, 8, AGX_RK_D_JOBID, TXT("R3+0x100 job id")}, {0x2170, 4, AGX_RK_R3_2170, TXT("R3+0x150")}, {0x21e1, 8, AGX_RK_R3_21E1, TXT("R3+0x158 ctx | generation")},
    {0x2209, 4, AGX_RK_R3_2209, TXT("R3+0xc68")}, {0x21c8, 8, AGX_RK_R3_21C8, TXT("UMA pool FW state")}, {0x220d, 1, AGX_RK_R3_220D, TXT("R3+0xc6c")}, {0x222e, 1, AGX_RK_R3_222E, TXT("flags byte")},
};
#define TA_FLDS (sizeof(ta_rec) / sizeof(ta_rec[0]))
#define R3_FLDS (sizeof(r3_rec) / sizeof(r3_rec[0]))

static size_t put_list(uint8_t *l, size_t cap, const struct ent *e, size_t n, const uint64_t *val, size_t first)
{
    for (size_t i = 0; i < n; i++) {
        size_t o = (first + i) * 12;

        if (o + 12 > cap)
            return first + i;
        p32(l, o, (e[i].reg & 0x3fff8u) | (e[i].flag & 1u));
        p64(l, o + 4, ent_val(&e[i], val));
    }
    return first + n;
}

/* K3_RANGE: the kext's conditional pair 0x10048 / 0x15078 (K:0xbdb114:845-870 3D, K:0xbd9160:660-680 TA) */
static size_t put_range(uint8_t *l, size_t cap, const uint64_t *val, size_t first)
{
    uint64_t lo = V(U818) & 0xffffffffull, hi = V(U818) >> 32;
    uint64_t v[2] = {(lo > 0x3ffe ? 0x3fff : lo) | (hi > 0x3ffe ? 0x3fff : hi) << 16, (lo == 0 ? 0x10u : 0) | (hi >= 0x3fff ? 0x20u : 0)};
    const uint32_t reg[2] = {0x10048, 0x15078};

    for (unsigned i = 0; i < 2; i++) {
        size_t o = (first + i) * 12;

        if (o + 12 > cap)
            return first + i;
        p32(l, o, reg[i] | 1u);
        p64(l, o + 4, v[i]);
    }
    return first + 2;
}

agx_status agx_ksm_ta_reglist(const uint64_t *val, uint64_t rec_gpu, void *rec)
{
    uint8_t *r = rec;
    size_t n;

    if (!val || !rec || !rec_gpu)
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_TA_LIST_BYTES; i++)
        r[AGX_TA_LIST0_OFF + i] = 0;
    {
        size_t at = 0; /* entry 0x1c830 of the kick segment: the kext writes 0x1ca48 right before it when R+0x15f0 (user +0x248 bit 0) is set */

        while (at < TA_KICK && ta_list[at].reg != 0x1c830)
            at++;
        n = put_list(r + AGX_TA_LIST0_OFF, AGX_TA_LIST_BYTES, ta_list, at, val, 0);
        if ((V(UB_248) & 1) && (n + 1) * 12 <= AGX_TA_LIST_BYTES) {
            p32(r + AGX_TA_LIST0_OFF, n * 12, 0x1ca48);
            p64(r + AGX_TA_LIST0_OFF, n * 12 + 4, V(D_OPB));
            n++;
        }
        n = put_list(r + AGX_TA_LIST0_OFF, AGX_TA_LIST_BYTES, ta_list + at, TA_KICK - at, val, n);
    }
    if (V(K3_RANGE) >= 2)
        n = put_range(r + AGX_TA_LIST0_OFF, AGX_TA_LIST_BYTES, val, n);
    { /* TA_XR0..1 / TA_XV0..1: probe entries appended to the kick segment */
        static const uint16_t xr[2] = {AGX_RK_TA_XR0, AGX_RK_TA_XR1}, xv[2] = {AGX_RK_TA_XV0, AGX_RK_TA_XV1};

        for (unsigned i = 0; i < 2; i++)
            if (val[xr[i]] && (n + 1) * 12 <= AGX_TA_LIST_BYTES) {
                p32(r + AGX_TA_LIST0_OFF, n * 12, (uint32_t)val[xr[i]]);
                p64(r + AGX_TA_LIST0_OFF, n * 12 + 4, val[xv[i]]);
                n++;
            }
    }
    p16(r, 0x38, (uint32_t)n);
    n = put_list(r + AGX_TA_LIST0_OFF, AGX_TA_LIST_BYTES, ta_list + TA_KICK, TA_N - TA_KICK, val, n);
    p16(r, 0x3a, (uint32_t)n);
    p16(r, 0x3c, (uint32_t)n);
    p64(r, 0x760, rec_gpu + AGX_TA_LIST0_OFF);
    p16(r, 0x768, (uint32_t)n);
    return AGX_OK;
}

agx_status agx_ksm_ta_record(const uint64_t *val, uint64_t rec_gpu, void *rec)
{
    uint8_t *r = rec;

    if (!val || !rec || !rec_gpu)
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_TA_REC_BYTES; i++)
        r[i] = 0;
    p32(r, 0, AGX_REC_TA);
    for (size_t i = 0; i < TA_FLDS; i++)
        put(r, ta_rec[i].off, ta_rec[i].w, val[ta_rec[i].k]);
    return agx_ksm_ta_reglist(val, rec_gpu, rec);
}

/* 3D lists 1-3 (R3_SPM): write3DRCEBufferSPMPhase kext (llvm-objdump checked at 0xbe757c..0xbe7690 and 0xbe7e24), phase 1 = first partial pass,
 * 2 = later partial passes, 3 = final pass after partial passes. The firmware runs list 0 plus the list the selector at kick +0x148 names (F:0x18628 sets 1 / 2 and appends
 * 0x16428 / 0x16060 / 0x1ca28 = the saved TE position, F:0x1896c sets 3 after a partial pass; that list 0 also runs is H). x10038 = the list-0 value of 0x10038
 * (the kext keeps it at rec+0x1f58). R3+0x8cf (segment byte +0x1b8 bit 0, = TA_PMFLAG) makes every phase the empty pass {0x160a8 = 0x20, 0x16068 = 0x40000}. */
static size_t spm_e(uint8_t *l, size_t cap, size_t n, uint32_t reg, unsigned flag, uint64_t v)
{
    if ((n + 1) * 12 > cap)
        return n;
    p32(l, n * 12, (reg & 0x3fff8u) | (flag & 1u));
    p64(l, n * 12 + 4, v);
    return n + 1;
}

size_t agx_rnd_spm_list(const uint64_t *val, uint64_t x10038, unsigned phase, void *list, size_t cap)
{
    uint8_t *l = list;
    size_t n = 0;
    unsigned b7; /* phase 1: no load of the intermediates (no background pair, no A-form planes, no 0x15308) */
    uint64_t b16, z;

    if (!val || !list || phase < 1 || phase > 3)
        return 0;
    if ((V(TA_PMFLAG) & 1) && V(R3_SPM) != 3) { /* R3_SPM 3: keep the lists populated with the gate on */
        n = spm_e(l, cap, n, 0x160a8, 0, 0x20);
        return spm_e(l, cap, n, 0x16068, 0, 0x40000);
    }
    if (phase != 3) {
        n = spm_e(l, cap, n, 0x15378, 1, V(UB_708));
        n = spm_e(l, cap, n, 0x15380, 1, V(UB_710));
        n = spm_e(l, cap, n, 0x153b0, 1, V(UB_708));
        n = spm_e(l, cap, n, 0x153b8, 1, V(UB_710));
    }
    if (phase != 1) {
        n = spm_e(l, cap, n, 0x15368, 1, V(UB_6E8));
        n = spm_e(l, cap, n, 0x15370, 1, V(UB_6F0));
        b7 = 0;
        b16 = phase == 3 ? (V(UB_7D8) >> 8 & 1) << 16 : 0;
    } else {
        b7 = 1;
        b16 = V(UB_7A8) || V(C_190) ? 0x10000 : (V(UB_7D8) & 1) << 16;
    }
    if (V(R3_SPM) == 2) /* experiment: 0x10038 bit 16 in every phase (HW #1399 read bit 16 = 0 as "no tile is shaded"; the kext clears it in lists 2 and 3) */
        b16 = 0x10000;
    n = spm_e(l, cap, n, 0x10038, 1, b16 | (x10038 & ~0xf0000ull) | 0x200000);
    if (phase == 3) {
        if (V(C_F0))
            n = spm_e(l, cap, n, 0x16060, 0, V(C_F0));
    } else {
        n = spm_e(l, cap, n, 0x15330, 1, V(UB_7A8));
        n = spm_e(l, cap, n, 0x153c8, 1, V(UB_7B0));
        n = spm_e(l, cap, n, 0x15340, 1, V(UB_7B8));
        n = spm_e(l, cap, n, 0x153d8, 1, V(UB_7C0));
        n = spm_e(l, cap, n, 0x15420, 1, V(C_128));
        n = spm_e(l, cap, n, 0x15430, 1, V(C_138));
        n = spm_e(l, cap, n, 0x15428, 1, V(C_178));
        n = spm_e(l, cap, n, 0x15438, 1, V(C_188));
        n = spm_e(l, cap, n, 0x15220, 1, V(UB_7C8));
        n = spm_e(l, cap, n, 0x15228, 1, V(UB_7D0));
    }
    if (!b7)
        n = spm_e(l, cap, n, 0x15308, 1, (V(X_7DC) & 0xffffffffull) | 0x200);
    if (phase == 3) {
        n = spm_e(l, cap, n, 0x153b0, 1, V(C_C0));
        n = spm_e(l, cap, n, 0x153b8, 1, V(C_C8));
        z = V(C_F8);
    } else {
        z = V(C_F8) | (V(UB_7A8) ? 0x80000 : 0) | (V(UB_7B8) ? 0x40000 : 0);
        z = (z & 0xf0fffffffffffebfull) | (V(UB_7B0) ? 0x40 : 0) | (V(UB_7C0) ? 0x100 : 0);
    }
    if (!b7) {
        n = spm_e(l, cap, n, 0x15328, 1, V(UB_7A8));
        n = spm_e(l, cap, n, 0x153c0, 1, V(UB_7B0));
        n = spm_e(l, cap, n, 0x15338, 1, V(UB_7B8));
        n = spm_e(l, cap, n, 0x153d0, 1, V(UB_7C0));
        z |= (V(C_118) ? 0x8000 : 0) | (V(C_168) ? 0x4000 : 0);
    }
    n = spm_e(l, cap, n, 0x15318, 1, z);
    return spm_e(l, cap, n, 0x15348, 1, b7 ? V(C_100) : V(C_100) & ~0x4040ull);
}

agx_status agx_ksm_3d_reglist(const uint64_t *val, uint64_t rec_gpu, void *rec)
{
    uint8_t *r = rec;
    size_t n;

    if (!val || !rec || !rec_gpu)
        return AGX_EINVAL;
    for (size_t i = 0; i < 4 * 0x720u; i++)
        r[AGX_3D_LIST_OFF(0) + i] = 0;
    n = put_list(r + AGX_3D_LIST_OFF(0), 0x700, r3_list, R3_KICK, val, 0);
    if (V(K3_RANGE))
        n = put_range(r + AGX_3D_LIST_OFF(0), 0x700, val, n);
    { /* K3_XR0..3 / K3_XV0..3: probe entries appended to the kick segment */
        static const uint16_t xr[4] = {AGX_RK_K3_XR0, AGX_RK_K3_XR1, AGX_RK_K3_XR2, AGX_RK_K3_XR3}, xv[4] = {AGX_RK_K3_XV0, AGX_RK_K3_XV1, AGX_RK_K3_XV2, AGX_RK_K3_XV3};

        for (unsigned i = 0; i < 4; i++)
            if (val[xr[i]] && (n + 1) * 12 <= 0x700) {
                p32(r + AGX_3D_LIST_OFF(0), n * 12, (uint32_t)val[xr[i]]);
                p64(r + AGX_3D_LIST_OFF(0), n * 12 + 4, val[xv[i]]);
                n++;
            }
    }
    p16(r, 0x80, (uint32_t)n);
    n = put_list(r + AGX_3D_LIST_OFF(0), 0x700, r3_list + R3_KICK, 2, val, n);
    p16(r, 0x82, (uint32_t)n);
    p16(r, 0x84, (uint32_t)n);
    n = put_list(r + AGX_3D_LIST_OFF(0), 0x700, r3_list + R3_KICK + 2, R3_N - R3_KICK - 2, val, n);
    p16(r, 0x88, (uint32_t)n);
    for (unsigned i = 0; i < 4; i++) {
        p64(r, AGX_3D_LIST_OFF(i) + 0x700, rec_gpu + AGX_3D_LIST_OFF(i));
        p16(r, AGX_3D_LIST_OFF(i) + 0x708, i == 0 ? (uint32_t)n : 0);
    }
    if (V(R3_SPM)) { /* the kext's lists 1-3 (agx_rnd_spm_list); room is left in each 0x700-byte slot for the firmware's three TE entries */
        uint64_t x = 0;

        (void)agx_rnd_list_value(rec, 1, 0x10038, 0, &x);
        for (unsigned i = 1; i < 4; i++)
            p16(r, AGX_3D_LIST_OFF(i) + 0x708, (uint32_t)agx_rnd_spm_list(val, x, i, r + AGX_3D_LIST_OFF(i), 0x700 - 3 * 12));
    } else if (V(R3_LCOPY)) /* lists 1-3 = the list-0 kick segment, so a firmware list selector 1..3 still hands the hardware the full 3D state */
        for (unsigned i = 1; i < 4; i++) {
            size_t k = put_list(r + AGX_3D_LIST_OFF(i), 0x700, r3_list, R3_KICK, val, 0);

            p16(r, AGX_3D_LIST_OFF(i) + 0x708, (uint32_t)k);
        }
    return AGX_OK;
}

agx_status agx_ksm_3d_record(const uint64_t *val, uint64_t rec_gpu, void *rec)
{
    uint8_t *r = rec;

    if (!val || !rec || !rec_gpu)
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_3D_REC_BYTES; i++)
        r[i] = 0;
    p32(r, 0, AGX_REC_3D);
    for (size_t i = 0; i < R3_FLDS; i++) {
        uint16_t k = r3_rec[i].k;


        put(r, r3_rec[i].off, r3_rec[i].w, val[k]);
    }
    return agx_ksm_3d_reglist(val, rec_gpu, rec);
}

int agx_rnd_list_value(const void *rec, unsigned is3d, uint32_t reg, unsigned nth, uint64_t *v)
{
    const uint8_t *r = rec, *l;
    unsigned n;

    if (!rec || !v)
        return 0;
    l = r + (is3d ? AGX_3D_LIST_OFF(0) : AGX_TA_LIST0_OFF);
    n = is3d ? (unsigned)(r[0x88] | r[0x89] << 8) : (unsigned)(r[0x768] | r[0x769] << 8);
    for (unsigned i = 0; i < n && 12u * i + 12 <= (is3d ? 0x700u : AGX_TA_LIST_BYTES); i++) {
        const uint8_t *e = l + 12u * i;
        uint32_t w = e[0] | e[1] << 8 | e[2] << 16 | (uint32_t)e[3] << 24;

        if ((w & 0x3fff8u) != (reg & 0x3fff8u))
            continue;
        if (nth--)
            continue;
        *v = 0;
        for (unsigned b = 0; b < 8; b++)
            *v |= (uint64_t)e[4 + b] << (8 * b);
        return 1;
    }
    return 0;
}

static const struct agx_rnd_ptrreg ptr_regs[] = {
    {0x1c038, 0, 0, "RA"}, {0x1c9c8, 0, 0, "RA'"}, {0x1c078, 0, 0, "RB"}, {0x1c9d8, 0, 0, "RB'"}, {0x1c030, 0, 0, "RC"}, {0x1c9c0, 0, 0, "RC'"},
    {0x1c0a0, 0, 0, "R1180"}, {0x1c040, 0, 0, "R11C8"}, {0x1c088, 0, 0, "R11D0"}, {0x1c948, 0, 0, "R11E8"}, {0x1c888, 0, 0, "R11F0"}, {0x16c40, 0, 0, "R11F8"},
    {0x1c880, 0, 0, "STREAM"}, {0x1c880, 1, 0, "U0C'"}, {0x10110, 0, 0, "U0C"}, {0x10118, 0, 0, "U0D"}, {0x1c950, 0, 0, "U45"}, {0x1a0f0, 0, 0, "U57H"},
    {0x1c198, 0, 0, "U3E"}, {0x1c1a0, 0, 0, "U3F"}, {0x1c1a8, 0, 0, "U40"}, {0x1c1b0, 0, 0, "U41"}, {0x1c1b8, 0, 0, "U42"},
    {0x1a098, 0, 0, "U50"}, {0x1a0a0, 0, 0, "U51"}, {0x1a068, 0, 0, "U52"}, {0x1a070, 0, 0, "U53"}, {0x1a0c8, 0, 0, "U54"}, {0x1a0d0, 0, 0, "U55"},
    {0x1ca30, 0, 0, "PMLIST"}, {0x16c38, 0, 0, "PMLIST'"}, {0x1c910, 0, 0, "PMDESC"}, {0x1c830, 0, 0, "PBID"}, {0x14318, 0, 0, "HWM"},
    {0x16428, 0, 1, "3D.RA"}, {0x16060, 0, 1, "3D.RB"}, {0x16098, 0, 1, "3D.RC"}, {0x16460, 0, 1, "3D.C1D8"}, {0x15020, 0, 1, "3D.C1C0"}, {0x1a078, 0, 1, "3D.C3B0"},
    {0x1a080, 0, 1, "3D.C3B8"}, {0x1ca28, 0, 1, "3D.PMLIST"}, {0x1c838, 0, 1, "3D.PBID"}, {0x14080, 0, 1, "3D.HWM"},
};

const struct agx_rnd_ptrreg *agx_rnd_ptr_regs(unsigned *n)
{
    *n = (unsigned)(sizeof ptr_regs / sizeof ptr_regs[0]);
    return ptr_regs;
}

/* ---- power-on init state (the analysis notes (not published)) ---- */
unsigned agx_rnd_init_state(uint64_t r10108, uint64_t r15110, uint64_t r10158, uint64_t r10028)
{
    unsigned full = 0, reset = 0, seen = 0;

    if (r10108) { /* a gated unit reads 0 */
        seen++;
        full += r10108 == 0x40001;
        reset += r10108 == 0x40000;
    }
    if (r15110) {
        seen++;
        full += r15110 == 0x40001;
        reset += r15110 == 0x40000;
    }
    if (r10028) { /* 0x10158 is only meaningful while its neighbour 0x10028 is readable (its reset value is 0) */
        seen += 2;
        full += (r10028 & 0x33000300ull) == 0;
        reset += (r10028 & 0x10000100ull) == 0x10000100ull;
        full += r10158 == 0x1000;
        reset += r10158 == 0;
    }
    if (!seen)
        return AGX_RND_INIT_GATED;
    if (full == seen)
        return AGX_RND_INIT_FULL;
    if (reset == seen)
        return AGX_RND_INIT_RESET;
    return AGX_RND_INIT_MIXED;
}

const char *agx_rnd_init_state_name(unsigned st)
{
    static const char *const n[4] = {"GATED (all four read 0)", "RESET (the init sequence did not reach the core: power block +0xa4 was 0)", "FULL (the init sequence is applied)",
                                     "MIXED (units gated between the reads, or a partial write)"};

    return n[st & 3];
}

/* ---- kick entries ---- */
static uint64_t listword(uint64_t gpu, uint32_t count)
{
    return (gpu >> 5 & 0x3fffffffffull) | (uint64_t)(count & 0x7f) << 43;
}

static agx_status kick(const uint64_t *val, unsigned q, unsigned skip, uint64_t ts, uint64_t rec_fwva, uint64_t p_fwva, const uint64_t *parent, const unsigned *ptype, unsigned np,
                       unsigned b148, const uint64_t *lw, void *slot200)
{
    uint8_t *s = slot200;

    if (!slot200 || !rec_fwva || !p_fwva || q >= AGX_KSM_NQ || (ts >> 40) || np > 31)
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_KSM_ENTRY_BYTES; i++)
        s[i] = 0;
    p64(s, 0, (uint64_t)(skip & 3) | ts << 2 | (uint64_t)q << 42 | (V(KICK_X) & 3) << 59);
    p64(s, 0x10, rec_fwva);
    p64(s, 0x18, p_fwva);
    p64(s, 0x20, (1ull << np) - 1);
    for (unsigned i = 0; i < np; i++)
        p64(s, 0x28 + 8 * i, parent[i]);
    p8(s, 0x148, (uint8_t)(b148 & 3));
    for (unsigned i = 0; i < 4; i++)
        p64(s, 0x150 + 8 * i, lw[i]);
    p64(s, 0x178, 0x003fffffffffffffull);
    {
        uint64_t t = 0;

        for (unsigned i = 0; i < np; i++)
            t |= (uint64_t)(ptype[i] & 3) << (2 * i);
        p64(s, 0x180, t);
    }
    return AGX_OK;
}

agx_status agx_ksm_ta_kick(const uint64_t *val, uint64_t rec_gpu, uint64_t rec_fwva, uint64_t p_fwva, uint64_t ts, uint64_t prev_ts, uint64_t prev3d_ts, const void *rec, void *slot200)
{
    const uint8_t *r = rec;
    uint64_t par[2], lw[4] = {0, 0, 0, 0};
    unsigned ty[2], np = 0;

    if (!rec || !rec_gpu)
        return AGX_EINVAL;
    if (V(DEP_TA) && prev3d_ts) {
        par[np] = prev3d_ts | (V(Q_3D) & 0x7f) << 40;
        ty[np++] = (unsigned)V(DEPT_TA);
    }
    par[np] = prev_ts | (V(Q_TA) & 0x7f) << 40;
    ty[np++] = (unsigned)V(DEPT_TA_OWN);
    lw[0] = listword(rec_gpu + AGX_TA_LIST0_OFF, g16(r, 0x38));
    return kick(val, (unsigned)V(Q_TA), (unsigned)V(SKIP_TA), ts, rec_fwva, p_fwva, par, ty, np, (unsigned)V(KICK148_TA), lw, slot200);
}

agx_status agx_ksm_3d_kick(const uint64_t *val, uint64_t rec_gpu, uint64_t rec_fwva, uint64_t p_fwva, uint64_t ts, uint64_t prev_ts, uint64_t ta_ts, const void *rec, void *slot200)
{
    const uint8_t *r = rec;
    uint64_t par[2], lw[4];
    unsigned ty[2];

    if (!rec || !rec_gpu || !ta_ts)
        return AGX_EINVAL;
    par[0] = ta_ts | (V(Q_TA) & 0x7f) << 40; /* the TA stamp is first in the 3D barrier list (kext reorders it) */
    ty[0] = (unsigned)V(DEPT_3D);
    par[1] = prev_ts | (V(Q_3D) & 0x7f) << 40;
    ty[1] = (unsigned)V(DEPT_3D_OWN);
    for (unsigned i = 0; i < 4; i++)
        lw[i] = i == 0 || V(R3_SPM) || g16(r, AGX_3D_LIST_OFF(i) + 0x708) ? listword(rec_gpu + AGX_3D_LIST_OFF(i), i == 0 ? g16(r, 0x80) : g16(r, AGX_3D_LIST_OFF(i) + 0x708)) : 0;
    return kick(val, (unsigned)V(Q_3D), (unsigned)V(SKIP_3D), ts, rec_fwva, p_fwva, par, ty, 2, (unsigned)V(KICK148_3D), lw, slot200);
}

/* ---- streams, parameter manager, notifier, check, events ---- */
void agx_rnd_stream(const uint64_t *val, void *page, size_t bytes)
{
    uint8_t *p = page;
    static const uint16_t id[4] = {AGX_RK_STREAM_W0, AGX_RK_STREAM_W1, AGX_RK_STREAM_W2, AGX_RK_STREAM_W3};
    uint64_t n = V(STREAM_WORDS);

    for (size_t i = 0; i < bytes; i++)
        p[i] = 0;
    for (unsigned i = 0; i < 4 && i < n && 4 * i + 4 <= bytes; i++)
        p32(p, 4 * i, (uint32_t)val[id[i]]);
}

/* Page list (PROVEN format, AGXParameterManagement::buildPageList kext): u32 entries, 16 per 512 KiB block (0x80000 >> 15), each = the 32 KiB
 * page number of the block start + k (a device address >> 15; whether the kext's page numbers are device VAs or physical is H, VA used), at PML + 0x1000. */
#define PL_OFF 0x1000u
#define PL_PER_BLOCK 16u
/* PML_F_PG 1: page numbers in the encoded 40-bit form (the gPM unit adds 0x1000000000 to a page number << 15, trf-1); 0 and 2 raw */
static uint64_t pg_va(const uint64_t *val, uint64_t a)
{
    return V(PML_F_PG) == 1 || V(PML_F_PG) == 3 ? agx_rnd_hw40(a) : a;
}

static void pl_blocks(const uint64_t *val, const struct agx_rnd_lay *lay, uint8_t *l, uint32_t pml_bytes, uint64_t from, uint64_t to)
{
    uint64_t blk = V(PM_BLOCK_BYTES);

    for (uint64_t b = from; b < to && PL_OFF + 4ull * PL_PER_BLOCK * (b + 1) <= pml_bytes; b++)
        for (uint32_t k = 0; k < PL_PER_BLOCK; k++)
            p32(l, PL_OFF + 4ull * (PL_PER_BLOCK * b + k), (uint32_t)((pg_va(val, lay->gpu[AGX_RB_PMB] + blk * b) >> 15) + k));
}

uint64_t agx_rnd_pm_addr(const uint64_t *val, uint64_t gpu, uint64_t fw)
{
    switch (V(PM_VAFORM)) {
    case 0:
        return gpu;
    case 2:
        return fw;
    default:
        return gpu >= 0x7000000000ull && gpu < 0x8000000000ull ? gpu - 0x7000000000ull : gpu;
    }
}

uint64_t agx_rnd_hw40(uint64_t a)
{
    return (a >> 3 & 0x8000000000ull) | ((((a & 0x40000000000ull) ? 0 : 0x7000000000ull) + a) & 0x7fffffffffull);
}

void agx_rnd_pbd_entry(uint64_t a, uint32_t count, const uint32_t ring[4], uint32_t e[4])
{
    uint64_t add = (a & 0x40000000000ull) ? 0 : 0x7000000000ull;
    uint32_t hi = ((uint32_t)((add + a) >> 8) & 0x70000000u) | ((uint32_t)(a >> 11) & 0x80000000u), lo = (uint32_t)(a >> 4) & 0xfffffff8u, w3 = e[3];

    e[0] = lo | (e[0] & 6) | (ring[3] ? 1u : 0u);
    e[1] = hi | (e[1] & 0xfc00000u) | (count & 0x3fffffu);
    e[2] = (e[2] & 0xffc00000u) | (ring[0] & 0x3fffffu);
    e[3] = (w3 & 0x7fc00000u) | (ring[1] & 0x3fffffu) | ring[2] << 31;
}

uint64_t agx_rnd_hw_va(uint64_t f)
{
    return (f & 0x8000000000ull) ? f : ((f + 0x1000000000ull) & 0xffffffffffull); /* a carry into bit 39 lands in the kernel half (ta0-2) */
}

uint64_t agx_rnd_pbd_va(const uint32_t e[4])
{
    return (uint64_t)(e[1] >> 31) << 39 | (uint64_t)(e[1] >> 28 & 7) << 36 | (uint64_t)(e[0] & 0xfffffff8u) << 4;
}

agx_status agx_rnd_pm_fill(const uint64_t *val, const struct agx_rnd_lay *lay, void *pms, void *pml, uint32_t pml_bytes)
{
    uint8_t *s = pms, *l = pml;
    uint64_t pages = V(D_PMN), blk = V(PM_BLOCK_BYTES), nblk = V(PM_EXPOSE) && V(PM_EXPOSE) < V(PM_BLOCKS) ? V(PM_EXPOSE) : V(PM_BLOCKS);

    if (!val || !lay || !pms || !pml || pml_bytes < 0x2000 || pages == 0 || !blk || PL_OFF + 4ull * PL_PER_BLOCK * nblk > pml_bytes)
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_RND_PM_FWBL + 8u * AGX_RND_PM_RING; i++)
        s[i] = 0;
    /* S1 (TA +0x20, 3D +0x28; the 0xc0-byte struct of AGXHWParamBufferManager, kext resetHWParamBufferState, createNewHWPBManager kext,
     * buildPageList kext): +0x10 PM+0x1d4, +0x20 / +0x28 page list FW / GPU VA, +0x30 its size, +0x34 entry count, +0x38 max blocks, +0x54 count - 1,
     * +0x58 block size, +0x64 statistics word VA, +0x7c / +0x80 entry capacities (max blocks << 4); +0xc id and +0x1c flag stay third-party guesses (H) */
    p32(s, AGX_RND_PM_S1 + 0xc, (uint32_t)(V(PM_ID) ? V(PM_ID) : V(PM_PAGES))); /* loadPBDesc kext: S1+0xc = the hardware-buffer ID (F0 indexes a vendor constant with it) */
    p32(s, AGX_RND_PM_S1 + 0x10, (uint32_t)V(PM_1D4));
    p32(s, AGX_RND_PM_S1 + 0x1c, (uint32_t)V(PM_FLAG));
    p64(s, AGX_RND_PM_S1 + 0x20, lay->fw[AGX_RB_PML] + PL_OFF);
    p64(s, AGX_RND_PM_S1 + 0x28, agx_rnd_pm_addr(val, lay->gpu[AGX_RB_PML] + PL_OFF, lay->fw[AGX_RB_PML] + PL_OFF)); /* 40-bit encoded by F0 / halLoadPBDesc */
    p32(s, AGX_RND_PM_S1 + 0x30, pml_bytes - PL_OFF);
    p32(s, AGX_RND_PM_S1 + 0x34, (uint32_t)(nblk * PL_PER_BLOCK));
    p32(s, AGX_RND_PM_S1 + 0x38, (uint32_t)(V(PM_FWBL) ? AGX_RND_PM_RING : V(PM_BLOCKS)));
    if (V(PM_FWBL)) { /* resetHWParamBufferState kext: +0x3c / +0x40 = 0 there; here the listed blocks count as consumed (+0x3c = write cursor = nblk) */
        p32(s, AGX_RND_PM_S1 + 0x3c, (uint32_t)(nblk % AGX_RND_PM_RING));
        p32(s, AGX_RND_PM_S1 + 0x40, 0);
        p64(s, AGX_RND_PM_S1 + 0x44, lay->fw[AGX_RB_PMS] + AGX_RND_PM_FWBL);
        p64(s, AGX_RND_PM_S1 + 0x4c, lay->fw[AGX_RB_PMS] + AGX_RND_PM_CUR);
        p32(s, AGX_RND_PM_CUR + 4, (uint32_t)(nblk % AGX_RND_PM_RING));
        for (uint64_t b = 0; b < V(PM_BLOCKS) && b < AGX_RND_PM_RING; b++)
            p32(s, AGX_RND_PM_FWBL + 8 * (uint32_t)b, (uint32_t)(pg_va(val, lay->gpu[AGX_RB_PMB] + blk * b) >> 15));
    }
    p32(s, AGX_RND_PM_S1 + 0x54, (uint32_t)(nblk * PL_PER_BLOCK - 1));
    p32(s, AGX_RND_PM_S1 + 0x58, (uint32_t)blk);
    p64(s, AGX_RND_PM_S1 + 0x64, lay->fw[AGX_RB_PMS] + AGX_RND_PM_STAT);
    p32(s, AGX_RND_PM_S1 + 0x7c, (uint32_t)(V(PM_BLOCKS) << 4));
    p32(s, AGX_RND_PM_S1 + 0x80, (uint32_t)(V(PM_BLOCKS) << 4));
    /* S2 (TA +0x28, 3D +0x30; one 0x80-byte slot of the PM, kext): +0 v = the page-list descriptor base (reg 0x1c910 from it, kext),
     * +0x28 = page list VA (reg 0x1ca30 reads it through the host pointer); the rest as before (H) */
    p64(s, AGX_RND_PM_S2 + 0x00, V(PM_V) ? V(PM_V) : agx_rnd_pm_addr(val, lay->gpu[AGX_RB_PML], lay->fw[AGX_RB_PML])); /* reg 0x1c910 is its 40-bit form */
    /* S2+8: the firmware dereferences it at every TA start (F:0xcf04 ldr x8,[S2+8]; ldr w9,[x8]; str x9,[S2+0x10]; str wzr,[x8]): the FW VA of the word at S2+0 */
    if (V(PM_S2W))
        p64(s, AGX_RND_PM_S2 + 0x08, V(PM_S2W) == 2 ? lay->fw[AGX_RB_PMS] + AGX_RND_PM_CNT : lay->fw[AGX_RB_PML]);
    if (!V(PM_S2W)) /* +0xc is the high half of the S2+8 pointer: the old third-party id word only without it */
        p32(s, AGX_RND_PM_S2 + 0xc, (uint32_t)V(PM_ID));
    p32(s, AGX_RND_PM_S2 + 0x14, (uint32_t)V(PM_LIMIT)); /* H: the firmware overwrites +0x10..+0x17 with the saved word at every TA start */
    p32(s, AGX_RND_PM_S2 + 0x1c, (uint32_t)V(PM_FLAG));
    { /* setupSceneState kext writes S2+0x28 in the user form (VA - 2^36), and the TA / 3D scene-state registers are copies of it: same form as PML_F_TA */
        uint64_t ss = lay->gpu[AGX_RB_PML] + (V(PM_SS) ? AGX_RND_PML_SS : PL_OFF);

        p64(s, AGX_RND_PM_S2 + 0x28, V(PML_F_TA) == 1 ? agx_rnd_hw40(ss) : ss);
    }
    p64(s, AGX_RND_PM_S2 + 0x40, lay->fw[AGX_RB_PMS] + AGX_RND_PM_STAT);
    p64(s, AGX_RND_PM_S2 + 0x64, lay->fw[AGX_RB_PMS] + AGX_RND_PM_STAT);
    p32(s, AGX_RND_PM_S3 + 0xc, (uint32_t)V(PM_ID));
    p64(s, AGX_RND_PM_S3 + 0x40, lay->fw[AGX_RB_PMS] + AGX_RND_PM_STAT);
    p32(s, AGX_RND_PM_S4 + 0xc, (uint32_t)V(PM_ID));
    p32(s, AGX_RND_PM_S4 + 0x14, (uint32_t)V(PM_LIMIT));
    p64(s, AGX_RND_PM_S4 + 0x64, lay->fw[AGX_RB_PMS] + AGX_RND_PM_STAT);
    /* UMA_ST: one minimal _AGFIUMAPagePoolState per record type (populateInitialFirmwareState kext writes the real one: +8 id, +0x64 0 (here 1, SECRF: see below), +0x6c FW VA of an
     * 8-byte counter the kext advances per submit, +0x74 the firmware's completion count, +0x7c pool flag, +0x80 max active kicks). Here the counter word is ~0 so
     * F:0x1de14 never sees the pool idle, and +0x7c = 0 so F:0x1e06c / F:0x1e8d8 skip the per-queue tracking: the firmware only does +0x74 += 1 per completion.
     * SECRF: the stand-in (non-UMA_BIND) gets +0x64 = 1 ("flush pending") unless UMA_ST bit 2 is set; the bind path keeps Apple's 0. */
    for (unsigned k = 0; k < 2; k++) {
        uint32_t o = k ? AGX_RND_PM_UMAST3 : AGX_RND_PM_UMAST;

        for (size_t i = 0; i < 0x200; i++)
            s[o + i] = 0;
        if (!(V(UMA_ST) >> k & 1) || (int32_t)V(UMA_SLOT) < 0)
            continue;
        p32(s, o + 0x08, (uint32_t)V(UMA_SLOT));
        p64(s, o + 0x6c, lay->fw[AGX_RB_PMS] + o + AGX_RND_PM_UMACNT);
        if (V(UMA_BIND)) { /* the research notes Q4 step 2: the pool state populateInitialFirmwareState writes; +0x10 priority class, +0x74 / +0x7c stay 0. The counter starts at 0 and agx_rnd_kick adds one per kick,
                            * the firmware's +0x74 adds one per completion: equal = idle, which flushes the descriptor (PIO 0x14008). pm_fill runs per job, so both words restart together */
            if (k)
                continue; /* one state, in the TA's slot */
            p32(s, o + 0x0c, 2);
            p64(s, o + 0x14, V(UMA_PLIST));
            p32(s, o + 0x1c, AGX_KSM_UMA_RING_ENTRIES);
            p32(s, o + 0x24, AGX_KSM_UMA_PAGES % AGX_KSM_UMA_RING_ENTRIES);
            p32(s, o + 0x2c, AGX_KSM_UMA_PAGES);
            p64(s, o + 0x30, V(UMA_BLIST));
            p32(s, o + 0x38, AGX_KSM_UMA_BLOCKS);
            p32(s, o + 0x3c, AGX_KSM_UMA_BLOCKS);
            p32(s, o + 0x40, AGX_KSM_UMA_BLOCK_BYTES >> 12);
            p32(s, o + 0x80, 3);
            p64(s, o + AGX_RND_PM_UMACNT, 0);
            continue;
        }
        p32(s, o + 0x80, 1);
        if (!(V(UMA_ST) & 4)) /* SECRF (RE-ANSWER-SECRF.md): "flush pending" preset, so the kind-2 completion of a fault recovery never flags pool id 0, which the firmware's pool table never registered (scanner F:0x1dcf4 -> F:0x1d184 NULL +0x64); all four bitmap setters skip an object whose +0x64 != 0 */
            p32(s, o + 0x64, 1);
        p64(s, o + AGX_RND_PM_UMACNT, ~0ull);
    }
    for (size_t i = 0; i < pml_bytes; i++)
        l[i] = 0;
    pl_blocks(val, lay, l, pml_bytes, 0, nblk);
    for (uint64_t i = 0; i < nblk && 0x800 + 8 * i + 8 <= 0x1000; i++) /* block list: one qword per block (H, kept) */
        p64(l, 0x800 + 8 * i, lay->gpu[AGX_RB_PMB] + blk * i);
    return AGX_OK;
}

static uint64_t grow_knob(const struct agx_rnd_cfg *c, unsigned id)
{
    return c->set[id] ? c->v[id] : knobs[id].dflt;
}

void agx_rnd_grow_plan(const struct agx_rnd_grow_in *in, struct agx_rnd_grow_plan *p)
{
    static const unsigned ids[4] = {AGX_RK_PM_BLOCKS, AGX_RK_PM_EXPOSE, AGX_RK_TA_PMFLAG, AGX_RK_GROW};
    unsigned best;
    uint64_t bb, others = 0;

    for (size_t i = 0; i < sizeof *p; i++)
        ((uint8_t *)p)[i] = 0;
    p->by_cap = p->by_pool = p->by_window = p->by_list = 0xffffffffu;
    if (!in || !in->cfg)
        return;
    for (unsigned i = 0; i < 4; i++)
        if (in->cfg->set[ids[i]] && !(in->autos && in->autos[ids[i]]))
            p->hand |= 1u << i;
    bb = grow_knob(in->cfg, AGX_RK_PM_BLOCK_BYTES);
    p->block_bytes = bb;
    for (unsigned b = 0; b < AGX_RB_COUNT; b++)
        if (b != AGX_RB_PMB)
            others += agx_rnd_buf_bytes(in->cfg, b);
    p->others = others;
    if (p->hand || bb == 0)
        return;
    p->by_cap = AGX_RND_GROW_CAP;
    {
        uint64_t pml = agx_rnd_buf_bytes(in->cfg, AGX_RB_PML), n = pml > PL_OFF ? (pml - PL_OFF) / (4ull * PL_PER_BLOCK) : 0;

        p->by_list = (unsigned)(n > 0x800 / 8 ? 0x800 / 8 : n); /* the page list holds 16 entries per block, the block list 8 bytes per block */
    }
    if (in->pool_known) {
        uint64_t sh = in->share ? in->share : 1, avail = in->pool_free > in->reserve ? (in->pool_free - in->reserve) / sh : 0;

        p->by_pool = (unsigned)(avail / bb);
    }
    if (in->window) {
        uint64_t avail = in->window > others + AGX_RND_GROW_WIN_SLACK ? in->window - others - AGX_RND_GROW_WIN_SLACK : 0;

        p->by_window = (unsigned)(avail / bb);
    }
    best = p->by_cap;
    p->limit = AGX_GROW_LIM_CAP;
    if (p->by_list < best) {
        best = p->by_list;
        p->limit = AGX_GROW_LIM_LIST;
    }
    if (p->by_window < best) {
        best = p->by_window;
        p->limit = AGX_GROW_LIM_WINDOW;
    }
    if (p->by_pool < best) {
        best = p->by_pool;
        p->limit = AGX_GROW_LIM_POOL;
    }
    if (in->allocated) {
        best = (unsigned)(in->pmb_bytes / bb);
        p->limit = AGX_GROW_LIM_ALLOC;
    }
    p->blocks = best;
    p->expose = AGX_RND_GROW_EXPOSE < best ? AGX_RND_GROW_EXPOSE : best;
    p->gate = 1;
    p->reply = 1;
    p->on = best >= AGX_RND_GROW_MIN && best > p->expose;
}

void agx_rnd_grow_apply(struct agx_rnd_cfg *c, uint8_t autos[AGX_RK_COUNT], const struct agx_rnd_grow_plan *p, _Bool allocated)
{
    static const unsigned ids[4] = {AGX_RK_PM_BLOCKS, AGX_RK_PM_EXPOSE, AGX_RK_TA_PMFLAG, AGX_RK_GROW};

    if (!c || !autos || !p)
        return;
    for (unsigned i = 0; i < 4; i++) { /* p->hand: the operator holds a knob of the group, so a value of the policy's own goes too (on is 0 then) */
        const unsigned id = ids[i];
        const uint64_t v = i == 0 ? p->blocks : i == 1 ? p->expose : i == 2 ? p->gate : p->reply;

        if (p->on) {
            if (i == 0 && allocated && c->set[id])
                continue; /* the heap exists: its size stays what it was made with */
            c->v[id] = v;
            c->set[id] = 1;
            autos[id] = 1;
        } else if (autos[id]) { /* also PM_BLOCKS of an allocated heap: the lists then show the old 4 blocks, the rest of the heap stays unused */
            c->v[id] = 0;
            c->set[id] = 0;
            autos[id] = 0;
        }
    }
}

void agx_rnd_grow_hand(uint8_t autos[AGX_RK_COUNT], unsigned id)
{
    if (autos && id < AGX_RK_COUNT)
        autos[id] = 0;
}

agx_status agx_rnd_pm_expose(const uint64_t *val, const struct agx_rnd_lay *lay, void *pml, uint32_t pml_bytes, unsigned from_blocks, unsigned to_blocks)
{
    uint8_t *l = pml;
    uint64_t blk = V(PM_BLOCK_BYTES);

    if (!val || !lay || !pml || from_blocks >= to_blocks || to_blocks > V(PM_BLOCKS) || to_blocks > 0x800 / 8 || PL_OFF + 4ull * PL_PER_BLOCK * to_blocks > pml_bytes)
        return AGX_EINVAL;
    for (uint64_t b = from_blocks; b < to_blocks; b++)
        p64(l, 0x800 + 8 * b, lay->gpu[AGX_RB_PMB] + blk * b);
    pl_blocks(val, lay, l, pml_bytes, from_blocks, to_blocks);
    return AGX_OK;
}

void agx_rnd_pm_advance(void *pms, unsigned to_blocks)
{
    p32(pms, AGX_RND_PM_CUR + 4, to_blocks % AGX_RND_PM_RING); /* the kext's growImmediately advances *(PM+0x98)+4 the same way (kext) */
}

void agx_rnd_notifier(void *page, uint32_t note_off, uint64_t page_fw, uint32_t id)
{
    uint8_t *c = page;

    for (unsigned i = 0; i < 0x100; i++)
        c[note_off + i] = 0;
    p64(c, note_off + 0x00, page_fw + note_off + 0x100); /* threshold word FW VA (as the compute notifier: the slot behind it) */
    p32(c, note_off + 0x08, id);
    p32(c, note_off + 0x10, 0x50);
    p32(c, note_off + 0x100, 1); /* incrementSubmittedKicks: one kick in this stage */
}

void agx_rnd_rt_check(const void *rt, uint32_t bytes, uint32_t sentinel, uint32_t clear, struct agx_rnd_rt_res *r)
{
    const uint8_t *b = rt;

    *r = (struct agx_rnd_rt_res){0};
    r->words = bytes / 4;
    for (uint32_t i = 0; i < r->words; i++) {
        uint32_t w = b[4 * i] | (uint32_t)b[4 * i + 1] << 8 | (uint32_t)b[4 * i + 2] << 16 | (uint32_t)b[4 * i + 3] << 24;

        if (i < 4)
            r->first[i] = w;
        if (w == sentinel)
            r->sentinel++;
        else if (w == clear)
            r->clear++;
        else
            r->other++;
    }
}

void agx_rnd_tag_check(const void *tag, uint32_t bytes, struct agx_rnd_tag_res *r)
{
    const uint8_t *t = tag;

    *r = (struct agx_rnd_tag_res){0};
    r->bytes = bytes;
    for (uint32_t i = 0; i < bytes; i++) {
        if (i < 8)
            r->first[i] = t[i];
        if (t[i] == 0x7f)
            r->t7f++;
        else if (t[i] == 0x03)
            r->t03++;
        else if (!t[i])
            r->zero++;
        else
            r->other++;
    }
}

void agx_rnd_rt_prefill(void *seg, uint32_t seg_bytes, uint32_t storage_bytes, uint32_t sentinel, unsigned tag)
{
    uint8_t *b = seg;
    uint32_t n = tag && storage_bytes && storage_bytes < seg_bytes ? storage_bytes : seg_bytes;

    for (uint32_t i = 0; i + 4 <= n; i += 4)
        p32(b, i, sentinel);
    for (uint32_t i = n; i < seg_bytes; i++)
        b[i] = i - n < storage_bytes / 128 ? 0x7f : 0; /* one tag byte per 128 storage bytes (r_clear: 0x4000 -> 128 tag bytes) */
}

void agx_rnd_pre_apply(void *stage, uint32_t stage_bytes, const struct agx_rnd_pre *p, unsigned n)
{
    uint8_t *b = stage;

    for (unsigned i = 0; i < n; i++) {
        if (p[i].off > stage_bytes || p[i].len > stage_bytes - p[i].off)
            continue;
        for (uint32_t k = 0; k < p[i].len; k++)
            b[p[i].off + k] = p[i].img ? p[i].img[k] : 0;
        for (unsigned j = 0; j < p[i].nrun && j < 4; j++)
            if (p[i].run[j][0] <= p[i].len && p[i].run[j][1] <= p[i].len - p[i].run[j][0])
                for (uint32_t k = 0; k < p[i].run[j][1]; k++)
                    b[p[i].off + p[i].run[j][0] + k] = (uint8_t)p[i].run[j][2];
    }
}

static void rpl_pre_clean(agx_dev *dev, struct agx_rnd *r)
{
    for (unsigned i = 0; i < r->rpl.npre; i++)
        for (uint32_t o = 0; o < r->rpl.pre[i].len; o += 0x10000)
            agx_dcache_clean(dev->os, (uint8_t *)r->rpl.stage + r->rpl.pre[i].off + o, r->rpl.pre[i].len - o < 0x10000 ? r->rpl.pre[i].len - o : 0x10000);
}

agx_status agx_rnd_rpl_pre_set(agx_dev *dev, struct agx_rnd *r, const struct agx_rnd_pre *p, unsigned n)
{
    if (!dev || !r || !r->rpl.on || n > AGX_RPL_MAXPRE)
        return AGX_EINVAL;
    for (unsigned i = 0; i < n; i++) {
        if (p[i].off > r->rpl.stage_bytes || p[i].len > r->rpl.stage_bytes - p[i].off)
            return AGX_EINVAL;
        r->rpl.pre[i] = p[i];
    }
    r->rpl.npre = n;
    agx_rnd_pre_apply(r->rpl.stage, r->rpl.stage_bytes, r->rpl.pre, r->rpl.npre);
    rpl_pre_clean(dev, r);
    return AGX_OK;
}

static uint32_t snap1(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;

    for (uint32_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

void agx_rnd_snap(const void *p, uint32_t bytes, uint32_t *h)
{
    for (uint32_t c = 0, o = 0; o < bytes; c++, o += AGX_RND_SNAP_CHUNK)
        h[c] = snap1((const uint8_t *)p + o, bytes - o < AGX_RND_SNAP_CHUNK ? bytes - o : AGX_RND_SNAP_CHUNK);
}

unsigned agx_rnd_rgn_decode(const void *p, size_t bytes, uint64_t *e, unsigned max)
{
    const uint8_t *b = p;
    unsigned nz = 0;

    for (size_t i = 0; b && i + 5 <= bytes; i += 5) {
        uint64_t v = 0;

        for (unsigned k = 0; k < 5; k++)
            v |= (uint64_t)b[i + k] << (8 * k);
        if (e && i / 5 < max)
            e[i / 5] = v;
        nz += v != 0;
    }
    return nz;
}

uint32_t agx_rnd_snap_diff(const void *p, uint32_t bytes, const uint32_t *h, uint32_t (*rng)[2], unsigned max, unsigned *nrng)
{
    uint32_t changed = 0;
    unsigned n = 0;
    _Bool open = 0;

    for (uint32_t c = 0, o = 0; o < bytes; c++, o += AGX_RND_SNAP_CHUNK) {
        uint32_t len = bytes - o < AGX_RND_SNAP_CHUNK ? bytes - o : AGX_RND_SNAP_CHUNK;

        if (snap1((const uint8_t *)p + o, len) != h[c]) {
            changed++;
            if (open)
                rng[n - 1][1] += len;
            else if (n < max) {
                rng[n][0] = o;
                rng[n][1] = len;
                n++;
                open = 1;
            }
        } else {
            open = 0;
        }
    }
    if (nrng)
        *nrng = n;
    return changed;
}

void *agx_rnd_rpl_at(const struct agx_rnd *r, uint64_t captured_va, uint32_t bytes)
{
    if (!r || !r->rpl.on || !r->rpl.stage)
        return 0;
    for (unsigned i = 0; i < r->rpl.nseg; i++)
        if (captured_va >= r->rpl.src[i] && captured_va - r->rpl.src[i] + bytes <= r->rpl.size[i])
            return (uint8_t *)r->rpl.stage + r->rpl.off[i] + (captured_va - r->rpl.src[i]);
    return 0;
}

static uint32_t gw(const uint32_t *e, unsigned i) { return e[i]; }
void agx_rnd_grow_decode(const uint32_t e[AGX_FWRING_DWORDS], struct agx_rnd_grow *g)
{
    g->ctx = gw(e, 1);
    g->slot = gw(e, 2);
    g->counter = gw(e, 3);
    g->subpipe = gw(e, 4);
    g->halt = (uint64_t)gw(e, 5) | (uint64_t)gw(e, 6) << 32; /* the third-party note puts it at +0x14: unaligned there, dwords 5/6 here */
}

void agx_rnd_grow_reply(const struct agx_rnd_grow *g, uint32_t grown, uint8_t payload[60])
{
    for (unsigned i = 0; i < 60; i++)
        payload[i] = 0;
    p32(payload, 0, grown);
    p32(payload, 4, g->slot);
    p32(payload, 8, g->ctx);
    p32(payload, 12, g->counter);
    p32(payload, 16, g->subpipe);
    p64(payload, 20, g->halt);
}

/* ---- TSV rows ---- */
unsigned agx_rnd_row_count(void) { return (unsigned)(TA_FLDS + TA_N + R3_FLDS + R3_N); }

static unsigned row_of(unsigned i, const struct ent **e, const struct fld **f, const char **sec, unsigned *idx)
{
    *e = 0;
    *f = 0;
    if (i < TA_FLDS) { *f = &ta_rec[i]; *sec = "TA record"; *idx = i; return 1; }
    i -= (unsigned)TA_FLDS;
    if (i < TA_N) { *e = &ta_list[i]; *sec = i < TA_KICK ? "TA list (kick segment)" : "TA list (tail)"; *idx = i; return 1; }
    i -= (unsigned)TA_N;
    if (i < R3_FLDS) { *f = &r3_rec[i]; *sec = "3D record"; *idx = i; return 1; }
    i -= (unsigned)R3_FLDS;
    if (i < R3_N) { *e = &r3_list[i]; *sec = i < R3_KICK ? "3D list 0 (kick segment)" : "3D list 0 (tail)"; *idx = i; return 1; }
    return 0;
}

char agx_rnd_row_label(unsigned i)
{
    const struct ent *e;
    const struct fld *f;
    const char *sec;
    unsigned idx;

    if (!row_of(i, &e, &f, &sec, &idx))
        return '?';
    return e ? ent_label(e) : agx_rnd_knob_label(f->k);
}

#ifdef AGX_HOST_TEST
int agx_rnd_row(unsigned i, const uint64_t *val, char *out, size_t cap)
{
    const struct ent *e;
    const struct fld *f;
    const char *sec;
    unsigned idx;

    if (!row_of(i, &e, &f, &sec, &idx))
        return -1;
    if (e)
        return snprintf(out, cap, "%s\t0x%05x\tf%u\t%s\t%c\t0x%llx\t%s", sec, (unsigned)e->reg, (unsigned)e->flag, e->src, ent_label(e), (unsigned long long)ent_val(e, val),
                        e->k != NONE ? agx_rnd_knob_name(e->k) : "const");
    return snprintf(out, cap, "%s\t+0x%x\tw%u\t%s\t%c\t0x%llx\t%s", sec, (unsigned)f->off, (unsigned)f->w, f->src, agx_rnd_knob_label(f->k), (unsigned long long)val[f->k],
                    agx_rnd_knob_name(f->k));
}
#endif

/* ---- hardware side ---- */
/* the address space the GPU-side maps of this render instance go to: its own user context's tables when r->guat is set (task F, several contexts at once), else the
 * driver's context 0. The firmware-side (FW9 band, agx_mm_map) maps are always context 0. */
#define RUAT(r, mm) ((r)->guat != NULL ? (r)->guat : (mm)->uat)
static uint64_t knobv(const struct agx_rnd_cfg *c, unsigned id) { return c->set[id] ? c->v[id] : knobs[id].dflt; }

/* one GPU-side mapping of render buffer i (or an alias of it): in the instance's address space unless the buffer is context-0 only, and also in context 0 when the instance puts it there
 * (multi instance, c0_mask). Single instance: c0_mask = c0_only = 0, one map in RUAT = mm->uat, as always. */
static agx_status rnd_map2(struct agx_rnd *r, struct agx_mm *mm, unsigned i, uint64_t va, uint64_t pa, uint64_t bytes)
{
    agx_status st = AGX_OK;

    if (!(r->c0_only >> i & 1)) {
        st = agx_uat_map(RUAT(r, mm), va, pa, bytes, AGX_UAT_CLASS_GPU_RW);
        if (st == AGX_EUNRESOLVED) { /* leaves of an earlier driver instance (reload): replace, invalidate after the allocation */
            st = agx_uat_map_replace(RUAT(r, mm), va, pa, bytes, AGX_UAT_CLASS_GPU_RW);
            r->replaced_ctx0 |= RUAT(r, mm) == mm->uat;
            r->replaced_any = 1;
        }
    }
    if (st == AGX_OK && (r->c0_mask >> i & 1)) {
        st = agx_uat_map(mm->uat, va, pa, bytes, AGX_UAT_CLASS_GPU_RW);
        if (st == AGX_EUNRESOLVED) {
            st = agx_uat_map_replace(mm->uat, va, pa, bytes, AGX_UAT_CLASS_GPU_RW);
            r->replaced_ctx0 = 1;
            r->replaced_any = 1;
        }
    }
    return st;
}

static void rnd_unmap2(struct agx_rnd *r, struct agx_mm *mm, unsigned i, uint64_t va, uint64_t bytes)
{
    if (!(r->c0_only >> i & 1))
        (void)agx_uat_unmap(RUAT(r, mm), va, bytes);
    if (r->c0_mask >> i & 1)
        (void)agx_uat_unmap(mm->uat, va, bytes);
}

/* ---- SECS0: the mapping policy (RenderUserOff), reconciled at create, adopt and reuse ---- */
uint32_t agx_rnd_policy_c0_only(uint32_t user_off)
{
    return AGX_RND_C0_ONLY | (user_off & AGX_RND_USER_OFF_VALID);
}

/* CHAIN stage 1: the buffers a slot owns (struct agx_rnd_slot.b order) */
static const unsigned slot_bufs[AGX_RND_SLOT_NBUF] = {AGX_RB_TA, AGX_RB_3D, AGX_RB_PMS, AGX_RB_PML, AGX_RB_RTM, AGX_RB_STREAM, AGX_RB_CSW};

unsigned agx_rnd_slot_buf(unsigned i)
{
    return i < AGX_RND_SLOT_NBUF ? slot_bufs[i] : (unsigned)AGX_RB_COUNT;
}

/* the second mapping of buffer i (0 = none); only the buffers the policy can switch have one */
static uint64_t rnd_alias_of(const struct agx_rnd *r, unsigned i)
{
    return i == AGX_RB_PMB ? r->pmb_alias : i == AGX_RB_RTM ? r->rtm_alias : i == AGX_RB_PML ? r->pml_alias : 0;
}

int agx_rnd_reconcile(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r, unsigned ctx, uint32_t *old_only)
{
    const uint32_t want = agx_rnd_policy_c0_only(r != NULL ? r->user_off : 0);
    int n = 0, bad = 0;

    if (old_only != NULL)
        *old_only = r != NULL ? r->c0_only : 0;
    if (!dev || !dev->os || !mm || !r || r->guat == NULL || r->c0_mask == 0 || !r->allocated)
        return 0; /* the single instance (everything in context 0) and an instance that was never allocated have nothing to reconcile */
    for (unsigned i = 0; i < AGX_RB_COUNT && !bad; i++) {
        /* CHAIN stage 1: the same buffer of the extra slots (agx_rnd_chain_alloc) follows the same policy bit; t 0 = the instance's own buffer (the selected slot's when a chain is mid-flight: reconcile runs between
         * submissions, cur is 0), t >= 1 = slot t's. A slot buffer's alias, when the instance has one of that kind, is at gpu + AGX_RND_PG_ALIAS */
        unsigned jslot = AGX_RND_SLOT_NBUF;

        for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++)
            if (slot_bufs[j] == i)
                jslot = j;
        if (!(r->c0_mask >> i & 1) || ((r->c0_only ^ want) >> i & 1) == 0 || r->b[i].gpu == 0)
            continue;
        for (unsigned t = 0; t < (r->chain.n >= 2 && jslot < AGX_RND_SLOT_NBUF ? r->chain.n : 1u) && !bad; t++) {
            const struct agx_ksm_buf *b = t == 0 ? &r->b[i] : &r->chain.s[t].b[jslot];
            const uint64_t al = t == 0 ? rnd_alias_of(r, i) : ((i == AGX_RB_RTM && r->rtm_alias) || (i == AGX_RB_PML && r->pml_alias)) ? b->gpu + AGX_RND_PG_ALIAS : 0;
            const uint64_t va[2] = {b->gpu, al};

            if (b->gpu == 0)
                continue;
            for (unsigned a = 0; a < 2 && !bad; a++) {
                agx_status st;

                if (va[a] == 0)
                    continue;
                if (want >> i & 1) /* now context 0 only: no user leaf may stay */
                    st = agx_uat_unmap(r->guat, va[a], b->bytes);
                else {
                    st = agx_uat_map(r->guat, va[a], b->pa, b->bytes, AGX_UAT_CLASS_GPU_RW);
                    if (st == AGX_EUNRESOLVED)
                        st = agx_uat_map_replace(r->guat, va[a], b->pa, b->bytes, AGX_UAT_CLASS_GPU_RW);
                }
                if (st != AGX_OK) {
                    agx_log(dev->os, "agx: render reconcile ctx %u: buffer %u (slot %u) at 0x%llx: %s refused, status %d\n", ctx, i, t, (unsigned long long)va[a], (want >> i & 1) ? "unmap" : "map", (int)st);
                    bad = 1;
                }
            }
        }
        if (!bad) {
            r->c0_only ^= 1u << i;
            n++;
        }
    }
    if (n != 0 && agx_uat_ctx_invalidate_closed(dev, ctx) != AGX_OK) { /* SECS2: the unmaps are not real until the invalidate reaches the GPU: refused, the caller drops / refuses the slot */
        agx_log(dev->os, "agx: render reconcile ctx %u: the invalidate did not reach the GPU: %d buffer(s) changed but NOT done\n", ctx, n);
        return -1;
    }
    return bad ? -1 : n;
}

/* one log line with the context-0 and user-context VA of three buffers (0x0 = not mapped there) */
static void rnd_log_vas(agx_dev *dev, const struct agx_rnd *r, unsigned slot, unsigned ctx, unsigned part, const unsigned b[3])
{
    static const char *const nm[AGX_RB_COUNT] = {"KQ_TA", "KQ_3D", "CH_TA", "CH_3D", "TA", "3D", "PMS", "PML", "PMB", "RTM", "STREAM", "CSW", "ARR", "RT", "USER", "OPB"};
    uint64_t c0[3], us[3];

    for (unsigned k = 0; k < 3; k++) {
        c0[k] = (r->c0_mask >> b[k] & 1) ? r->b[b[k]].gpu : 0;
        us[k] = (r->c0_only >> b[k] & 1) ? 0 : r->b[b[k]].gpu;
    }
    agx_log(dev->os, "agx: render slot %u ctx %u VAs [name ctx0-VA user-VA] part %u: %s 0x%llx 0x%llx; %s 0x%llx 0x%llx; %s 0x%llx 0x%llx\n", slot, ctx, part, nm[b[0]], (unsigned long long)c0[0],
            (unsigned long long)us[0], nm[b[1]], (unsigned long long)c0[1], (unsigned long long)us[1], nm[b[2]], (unsigned long long)c0[2], (unsigned long long)us[2]);
}

void agx_rnd_log_masks(agx_dev *dev, const struct agx_rnd *r, unsigned slot, unsigned ctx, const char *why, uint32_t old_only)
{
    static const unsigned p1[3] = {AGX_RB_CH_TA, AGX_RB_CH_3D, AGX_RB_TA}, p2[3] = {AGX_RB_3D, AGX_RB_PMS, AGX_RB_PML}, p3[3] = {AGX_RB_PMB, AGX_RB_RTM, AGX_RB_CSW};

    if (!dev || !dev->os || !r)
        return;
    agx_log(dev->os, "agx: render slot %u ctx %u masks (%s): c0_mask 0x%x c0_only 0x%x (was 0x%x) user_off 0x%x\n", slot, ctx, why, (unsigned)r->c0_mask, (unsigned)r->c0_only, (unsigned)old_only, (unsigned)r->user_off);
    rnd_log_vas(dev, r, slot, ctx, 1, p1);
    rnd_log_vas(dev, r, slot, ctx, 2, p2);
    rnd_log_vas(dev, r, slot, ctx, 3, p3);
    agx_log(dev->os, "agx: render slot %u ctx %u alias VAs (user-mapped unless the owner buffer is context-0 only): PMB 0x%llx RTM 0x%llx PML 0x%llx OPB 0x%llx\n", slot, ctx, (unsigned long long)r->pmb_alias,
            (unsigned long long)r->rtm_alias, (unsigned long long)r->pml_alias, (unsigned long long)r->opb_alias);
}

/* the firmware-VA bytes buffer i takes inside the instance's FW9 reservation */
static uint64_t rnd_fw_span(const struct agx_rnd_cfg *c, unsigned i)
{
    return ((uint64_t)agx_rnd_buf_bytes(c, i) + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1);
}

agx_status agx_rnd_alloc(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k, struct agx_rnd *r)
{
    const _Bool win = r != NULL && r->guat != NULL && r->win6 != 0;
    uint64_t at = win ? r->win6 : AGX_RND_R6_BASE, fwat;
    agx_status st;

    if (!dev || !dev->os || !mm || !k || !r || !k->gpu_r6 || !k->b[AGX_KSM_B_STAMP].fwva)
        return AGX_EINVAL;
    if (r->allocated)
        return AGX_OK;
    r->c0_mask = win ? AGX_RND_C0_ONLY | AGX_RND_C0_BOTH : 0;
    r->c0_only = win ? agx_rnd_policy_c0_only(r->user_off) : 0; /* SECS0: the policy word, default 0 = AGX_RND_C0_ONLY */
    if (r->fw_resv == 0) { /* agx-p1: one extent for the instance's 16 firmware-side maps (it was 16 extents: boot + 6 slots filled the 128-entry table, M2-PREP 61) */
        uint64_t total = 0;

        for (unsigned i = 0; i < AGX_RB_COUNT; i++)
            total += rnd_fw_span(&r->cfg, i);
        st = agx_mm_reserve(mm, AGX_MM_BAND_FW9, total, AGX_MM_OWNER_KSM, &r->fw_resv);
        if (st != AGX_OK)
            return st;
        r->fw_resv_bytes = total;
        r->done_mask = 0;
    }
    fwat = r->fw_resv;
    for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
        struct agx_ksm_buf *b = &r->b[i];
        const uint64_t want = agx_rnd_buf_bytes(&r->cfg, i), fw_i = fwat;

        fwat += rnd_fw_span(&r->cfg, i);
        at = (at + 0xffffull) & ~0xffffull;
        if (i == AGX_RB_PMB)
            at = (at + 0x7ffffull) & ~0x7ffffull;
        if (r->done_mask >> i & 1) { /* finished by an earlier (failed) attempt of this instance */
            at += b->bytes;
            continue;
        }
        if (b->va != NULL && b->bytes != want)
            return AGX_EINVAL; /* resumed with knobs that give another size: not this instance */
        if (fwat > r->fw_resv + r->fw_resv_bytes)
            return AGX_EINVAL; /* the knobs grew a buffer after the reservation was made */
        b->bytes = want;
        if (b->va == NULL) {
            b->va = agx_alloc_coherent(dev->os, b->bytes, AGX_UAT_PAGE, &b->pa);
            if (!b->va)
                return AGX_ENOMEM;
        }
        st = agx_winram_dev_check(dev, b->pa, b->bytes);
        if (st == AGX_OK && b->fwva == 0) {
            st = agx_uat_map(mm->uat, fw_i, b->pa, rnd_fw_span(&r->cfg, i), AGX_UAT_CLASS_FWBUF_RW);
            if (st == AGX_EUNRESOLVED) /* leaves of a part-way map of an earlier attempt of this instance (the range is its own reservation) */
                st = agx_uat_map_replace(mm->uat, fw_i, b->pa, rnd_fw_span(&r->cfg, i), AGX_UAT_CLASS_FWBUF_RW);
            if (st == AGX_OK)
                b->fwva = fw_i;
        }
        if (st == AGX_OK) {
            if (win && at + b->bytes > r->win6 + agx_rnd_s6_window_bytes(r->win6))
                st = AGX_ENOMEM; /* the instance does not fit its window (it would run into the next slot's) */
            if (st == AGX_OK && b->gpu == 0)
                st = rnd_map2(r, mm, i, at, b->pa, b->bytes);
            if (st == AGX_OK) {
                b->gpu = at;
                at += b->bytes;
            }
            /* PML_F_PG 2: gPM_0 reads a page number << 15 + 0x1000000000 (trf-1), VCE0 writes it raw (trf-2): both VAs name the same blocks */
            if (st == AGX_OK && i == AGX_RB_PMB && knobv(&r->cfg, AGX_RK_PML_F_PG) == 2) {
                st = rnd_map2(r, mm, i, b->gpu + AGX_RND_PG_ALIAS, b->pa, b->bytes);
                if (st == AGX_OK)
                    r->pmb_alias = b->gpu + AGX_RND_PG_ALIAS;
            }
            /* PML_F_PG 3: the macOS-like pair: page numbers (VA - 0x1000000000) >> 15, which gPM_0 turns back into VA (trf-1), and the blocks mapped a second
             * time at VA - 0x1000000000 for the units that take the number raw (VCE0, trf-2), so the TE's tile-list pointers and the PM's page view agree */
            if (st == AGX_OK && i == AGX_RB_PMB && knobv(&r->cfg, AGX_RK_PML_F_PG) == 3 && b->gpu >= AGX_RND_PG_ALIAS) {
                st = rnd_map2(r, mm, i, b->gpu - AGX_RND_PG_ALIAS, b->pa, b->bytes);
                if (st == AGX_OK)
                    r->pmb_alias = b->gpu - AGX_RND_PG_ALIAS;
            }
            /* the same unit (requestor 0xe0) writes the region-B headers at RB + 0x1000000000 (t3e-1: Page Invalid write at 0x8204301000, MMU bank 20): RTM gets the second mapping too */
            if (st == AGX_OK && i == AGX_RB_RTM && (knobv(&r->cfg, AGX_RK_PML_F_PG) == 2 || knobv(&r->cfg, AGX_RK_PML_F_PG) == 3)) {
                st = rnd_map2(r, mm, i, b->gpu + AGX_RND_PG_ALIAS, b->pa, b->bytes);
                if (st == AGX_OK)
                    r->rtm_alias = b->gpu + AGX_RND_PG_ALIAS;
            }
            /* object payload buffer: mapped at +0x1000000000 too (render-open3-report.md: the unit that reads it is not known; the mesh path's USC reads its tables there, #1511) */
            if (st == AGX_OK && i == AGX_RB_OPB) {
                st = rnd_map2(r, mm, i, b->gpu + AGX_RND_PG_ALIAS, b->pa, b->bytes);
                if (st == AGX_OK)
                    r->opb_alias = b->gpu + AGX_RND_PG_ALIAS;
            }
            /* partial render: the firmware copies the TE page-list pointer reg 0x1ca38 (raw VA) into 3D list 1 as reg 0x1ca28, which the unit reads at
             * VA + 0x1000000000 (b3-61-geo100k-x2spm: Page Invalid, requestor 0xe0, va 0x8204091000 = PML + 0x1000 + 2^36): PML gets the second mapping too */
            if (st == AGX_OK && i == AGX_RB_PML && (knobv(&r->cfg, AGX_RK_PML_F_PG) == 2 || knobv(&r->cfg, AGX_RK_PML_F_PG) == 3)) {
                st = rnd_map2(r, mm, i, b->gpu + AGX_RND_PG_ALIAS, b->pa, b->bytes);
                if (st == AGX_OK)
                    r->pml_alias = b->gpu + AGX_RND_PG_ALIAS;
            }
        }
        if (st != AGX_OK)
            return st;
        r->lay.gpu[i] = b->gpu;
        r->lay.fw[i] = b->fwva;
        r->done_mask |= 1u << i;
    }
    if (r->replaced_any) { /* run4: full invalidate of context 0 (and the instance's own) for the leaves that were replaced */
        agx_log(dev->os, "agx: render alloc replaced stale leaves of an earlier driver instance: full TLB invalidate of context 0\n");
        (void)agx_uat_ctx_invalidate(dev, 0, AGX_UAT_INV_REG | (dev->os->tlbi_asid ? AGX_UAT_INV_CPU : 0), 0, dev->os->tlbi_asid);
        r->replaced_any = r->replaced_ctx0 = 0;
    }
    r->lay.stamp_fw = k->b[AGX_KSM_B_STAMP].fwva;
    r->lay.hwm_gpu = k->b[AGX_KSM_B_HWM].gpu;
    r->ts[0] = r->ts[1] = 1;
    r->allocated = 1;
    if (r->chain.want >= 2 && r->chain.n < 2) { /* CHAIN stage 1: the extra slots; a refusal leaves the instance as it always was (agx_rnd_chain_alloc logs it) */
        const unsigned n = r->chain.want > AGX_RND_CHAIN_SLOTS ? AGX_RND_CHAIN_SLOTS : r->chain.want;

        (void)agx_rnd_chain_alloc(dev, mm, k, r, n, r->chain.id_extra0 != 0 ? r->chain.id_extra0 : AGX_RND_CHAIN_ID0);
    }
    return AGX_OK;
}

/* ---- CHAIN stage 1: per-pass slots (struct agx_rnd_chain, agx_render.h) ---- */
unsigned agx_rnd_chain_slots_for(unsigned inst, unsigned want)
{
    unsigned base, avail, extras;

    if (want < 2)
        return 1;
    if (want > AGX_RND_CHAIN_SLOTS)
        want = AGX_RND_CHAIN_SLOTS;
    base = AGX_RND_CHAIN_ID0 + inst * (AGX_RND_CHAIN_SLOTS - 1u);
    if (base > AGX_RND_CHAIN_ID_MAX)
        return 1;
    avail = AGX_RND_CHAIN_ID_MAX - base + 1u;
    extras = want - 1u < avail ? want - 1u : avail;
    return 1u + extras;
}

/* DWMCHAIN2: the fixed FW9 range of the slots of the instance whose extra IDs start at id_extra0 (AGX_RND_CHAIN_ID0 + 7 inst): the top of the agx_mm_map window, 7 slots of a fixed stride per
 * instance, 0 when id_extra0 is not one of the 31 instance starts */
uint64_t agx_rnd_chain_fw_base(uint32_t id_extra0)
{
    uint32_t d;

    if (id_extra0 < AGX_RND_CHAIN_ID0)
        return 0;
    d = id_extra0 - AGX_RND_CHAIN_ID0;
    if (d % (AGX_RND_CHAIN_SLOTS - 1u) != 0 || d / (AGX_RND_CHAIN_SLOTS - 1u) >= 31u)
        return 0;
    return AGX_MM_FW9_RTKIT_BASE - (uint64_t)(d / (AGX_RND_CHAIN_SLOTS - 1u) + 1u) * AGX_RND_CHAIN_FW_INST_BYTES;
}

uint32_t agx_rnd_chain_id_extra0(unsigned inst)
{
    return AGX_RND_CHAIN_ID0 + inst * (AGX_RND_CHAIN_SLOTS - 1u);
}

uint32_t agx_rnd_chain_hwid(const struct agx_rnd *r, unsigned s)
{
    if (s == 0 || r->chain.n < 2)
        return r->chain.n >= 2 ? r->chain.s[0].hwid : (uint32_t)knobv(&r->cfg, AGX_RK_PM_PAGES);
    return r->chain.id_extra0 + s - 1u;
}

int agx_rnd_chain_slot_of(const struct agx_rnd *r, uint32_t hwid)
{
    if (r->chain.n < 2)
        return -1;
    for (unsigned s = 0; s < r->chain.n; s++)
        if (agx_rnd_chain_hwid(r, s) == hwid)
            return (int)s;
    return -1;
}

static void slot_save(struct agx_rnd *r, unsigned s)
{
    struct agx_rnd_slot *d = &r->chain.s[s];

    for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++)
        d->b[j] = r->b[slot_bufs[j]];
    d->rtm_hw = r->rtm_hw;
    d->rtm_hw_va = r->rtm_hw_va;
    d->rtm_pz_need = r->rtm_pz_need;
    d->rtm_pz_va = r->rtm_pz_va;
    d->exposed = r->exposed;
}

static void slot_load(struct agx_rnd *r, unsigned s)
{
    const struct agx_rnd_slot *d = &r->chain.s[s];

    for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++) {
        r->b[slot_bufs[j]] = d->b[j];
        r->lay.gpu[slot_bufs[j]] = d->b[j].gpu;
        r->lay.fw[slot_bufs[j]] = d->b[j].fwva;
    }
    r->rtm_hw = d->rtm_hw;
    r->rtm_hw_va = d->rtm_hw_va;
    r->rtm_pz_need = d->rtm_pz_need;
    r->rtm_pz_va = d->rtm_pz_va;
    r->exposed = d->exposed;
}

void agx_rnd_slot_select(struct agx_rnd *r, unsigned s)
{
    if (r == NULL || r->chain.n < 2 || s >= r->chain.n || s == r->chain.cur)
        return;
    slot_save(r, r->chain.cur);
    slot_load(r, s);
    r->chain.cur = s;
}

const struct agx_ksm_buf *agx_rnd_slot_buf_of(const struct agx_rnd *r, unsigned s, unsigned buf)
{
    if (r == NULL || r->chain.n < 2 || s >= r->chain.n || buf >= AGX_RB_COUNT)
        return buf < AGX_RB_COUNT && s == 0 ? &r->b[buf] : NULL;
    for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++)
        if (slot_bufs[j] == buf)
            return s == r->chain.cur ? &r->b[buf] : &r->chain.s[s].b[j];
    return NULL;
}

void agx_rnd_chain_kicked(struct agx_rnd *r, unsigned s)
{
    if (r == NULL || r->chain.n < 2 || s >= r->chain.n)
        return;
    r->chain.s[s].val_ta = r->val_ta;
    r->chain.s[s].val_3d = r->val_3d;
    r->chain.busy |= 1u << s;
}

void agx_rnd_rtm_dirty(struct agx_rnd *r)
{
    if (r == NULL)
        return;
    r->rtm_pz_va = NULL;
    r->rtm_pz_need = 0;
    for (unsigned s = 0; s < AGX_RND_CHAIN_SLOTS; s++) {
        r->chain.s[s].rtm_pz_va = NULL;
        r->chain.s[s].rtm_pz_need = 0;
    }
}

void agx_rnd_recovered(struct agx_rnd *r)
{
    agx_rnd_chain_idle(r, ~0u);
    agx_rnd_rtm_dirty(r);
}

_Bool agx_rnd_rtm_zero_skip(_Bool pass_off, _Bool keep_scene, _Bool lay_ok, void *pz_va, uint64_t pz_need, void *buf_va, uint64_t need)
{
    return pass_off && !keep_scene && lay_ok && buf_va != NULL && pz_va == buf_va && pz_need == need;
}

agx_status agx_rnd_rtm_need(const struct agx_rnd *r, uint64_t *need)
{
    uint64_t val[AGX_RK_COUNT];
    struct agx_rnd_rtm_lay rl;
    agx_status st;

    if (r == NULL || need == NULL)
        return AGX_EINVAL;
    st = agx_rnd_resolve(&r->cfg, &r->lay, val);
    if (st != AGX_OK)
        return st;
    st = agx_rnd_rtm_layout(val, &rl);
    if (st != AGX_OK)
        return st;
    *need = rl.need;
    return AGX_OK;
}

void agx_rnd_chain_idle(struct agx_rnd *r, uint32_t mask)
{
    if (r != NULL)
        r->chain.busy &= ~mask;
}

agx_status agx_rnd_prepare_slot(agx_dev *dev, struct agx_ksm *k, struct agx_rnd *r, unsigned which, uint32_t value, unsigned slot)
{
    if (r == NULL || r->chain.n < 2)
        return slot == 0 ? agx_rnd_prepare(dev, k, r, which, value) : AGX_EINVAL;
    if (slot >= r->chain.n)
        return AGX_EINVAL;
    if (r->chain.busy >> slot & 1) /* slot lifetime: its kick may still be in the ring, the firmware's recovery walk reads its records (RE-ANSWER-PERFPIPE.md section 3) */
        return AGX_EAGAIN;
    agx_rnd_slot_select(r, slot);
    (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_PM_PAGES, agx_rnd_chain_hwid(r, slot));
    if (r->cfg.set[AGX_RK_PM_ID] && r->cfg.v[AGX_RK_PM_ID] != 0)
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_PM_ID, agx_rnd_chain_hwid(r, slot));
    return agx_rnd_prepare(dev, k, r, which, value);
}

/* undo of a refused agx_rnd_chain_alloc: what was never mapped is freed, what was mapped stays (the UAT is grow-only while the firmware is live; agx_rnd_free never unmaps then either) */
static void rnd_chain_abort(agx_dev *dev, struct agx_rnd *r, unsigned n)
{
    for (unsigned s = 1; s < n; s++)
        for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++) {
            struct agx_ksm_buf *b = &r->chain.s[s].b[j];

            if (b->va != NULL && b->fwva == 0 && b->gpu == 0)
                agx_free_coherent(dev->os, b->va, b->bytes);
            if (b->fwva == 0 && b->gpu == 0)
                *b = (struct agx_ksm_buf){0};
        }
    r->chain.n = 0;
}

uint64_t agx_rnd_slot_rtm_bytes(uint64_t inst, uint64_t cap)
{
    if (cap == 0)
        return inst;
    cap = (cap + 0x3fffull) & ~0x3fffull;
    return cap < inst ? cap : inst;
}

/* the bytes of buffer bi of an extra slot: the instance's, except the RTM under RTMCAP (r->chain.rtm_cap) */
static uint64_t slot_buf_bytes(const struct agx_rnd *r, unsigned bi)
{
    return bi == AGX_RB_RTM ? agx_rnd_slot_rtm_bytes(r->b[bi].bytes, r->chain.rtm_cap) : r->b[bi].bytes;
}

agx_status agx_rnd_chain_alloc(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k, struct agx_rnd *r, unsigned n, uint32_t id_extra0)
{
    const _Bool win = r != NULL && r->guat != NULL && r->win6 != 0;
    uint64_t at, wend, fwat, fwtotal = 0, fixed;
    uint64_t plan[AGX_RND_CHAIN_SLOTS][AGX_RND_SLOT_NBUF];
    agx_status st = AGX_OK;
    const unsigned pg = (unsigned)(r != NULL ? knobv(&r->cfg, AGX_RK_PML_F_PG) : 0);

    if (!dev || !dev->os || !mm || !k || !r || !r->allocated || n < 2 || n > AGX_RND_CHAIN_SLOTS || id_extra0 == 0 || id_extra0 + (n - 2u) > AGX_RND_CHAIN_ID_MAX || r->b[AGX_RB_OPB].gpu == 0) {
        if (dev && dev->os)
            agx_log(dev->os, "agx: chain: slot plan refused: bad arguments (allocated %d n %u id_extra0 %u opb 0x%llx)\n", r ? (int)r->allocated : -1, n, (unsigned)id_extra0, r ? (unsigned long long)r->b[AGX_RB_OPB].gpu : 0ull); /* DWMCHAIN-HW */
        return AGX_EINVAL;
    }
    if (r->chain.n >= 2)
        return AGX_OK;
    /* the plan first: every VA and the FW span, refused as a whole before anything is allocated or mapped */
    at = (r->b[AGX_RB_OPB].gpu + r->b[AGX_RB_OPB].bytes + 0xffffull) & ~0xffffull; /* OPB is the last buffer of agx_rnd_alloc's loop */
    wend = win ? r->win6 + agx_rnd_s6_window_bytes(r->win6) : AGX_RND_S6_BASE3; /* the single instance has no window of its own: it may run up to the first 32 MiB window (slot 20) */
    for (unsigned s = 1; s < n; s++) {
        const uint64_t at0 = at;
        uint64_t fw0 = fwtotal;
        unsigned j;

        for (j = 0; j < AGX_RND_SLOT_NBUF; j++) {
            at = (at + 0xffffull) & ~0xffffull;
            plan[s][j] = at;
            at += slot_buf_bytes(r, slot_bufs[j]); /* every slot's buffer is as large as the instance's own, except the RTM under ChainRtmCap (a pass whose layout need is larger runs serially: agx_gpu_submit.c chain_eligible) */
            fwtotal += (slot_buf_bytes(r, slot_bufs[j]) + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1);
        }
        if (at > wend) { /* CHAIN1-HW: a slot costs about 4.8 MiB (its RTM is the instance's, 4.2 MiB), not the 190 KiB the first estimate said: the instance gets as many slots as its window holds (>= 2), the rest of the window is untouched */
            agx_log(dev->os, "agx: chain: slot %u does not fit the instance window (end 0x%llx, window end 0x%llx, a slot takes 0x%llx): %u slot(s) for this instance, blobs of more passes run one at a time\n", s, (unsigned long long)at, (unsigned long long)wend, (unsigned long long)(at - at0), s);
            at = at0;
            fwtotal = fw0;
            n = s;
            break;
        }
    }
    if (n < 2) {
        agx_log(dev->os, "agx: chain: not even 2 slots fit the instance window (window end 0x%llx): the instance runs its passes one at a time\n", (unsigned long long)wend);
        return AGX_ENOMEM;
    }
    /* DWMCHAIN2: the FW VA of a slot's buffers (its S1 is the PB state record 0xf binds to the slot's HW-buffer ID) is a function of the instance, not of the order of the mm's first fit. The
     * firmware keeps its per-ID table across the driver images of one boot; with the PB tag constant a new image binding the same ID to a new S1 was the "PBState must be unbind" assert (DWMCHAIN-HW
     * runs 1 and B, CHAIN2.md). CHAIN3: every new binding carries a fresh tag (rnd_pb_tag), so the range is only a convenience (stable logs); where an earlier image made it, or it does not fit, the first fit is used. */
    fixed = agx_rnd_chain_fw_base(id_extra0);
    if (fixed != 0 && n > 1 && fwtotal / (n - 1) > AGX_RND_CHAIN_FW_STRIDE) {
        agx_log(dev->os, "agx: chain: a slot takes %llu KiB of firmware VA, more than the fixed stride of %llu KiB (ChainRtmCap too large): first-fit range\n", (unsigned long long)(fwtotal / (n - 1) >> 10),
                (unsigned long long)(AGX_RND_CHAIN_FW_STRIDE >> 10));
        fixed = 0;
    }
    if (fixed != 0) {
        _Bool stale = 0;

        st = agx_mm_reserve_at(mm, AGX_MM_BAND_FW9, fixed, AGX_RND_CHAIN_FW_INST_BYTES, AGX_MM_OWNER_KSM, &stale);
        if (st == AGX_OK) {
            r->chain.fw_resv = fixed;
            r->chain.fw_resv_bytes = AGX_RND_CHAIN_FW_INST_BYTES;
            agx_log(dev->os, "agx: chain: slot firmware range of this instance fixed at 0x%llx\n", (unsigned long long)fixed);
        } else if (stale) {
            /* CHAIN3: an earlier driver image of this boot made this range (its IDs are bound to that image's S1). No refusal: the slots take the first fit below (new FW VA, new memory; the old leaves stay mapped, D-11)
             * and the bind carries a fresh tag, which the firmware takes as a rebind (RE-ANSWER-CHAIN2). */
            agx_log(dev->os, "agx: chain: the slot range 0x%llx of HW-buffer IDs %u.. was made by an earlier driver image of this boot: first-fit range, the bind carries a fresh PB tag\n", (unsigned long long)fixed, (unsigned)id_extra0);
            fixed = 0;
        } else if (st == AGX_ENOMEM) {
            return st;
        } else {
            agx_log(dev->os, "agx: chain: the fixed slot firmware range 0x%llx is taken (status %d): first-fit range\n", (unsigned long long)fixed, (int)st);
            fixed = 0;
        }
    }
    if (fixed == 0) {
        st = agx_mm_reserve(mm, AGX_MM_BAND_FW9, fwtotal, AGX_MM_OWNER_KSM, &r->chain.fw_resv);
        if (st != AGX_OK) {
            agx_log(dev->os, "agx: chain: the FW9 reservation of %llu KiB for the slots failed (status %d)\n", (unsigned long long)(fwtotal >> 10), (int)st); /* DWMCHAIN-HW */
            r->chain.fw_resv = 0;
            return st;
        }
        r->chain.fw_resv_bytes = fwtotal;
    }
    fwat = r->chain.fw_resv;
    r->chain.id_extra0 = id_extra0;
    r->chain.s[0].hwid = (uint32_t)knobv(&r->cfg, AGX_RK_PM_PAGES);
    for (unsigned s = 1; s < n && st == AGX_OK; s++) {
        r->chain.s[s].hwid = id_extra0 + s - 1u;
        if (fixed != 0)
            fwat = fixed + (uint64_t)(s - 1u) * AGX_RND_CHAIN_FW_STRIDE;
        for (unsigned j = 0; j < AGX_RND_SLOT_NBUF && st == AGX_OK; j++) {
            const unsigned bi = slot_bufs[j];
            struct agx_ksm_buf *b = &r->chain.s[s].b[j];
            const uint64_t span = (slot_buf_bytes(r, bi) + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1), fw_i = fwat;

            fwat += span;
            b->bytes = slot_buf_bytes(r, bi);
            b->va = agx_alloc_coherent(dev->os, b->bytes, AGX_UAT_PAGE, &b->pa);
            if (!b->va) {
                st = AGX_ENOMEM;
                break;
            }
            st = agx_winram_dev_check(dev, b->pa, b->bytes);
            if (st == AGX_OK) {
                st = agx_uat_map(mm->uat, fw_i, b->pa, span, AGX_UAT_CLASS_FWBUF_RW);
                if (st == AGX_EUNRESOLVED)
                    st = agx_uat_map_replace(mm->uat, fw_i, b->pa, span, AGX_UAT_CLASS_FWBUF_RW);
                if (st == AGX_OK)
                    b->fwva = fw_i;
            }
            if (st == AGX_OK) {
                st = rnd_map2(r, mm, bi, plan[s][j], b->pa, b->bytes);
                if (st == AGX_OK)
                    b->gpu = plan[s][j];
            }
            /* the aliases of the instance's own RTM / PML (PML_F_PG 2 and 3, see agx_rnd_alloc): a slot's page list and region headers are read at gpu + 2^36 as well */
            if (st == AGX_OK && (bi == AGX_RB_RTM || bi == AGX_RB_PML) && (pg == 2 || pg == 3))
                st = rnd_map2(r, mm, bi, b->gpu + AGX_RND_PG_ALIAS, b->pa, b->bytes);
        }
    }
    if (st != AGX_OK) {
        agx_log(dev->os, "agx: chain: the slot buffers of this instance could not be made (status %d): the instance runs its passes one at a time\n", (int)st);
        rnd_chain_abort(dev, r, n);
        return st;
    }
    /* the time-stamp queue object of each record page, as agx_rnd_chan_setup leaves slot 0's (+8 = own FW VA): never read by the firmware (the channel's queue is slot 0's, channel state P+0x10), kept equal */
    for (unsigned s = 1; s < n; s++) {
        struct agx_ksm_buf *ta = &r->chain.s[s].b[0], *t3 = &r->chain.s[s].b[1];

        p64((uint8_t *)ta->va, AGX_RND_TA_TSQ + 8, ta->fwva + AGX_RND_TA_TSQ);
        p64((uint8_t *)t3->va, AGX_RND_3D_TSQ + 8, t3->fwva + AGX_RND_3D_TSQ);
    }
    slot_save(r, 0); /* slot 0 = the instance's own buffers; r->b[] holds them */
    r->chain.cur = 0;
    r->chain.busy = 0;
    r->chain.n = n;
    agx_log(dev->os, "agx: chain: %u slots (HW-buffer IDs %u, then %u..%u), %llu KiB extra, last VA 0x%llx%s\n", n, (unsigned)r->chain.s[0].hwid, (unsigned)id_extra0, (unsigned)(id_extra0 + n - 2u),
            (unsigned long long)(fwtotal >> 10), (unsigned long long)at, r->chain.rtm_cap != 0 ? " (ChainRtmCap: extra-slot RTM capped)" : "");
    return AGX_OK;
}

static agx_status rnd_chan_bind_slots(agx_dev *dev, struct agx_chans *chans, struct agx_rnd *r);
static void rnd_uma_bind_knobs(struct agx_rnd *r, const struct agx_ksm *k);

agx_status agx_rnd_chain_bind(agx_dev *dev, struct agx_chans *chans, const struct agx_ksm *k, struct agx_rnd *r)
{
    if (!dev || !dev->os || !chans || !k || !r || !r->allocated || !r->queues || r->chain.n < 2)
        return AGX_EINVAL;
    rnd_uma_bind_knobs(r, k); /* DWMCHAIN review: the hand-out's cfg was rebuilt by rctx_knobs without the UMABIND knobs; the records must carry what agx_rnd_chan_setup gave slot 0's (UmaBind 1: +0x36 / +0x3e / +0x46, and the 3D channel's record) */
    return rnd_chan_bind_slots(dev, chans, r);
}

agx_status agx_rnd_chain_late(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k, struct agx_rnd *r, unsigned inst, unsigned want, uint64_t rtm_cap)
{
    agx_status st;
    unsigned n;

    if (!dev || !dev->os || !mm || !k || !r || !r->allocated)
        return AGX_EINVAL;
    if (r->chain.n >= 2 || r->chain.late_tried)
        return AGX_EAGAIN;
    r->chain.late_tried = 1;
    n = agx_rnd_chain_slots_for(inst, want);
    if (n < 2) { /* the instance's HW-buffer IDs are past the last one the firmware takes */
        agx_log(dev->os, "agx: chain: late: instance %u has no HW-buffer IDs for extra slots (want %u): it runs its passes one at a time\n", inst, want);
        return AGX_ENOMEM;
    }
    r->chain.want = n;
    r->chain.id_extra0 = agx_rnd_chain_id_extra0(inst);
    r->chain.rtm_cap = rtm_cap;
    r->replaced_any = r->replaced_ctx0 = 0;
    st = agx_rnd_chain_alloc(dev, mm, k, r, n, r->chain.id_extra0);
    if (r->replaced_any) { /* the leaves of an earlier driver instance at these VAs were replaced (a reload): context 0 is invalidated as agx_rnd_alloc does after its own mapping; the user context's invalidate is the unpark's */
        (void)agx_uat_ctx_invalidate(dev, 0, AGX_UAT_INV_REG | (dev->os->tlbi_asid ? AGX_UAT_INV_CPU : 0), 0, dev->os->tlbi_asid);
        r->replaced_any = r->replaced_ctx0 = 0;
    }
    if (st == AGX_OK)
        r->chain.unbound = 1; /* the slots' IDs still have to be bound (agx_rnd_chain_bind) before the first chained blob. DWMCHAIN review: always, fail closed: an instance whose queue registration never completed
                               * (r->queues 0, e.g. a create that timed out and was parked) is refused by agx_rnd_chain_bind and its slots are dropped, never used with IDs the firmware was not told */
    if (st == AGX_OK)
        agx_log(dev->os, "agx: chain: late slots for instance %u (ChainLate): %u slots, RTM of an extra slot capped at %llu KiB\n", inst, r->chain.n, (unsigned long long)(rtm_cap >> 10));
    return st;
}

static void rnd_chain_free(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r)
{
    if (r->chain.n >= 2 && r->chain.cur != 0)
        agx_rnd_slot_select(r, 0);
    for (unsigned s = 1; s < AGX_RND_CHAIN_SLOTS; s++)
        for (unsigned j = AGX_RND_SLOT_NBUF; j-- > 0;) {
            struct agx_ksm_buf *b = &r->chain.s[s].b[j];
            const unsigned bi = slot_bufs[j];

            if (b->gpu) {
                if ((bi == AGX_RB_RTM && r->rtm_alias) || (bi == AGX_RB_PML && r->pml_alias))
                    rnd_unmap2(r, mm, bi, b->gpu + AGX_RND_PG_ALIAS, b->bytes);
                rnd_unmap2(r, mm, bi, b->gpu, b->bytes);
            }
            if (b->fwva)
                (void)agx_uat_unmap(mm->uat, b->fwva, (b->bytes + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1));
            if (b->va)
                agx_free_coherent(dev->os, b->va, b->bytes);
            *b = (struct agx_ksm_buf){0};
        }
    if (r->chain.fw_resv != 0)
        (void)agx_mm_forget(mm, r->chain.fw_resv);
    r->chain.fw_resv = r->chain.fw_resv_bytes = 0;
    r->chain.n = r->chain.cur = 0;
    r->chain.busy = 0;
}

/* map the arena pages of one segment that are not mapped yet (which = 0: at the captured VA, 1: at + AGX_RND_PG_ALIAS); a page already mapped keeps its leaf */
static agx_status rpl_arena_map(struct agx_mm *mm, struct agx_rnd *r, uint64_t va, uint32_t off, uint32_t size, unsigned which)
{
    uint8_t *bm = which ? r->rpl.aalias : r->rpl.amap;

    for (uint32_t o = 0; o < size; o += AGX_UAT_PAGE) {
        uint32_t pg = (off + o) / AGX_UAT_PAGE;
        agx_status s;

        if (bm[pg >> 3] >> (pg & 7) & 1)
            continue;
        s = agx_uat_map(RUAT(r, mm), va + o + (which ? AGX_RND_PG_ALIAS : 0), r->rpl.arena_pa + off + o, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW);
        if (s != AGX_OK)
            return s;
        bm[pg >> 3] |= (uint8_t)(1u << (pg & 7));
    }
    return AGX_OK;
}

static _Bool rpl_arena_used(const struct agx_rnd *r)
{
    for (unsigned i = 0; i < sizeof r->rpl.amap; i++)
        if (r->rpl.amap[i] | r->rpl.aalias[i])
            return 1;
    return 0;
}

/* Design a: the first own-buffer mapping (or alias mapping) that [va, va + size) (and, with alias, [va + ALIAS, ...)) overlaps; 1 and the colliding range, else 0 */
static _Bool rpl_own_overlap(const struct agx_rnd *r, uint64_t va, uint32_t size, _Bool alias, uint64_t *lo, uint64_t *len)
{
    for (unsigned e = 0; e < r->rpl.own.nseg; e++) {
        for (unsigned k = 0; k < 2; k++) {
            uint64_t o = r->rpl.own.dst[e] + (k ? AGX_RND_PG_ALIAS : 0);

            if (k && !r->rpl.own.alias[e])
                continue;
            for (unsigned j = 0; j < 2; j++) {
                uint64_t n = va + (j ? AGX_RND_PG_ALIAS : 0);

                if (j && !alias)
                    continue;
                if (n < o + r->rpl.own.size[e] && o < n + size) {
                    *lo = n > o ? n : o;
                    *len = (n + size < o + r->rpl.own.size[e] ? n + size : o + r->rpl.own.size[e]) - *lo;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Design b: the own-buffer extent that holds [va, va + size) whole, -1 when none does */
static int rpl_own_cover(const struct agx_rnd *r, uint64_t va, uint32_t size)
{
    for (unsigned e = 0; e < r->rpl.own.nseg; e++)
        if (va >= r->rpl.own.dst[e] && va - r->rpl.own.dst[e] <= r->rpl.own.size[e] && size <= r->rpl.own.size[e] - (va - r->rpl.own.dst[e]))
            return (int)e;
    return -1;
}

/* the one log line of the second-set paths: which design, and which own-buffer mappings stay mapped (and idle, or reused) */
static void rpl_own_say(agx_dev *dev, const struct agx_rnd *r, const char *design)
{
    uint64_t lo = ~0ull, hi = 0;

    for (unsigned e = 0; e < r->rpl.own.nseg; e++) {
        if (r->rpl.own.dst[e] < lo)
            lo = r->rpl.own.dst[e];
        if (r->rpl.own.dst[e] + r->rpl.own.size[e] > hi)
            hi = r->rpl.own.dst[e] + r->rpl.own.size[e];
    }
    agx_log(dev->os, "agx_rnd_replay: second set after an own-buffer replay, %s; the own-buffer mappings stay (%u extents in GPU VA 0x%llx..0x%llx, buffer 0x%x bytes), nothing "
                     "mapped over them, nothing unmapped\n", design, r->rpl.own.nseg, (unsigned long long)lo, (unsigned long long)hi, (unsigned)r->rpl.own.bytes);
}

/* put the knobs back and drop the loaded replay WITHOUT unmapping anything (the replay_off tail; an own-buffer replay's mappings and buffer stay, see rpl.own) */
static void rpl_retire(struct agx_rnd *r)
{
    for (unsigned i = 0; i < r->rpl.nseg; i++)
        r->rpl.alias[i] = 0;
    for (unsigned i = 0; i < AGX_RK_COUNT; i++) /* a knob the load changed and nobody changed since goes back to what it was before the load */
        if (r->cfg.set[i] == r->rpl.cfg_post.set[i] && r->cfg.v[i] == r->rpl.cfg_post.v[i]) {
            r->cfg.set[i] = r->rpl.cfg_pre.set[i];
            r->cfg.v[i] = r->rpl.cfg_pre.v[i];
        }
    r->rpl.arena = 0;
    r->rpl.on = 0;
    r->rpl.stage = 0;
    r->rpl.rt_bytes = 0;
    r->rpl.nseg = 0;
    r->rpl.npre = 0;
    (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_REPLAY, 0);
}

/* POOLLEAK.md: a replay's staging block stays for the boot (the UAT is grow-only, the firmware is live). It must not eat the reserve the UAT table pages of every process live on: after a few
 * replays the pool had 1792 KiB left and every CreateContext was refused (P195-HW). With no room beyond the reserve the replay is refused, the contexts keep their tables. */
static _Bool rpl_pool_ok(agx_dev *dev, uint64_t bytes, const char *what)
{
    const size_t room = agx_pool_headroom(dev->os);

    if (room == (size_t)-1 || bytes <= room)
        return 1;
    agx_log(dev->os, "agx_rnd_replay: no %s (%llu KiB): %llu KiB of the reserved pool are left above the table-page reserve; a replay block is kept for the boot, so it would starve CreateContext (POOLLEAK.md)\n", what,
            (unsigned long long)(bytes >> 10), (unsigned long long)(room >> 10));
    return 0;
}

agx_status agx_rnd_replay(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r, const void *img, size_t len, unsigned mode)
{
    struct agx_rpl rp;
    struct agx_rpl_stats st = {0}; /* MSVC C4701: out-parameter fills are not seen as definite */
    uint64_t dst[AGX_RPL_MAXSEG];
    uint32_t off[AGX_RPL_MAXSEG], total = 0;
    uint64_t sentinel;
    agx_status s;
    unsigned mapped = 0, nk;
    _Bool arena = 0, inplace = 0;
    int a_seg = -1;
    uint64_t olo = 0, olen = 0;

    if (!dev || !dev->os || !mm || !mm->uat || !r || !r->allocated || (mode != 1 && mode != 2)) {
        if (dev && dev->os)
            agx_log(dev->os, "agx_rnd_replay: refused: not allocated or bad mode\n");
        return AGX_EINVAL;
    }
    s = agx_rpl_open(&rp, img, len);
    if (s == AGX_OK && (rp.nseg > AGX_RPL_MAXSEG || rp.rec_len != sizeof r->rpl.rec))
        s = AGX_EINVAL;
    if (s == AGX_OK) {
        for (unsigned i = 0; i < rp.nseg; i++) {
            struct agx_rpl_seg g;

            agx_rpl_seg_get(&rp, i, &g);
            if ((g.gpu | g.size) & (AGX_UAT_PAGE - 1)) {
                agx_log(dev->os, "agx_rnd_replay: segment %u not 16 KiB aligned\n", i);
                return AGX_EINVAL; /* the UAT maps 16 KiB pages; checked before anything loaded is touched */
            }
        }
    }
    if (s == AGX_OK && mode == 1 && agx_rpl_plan_arena(&rp, dst, off, &total) == AGX_OK) {
        if (r->rpl.own.have) { /* design a: the arena's VAs must not touch a mapping the own-buffer replay holds (nothing can be remapped or unmapped) */
            for (unsigned i = 0; i < rp.nseg && a_seg < 0; i++) {
                struct agx_rpl_seg g;

                agx_rpl_seg_get(&rp, i, &g);
                if (rpl_own_overlap(r, dst[i], g.size, knobv(&r->cfg, AGX_RK_RPL_ALIAS) && dst[i] + g.size <= AGX_RND_PG_ALIAS * 15, &olo, &olen))
                    a_seg = (int)i;
            }
        }
        if (a_seg < 0 && !r->rpl.arena_va && rpl_pool_ok(dev, AGX_RPL_ARENA_BYTES, "staging arena")) {
            r->rpl.arena_va = agx_alloc_coherent(dev->os, AGX_RPL_ARENA_BYTES, AGX_UAT_PAGE, &r->rpl.arena_pa);
            if (r->rpl.arena_va && agx_winram_dev_check(dev, r->rpl.arena_pa, AGX_RPL_ARENA_BYTES) != AGX_OK) {
                agx_free_coherent(dev->os, r->rpl.arena_va, AGX_RPL_ARENA_BYTES);
                r->rpl.arena_va = 0;
            }
            if (!r->rpl.arena_va)
                agx_log(dev->os, "agx_rnd_replay: no %u-byte staging arena: this replay gets its own buffer (one per boot)\n", (unsigned)AGX_RPL_ARENA_BYTES);
        }
        arena = a_seg < 0 && r->rpl.arena_va != 0; /* an overlap with the own-buffer mappings: design b is tried instead */
    }
    if (s == AGX_OK && !arena && r->rpl.own.have) { /* design b: restage in place into the own buffer when every segment lies inside one of its extents */
        s = agx_rpl_plan(&rp, mode == 2 ? 0x2000000ull : 0, mode == 2 ? AGX_RND_RPL_HI : 0, dst, off, &total);
        for (unsigned i = 0; s == AGX_OK && i < rp.nseg; i++) {
            struct agx_rpl_seg g;
            int e;

            agx_rpl_seg_get(&rp, i, &g);
            e = rpl_own_cover(r, dst[i], g.size);
            if (e < 0) {
                agx_log(dev->os, "agx_rnd_replay: refused (design b): segment %u (GPU VA 0x%llx, 0x%x bytes) lies in no extent of the own-buffer replay of this boot, and a new mapping "
                                 "needs memory the own buffer does not have; this set cannot follow it in this boot: nothing staged, nothing touched\n",
                        i, (unsigned long long)dst[i], (unsigned)g.size);
                if (a_seg >= 0)
                    agx_log(dev->os, "agx_rnd_replay: (design a was no way either: segment %d overlaps own-buffer VA 0x%llx..0x%llx, so the arena cannot hold this set beside it)\n", a_seg,
                            (unsigned long long)olo, (unsigned long long)(olo + olen));
                return AGX_EINVAL;
            }
            if (knobv(&r->cfg, AGX_RK_RPL_ALIAS) && dst[i] + g.size <= AGX_RND_PG_ALIAS * 15 && !r->rpl.own.alias[e]) {
                agx_log(dev->os, "agx_rnd_replay: refused (design b): segment %u (GPU VA 0x%llx) wants an alias mapping at +0x1000000000 and the own-buffer extent holding it has none: nothing staged, "
                                 "nothing touched\n", i, (unsigned long long)dst[i]);
                return AGX_EINVAL;
            }
            off[i] = r->rpl.own.off[e] + (uint32_t)(dst[i] - r->rpl.own.dst[e]);
        }
        total = r->rpl.own.bytes;
        inplace = s == AGX_OK;
    } else if (s == AGX_OK && !arena) {
        if (rpl_arena_used(r)) {
            agx_log(dev->os, "agx_rnd_replay: refused: an arena replay was staged in this boot and this one needs its own buffer (mode 2 or outside the arena windows): its VAs "
                             "may be mapped already and the UAT is grow-only\n");
            return AGX_EINVAL;
        }
        s = agx_rpl_plan(&rp, mode == 2 ? 0x2000000ull : 0, mode == 2 ? AGX_RND_RPL_HI : 0, dst, off, &total);
    }
    if (s != AGX_OK) {
        agx_log(dev->os, "agx_rnd_replay: container open / plan failed: status %d\n", (int)s);
        return s;
    }
    if (r->rpl.on) { /* an arena replay: unload it (nothing unmapped, its knobs put back); an own-buffer replay: retired, its mappings stay; the new container is staged over it */
        if (r->rpl.arena)
            (void)agx_rnd_replay_off(dev, mm, r);
        else
            rpl_retire(r);
    }
    r->rpl.cfg_pre = r->cfg;
    for (unsigned i = 0; i < rp.nseg; i++) {
        struct agx_rpl_seg g;

        agx_rpl_seg_get(&rp, i, &g);
        if (dst[i] & (AGX_UAT_PAGE - 1)) {
            agx_log(dev->os, "agx_rnd_replay: segment %u: destination not 16 KiB aligned\n", i);
            return AGX_EINVAL; /* the UAT maps 16 KiB pages */
        }
        r->rpl.size[i] = g.size;
        r->rpl.src[i] = g.gpu;
        r->rpl.off[i] = off[i];
        if (g.kind == AGX_RPL_SEG_RT && !r->rpl.rt_bytes) {
            r->rpl.rt_off = off[i];
            r->rpl.rt_bytes = g.size;
            r->rpl.rt_gpu = dst[i];
        }
    }
    if (arena) {
        r->rpl.stage = r->rpl.arena_va;
        r->rpl.stage_pa = r->rpl.arena_pa;
        for (uint32_t o = 0; o < total; o++) /* pages of an earlier container that this one does not name stay mapped: they read zero */
            ((uint8_t *)r->rpl.stage)[o] = 0;
    } else if (inplace) { /* the own buffer again: every byte rewritten, the extents this set does not name read zero */
        r->rpl.stage = r->rpl.own.stage;
        r->rpl.stage_pa = r->rpl.own.stage_pa;
        for (uint32_t o = 0; o < total; o++)
            ((uint8_t *)r->rpl.stage)[o] = 0;
    } else if (rpl_pool_ok(dev, total, "own staging buffer")) {
        r->rpl.stage = agx_alloc_coherent(dev->os, total, AGX_UAT_PAGE, &r->rpl.stage_pa);
    }
    if (!r->rpl.stage) {
        r->rpl.rt_bytes = 0;
        return AGX_ENOMEM;
    }
    r->rpl.stage_bytes = total;
    s = agx_winram_dev_check(dev, r->rpl.stage_pa, total);
    if (s == AGX_OK) {
        s = agx_rpl_apply(&rp, dst, off, r->rpl.stage, r->rpl.rec, &st);
        if (s != AGX_OK)
            agx_log(dev->os, "agx_rnd_replay: relocation refused: status %d, %u bad site(s), first bad site %u, %u zero site(s) skipped\n", (int)s, (unsigned)st.bad, (unsigned)st.bad_first,
                    (unsigned)st.zero);
    } else {
        agx_log(dev->os, "agx_rnd_replay: staging not in device RAM: status %d\n", (int)s);
    }
    for (unsigned i = 0; s == AGX_OK && !inplace && i < rp.nseg; i++) {
        s = arena ? rpl_arena_map(mm, r, dst[i], off[i], r->rpl.size[i], 0) : agx_uat_map(RUAT(r, mm), dst[i], r->rpl.stage_pa + off[i], r->rpl.size[i], AGX_UAT_CLASS_GPU_RW);
        if (s == AGX_OK)
            mapped++;
        else
            agx_log(dev->os, "agx_rnd_replay: segment %u (GPU VA 0x%llx, 0x%x bytes) not mapped: status %d\n", i, (unsigned long long)dst[i], (unsigned)r->rpl.size[i], (int)s);
    }
    if (s != AGX_OK) {
        if (!arena && !inplace) { /* arena pages that did get mapped stay mapped (they are recorded in amap and belong to the arena for the whole boot) */
            for (unsigned i = 0; i < mapped; i++)
                (void)agx_uat_unmap(RUAT(r, mm), dst[i], r->rpl.size[i]);
            agx_free_coherent(dev->os, r->rpl.stage, total);
        }
        r->rpl.stage = 0;
        r->rpl.rt_bytes = 0;
        return s;
    }
    for (unsigned i = 0; i < rp.nseg; i++) {
        r->rpl.dst[i] = dst[i];
        r->rpl.alias[i] = 0;
        if (inplace) {
            r->rpl.alias[i] = knobv(&r->cfg, AGX_RK_RPL_ALIAS) && dst[i] + r->rpl.size[i] <= AGX_RND_PG_ALIAS * 15; /* the extent's alias exists (checked above) */
        } else if (knobv(&r->cfg, AGX_RK_RPL_ALIAS) && dst[i] + r->rpl.size[i] <= AGX_RND_PG_ALIAS * 15) {
            agx_status sa = arena ? rpl_arena_map(mm, r, dst[i], off[i], r->rpl.size[i], 1)
                                  : agx_uat_map(RUAT(r, mm), dst[i] + AGX_RND_PG_ALIAS, r->rpl.stage_pa + off[i], r->rpl.size[i], AGX_UAT_CLASS_GPU_RW);

            r->rpl.alias[i] = sa == AGX_OK;
            if (sa != AGX_OK)
                agx_log(dev->os, "agx_rnd_replay: alias of segment %u at 0x%llx not mapped: status %d\n", i, (unsigned long long)(dst[i] + AGX_RND_PG_ALIAS), (int)sa);
        }
    }
    r->rpl.nseg = rp.nseg;
    nk = agx_rpl_knobs_keep(r->rpl.rec, sizeof r->rpl.rec, &r->cfg, (unsigned)knobv(&r->cfg, AGX_RK_RPL_KEEP)); /* RPL_KEEP: hand-set knobs win (clear-nothing-report.md) */
    sentinel = knobv(&r->cfg, AGX_RK_RT_SENTINEL);
    if (r->rpl.rt_bytes)
        agx_rnd_rt_prefill((uint8_t *)r->rpl.stage + r->rpl.rt_off, r->rpl.rt_bytes, (uint32_t)(knobv(&r->cfg, AGX_RK_RT_W) * knobv(&r->cfg, AGX_RK_RT_H) * 4),
                           (uint32_t)sentinel, (unsigned)knobv(&r->cfg, AGX_RK_RPL_TAG));
    if (r->rpl.rt_bytes)
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_RT_VA, r->rpl.rt_gpu);
#ifndef AGX_FBC_OFF
    if (r->rpl.rt_bytes && knobv(&r->cfg, AGX_RK_FBC_UNCOMP)) { /* FBC_UNCOMP: the uncompressed-target experiment (agx_fbc_rt.h) */
        struct agx_fbc_rt_stat fs;
        agx_status fst = agx_fbc_rt_replay_prep((uint8_t *)r->rpl.stage, r->rpl.off, r->rpl.size, rp.nseg, r->rpl.rt_off, r->rpl.rt_bytes, r->rpl.rt_gpu,
                                                (uint32_t)knobv(&r->cfg, AGX_RK_RT_W), (uint32_t)knobv(&r->cfg, AGX_RK_RT_H), (uint32_t)knobv(&r->cfg, AGX_RK_FBC_UNCOMP),
                                                (uint32_t)knobv(&r->cfg, AGX_RK_CLEAR_RGBA), &fs);

        agx_log(dev->os, "agx_rnd_replay: FBC_UNCOMP 0x%x: status %d, %u descriptor(s) name the target (%u texture state, %u store state), %u patched\n", (unsigned)knobv(&r->cfg, AGX_RK_FBC_UNCOMP),
                (int)fst, (unsigned)fs.seen, (unsigned)fs.n_tex, (unsigned)fs.n_store, (unsigned)fs.patched);
    }
#endif
    (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_REPLAY, mode);
    agx_dcache_clean(dev->os, r->rpl.stage, total < 0x10000 ? total : 0x10000);
    for (uint32_t o = 0x10000; o < total; o += 0x10000)
        agx_dcache_clean(dev->os, (uint8_t *)r->rpl.stage + o, total - o < 0x10000 ? total - o : 0x10000);
    r->rpl.npre = 0; /* the caller installs the pre-pass images of its expectation (agx_rnd_rpl_pre_set) */
    r->rpl.on = 1;
    r->rpl.arena = arena;
    r->rpl.cfg_post = r->cfg;
    if (!arena && !inplace) { /* the first own-buffer replay of the boot: its mappings are recorded, they outlive every later load */
        r->rpl.own.have = 1;
        r->rpl.own.stage = r->rpl.stage;
        r->rpl.own.stage_pa = r->rpl.stage_pa;
        r->rpl.own.bytes = total;
        r->rpl.own.nseg = rp.nseg;
        for (unsigned i = 0; i < rp.nseg; i++) {
            r->rpl.own.dst[i] = dst[i];
            r->rpl.own.size[i] = r->rpl.size[i];
            r->rpl.own.off[i] = off[i];
            r->rpl.own.alias[i] = r->rpl.alias[i];
        }
    }
    if (inplace)
        rpl_own_say(dev, r, "design b: restaged in place into the own buffer");
    else if (arena && r->rpl.own.have)
        rpl_own_say(dev, r, "design a: staged in the arena beside them");
    agx_log(dev->os, "agx_rnd_replay: %u segments mapped (%s%s), %u sites relocated, %u unresolved, %u zero, %u bytes staged, user block set %u knobs\n", rp.nseg,
            mode == 2 ? "rebased" : "captured VAs", arena ? ", arena" : "", (unsigned)st.relocs, (unsigned)st.unresolved, (unsigned)st.zero, (unsigned)total, nk);
    return AGX_OK;
}

/* unload a replay (`agxfw render 13`, or a second `render 9` over an arena replay) so that another container can be staged in the same boot; the render buffers stay */
agx_status agx_rnd_replay_off(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r)
{
    if (!dev || !mm || !mm->uat || !r || !r->rpl.on)
        return AGX_EINVAL;
    if (!r->rpl.arena) {
        if (RUAT(r, mm)->fw_live) { /* agx_uat_unmap refuses (Ruling D-11): freeing the buffer would leave GPU mappings of memory the pool hands out again */
            if (dev->os)
                agx_log(dev->os, "agx_rnd_replay_off: refused: this replay has its own buffer and the firmware is live (no unmap): it stays loaded\n");
            return AGX_EUNRESOLVED;
        }
        for (unsigned i = 0; i < r->rpl.own.nseg; i++) { /* every extent the own buffer ever mapped, not only the ones of the loaded set */
            (void)agx_uat_unmap(RUAT(r, mm), r->rpl.own.dst[i], r->rpl.own.size[i]);
            if (r->rpl.own.alias[i])
                (void)agx_uat_unmap(RUAT(r, mm), r->rpl.own.dst[i] + AGX_RND_PG_ALIAS, r->rpl.own.size[i]);
        }
        agx_free_coherent(dev->os, r->rpl.own.stage, r->rpl.own.bytes);
        r->rpl.own.have = 0;
        r->rpl.own.nseg = 0;
        r->rpl.own.stage = 0;
    }
    rpl_retire(r);
    return AGX_OK;
}

static void rnd_zero(agx_dev *dev, void *va, uint64_t bytes)
{
    uint64_t *q = (uint64_t *)va;

    if (!va)
        return;
    for (uint64_t i = 0; i < bytes / 8; i++)
        q[i] = 0;
    agx_dcache_clean(dev->os, va, (size_t)bytes);
}

agx_status agx_rnd_park(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r)
{
    static const unsigned scrub[] = {AGX_RB_STREAM, AGX_RB_CSW, AGX_RB_ARR, AGX_RB_RT, AGX_RB_USER, AGX_RB_OPB, AGX_RB_PMB, AGX_RB_RTM};

    if (!dev || !dev->os || !mm || !r || !r->allocated || r->guat == NULL)
        return AGX_EINVAL;
    if (r->guat->fw_live)
        return AGX_EUNRESOLVED;
    if (r->rpl.own.have) { /* the own-buffer extents: unmapped from the user context's tables, the memory freed */
        for (unsigned i = 0; i < r->rpl.own.nseg; i++) {
            (void)agx_uat_unmap(r->guat, r->rpl.own.dst[i], r->rpl.own.size[i]);
            if (r->rpl.own.alias[i])
                (void)agx_uat_unmap(r->guat, r->rpl.own.dst[i] + AGX_RND_PG_ALIAS, r->rpl.own.size[i]);
        }
        rnd_zero(dev, r->rpl.own.stage, r->rpl.own.bytes);
        agx_free_coherent(dev->os, r->rpl.own.stage, r->rpl.own.bytes);
        r->rpl.own.have = 0;
        r->rpl.own.nseg = 0;
        r->rpl.own.stage = 0;
        r->rpl.own.bytes = 0;
    }
    if (r->rpl.arena_va) { /* every arena page ever mapped (whichever container named it): unmapped; the memory stays with the instance, zeroed */
        for (uint32_t pg = 0; pg < AGX_RPL_ARENA_PAGES; pg++) {
            const uint64_t va = agx_rpl_arena_va(pg * AGX_UAT_PAGE);

            if (r->rpl.amap[pg >> 3] >> (pg & 7) & 1)
                (void)agx_uat_unmap(r->guat, va, AGX_UAT_PAGE);
            if (r->rpl.aalias[pg >> 3] >> (pg & 7) & 1)
                (void)agx_uat_unmap(r->guat, va + AGX_RND_PG_ALIAS, AGX_UAT_PAGE);
        }
        for (unsigned i = 0; i < sizeof r->rpl.amap; i++)
            r->rpl.amap[i] = r->rpl.aalias[i] = 0;
        rnd_zero(dev, r->rpl.arena_va, AGX_RPL_ARENA_BYTES);
    }
    if (r->chain.n >= 2 && r->chain.cur != 0)
        agx_rnd_slot_select(r, 0);
    for (unsigned i = 0; i < sizeof scrub / sizeof scrub[0]; i++)
        rnd_zero(dev, r->b[scrub[i]].va, r->b[scrub[i]].bytes);
    for (unsigned s = 1; s < r->chain.n && r->chain.n >= 2; s++) /* CHAIN stage 1: the user-visible buffers of the extra slots (TA stream, context-switch state, region headers) */
        for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++)
            if (slot_bufs[j] == AGX_RB_STREAM || slot_bufs[j] == AGX_RB_CSW || slot_bufs[j] == AGX_RB_RTM)
                rnd_zero(dev, r->chain.s[s].b[j].va, r->chain.s[s].b[j].bytes);
    r->chain.busy = 0;
    if (r->rpl.on)
        rpl_retire(r);
    r->rpl.on = 0;
    r->rpl.arena = 0;
    r->rpl.stage = 0;
    r->rpl.npre = 0;
    r->rpl.rt_bytes = 0;
    r->rpl.nseg = 0;
    for (unsigned i = 0; i < sizeof r->rpl.rec; i++) /* the previous owner's user block */
        r->rpl.rec[i] = 0;
    r->exposed = 0;
    r->prepared = 0;
    r->keep_rt = 0;
    r->grow_fallback = 0;
    return AGX_OK;
}

void agx_rnd_free(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r)
{
    if (!dev || !mm || !r || (mm->uat && RUAT(r, mm)->fw_live))
        return;
    if (r->rpl.own.have) { /* the own-buffer mappings of the boot, loaded or retired */
        for (unsigned i = 0; i < r->rpl.own.nseg; i++) {
            (void)agx_uat_unmap(RUAT(r, mm), r->rpl.own.dst[i], r->rpl.own.size[i]);
            if (r->rpl.own.alias[i])
                (void)agx_uat_unmap(RUAT(r, mm), r->rpl.own.dst[i] + AGX_RND_PG_ALIAS, r->rpl.own.size[i]);
        }
        agx_free_coherent(dev->os, r->rpl.own.stage, r->rpl.own.bytes);
        r->rpl.own.have = 0;
        r->rpl.own.nseg = 0;
    }
    r->rpl.on = 0;
    r->rpl.arena = 0;
    r->rpl.stage = 0;
    r->rpl.npre = 0;
    if (r->rpl.arena_va) { /* every arena page ever mapped in this boot, whichever container named it */
        for (uint32_t pg = 0; pg < AGX_RPL_ARENA_PAGES; pg++) {
            uint64_t va = agx_rpl_arena_va(pg * AGX_UAT_PAGE);

            if (r->rpl.amap[pg >> 3] >> (pg & 7) & 1)
                (void)agx_uat_unmap(RUAT(r, mm), va, AGX_UAT_PAGE);
            if (r->rpl.aalias[pg >> 3] >> (pg & 7) & 1)
                (void)agx_uat_unmap(RUAT(r, mm), va + AGX_RND_PG_ALIAS, AGX_UAT_PAGE);
        }
        for (unsigned i = 0; i < sizeof r->rpl.amap; i++)
            r->rpl.amap[i] = r->rpl.aalias[i] = 0;
        agx_free_coherent(dev->os, r->rpl.arena_va, AGX_RPL_ARENA_BYTES);
        r->rpl.arena_va = 0;
    }
    rnd_chain_free(dev, mm, r); /* CHAIN stage 1: the extra slots first (the alias words below still say which aliases exist); slot 0 is selected again */
    if (r->pmb_alias)
        rnd_unmap2(r, mm, AGX_RB_PMB, r->pmb_alias, r->b[AGX_RB_PMB].bytes);
    r->pmb_alias = 0;
    if (r->rtm_alias)
        rnd_unmap2(r, mm, AGX_RB_RTM, r->rtm_alias, r->b[AGX_RB_RTM].bytes);
    r->rtm_alias = 0;
    if (r->pml_alias)
        rnd_unmap2(r, mm, AGX_RB_PML, r->pml_alias, r->b[AGX_RB_PML].bytes);
    r->pml_alias = 0;
    if (r->opb_alias)
        rnd_unmap2(r, mm, AGX_RB_OPB, r->opb_alias, r->b[AGX_RB_OPB].bytes);
    r->opb_alias = 0;
    for (unsigned i = AGX_RB_COUNT; i-- > 0;) {
        struct agx_ksm_buf *b = &r->b[i];

        if (b->gpu)
            rnd_unmap2(r, mm, i, b->gpu, b->bytes);
        if (b->fwva && r->fw_resv != 0) /* inside the instance's reservation: the leaves go here, the extent below */
            (void)agx_uat_unmap(mm->uat, b->fwva, (b->bytes + AGX_UAT_PAGE - 1) & ~(uint64_t)(AGX_UAT_PAGE - 1));
        else if (b->fwva)
            (void)agx_mm_unmap(mm, b->fwva);
        if (b->va)
            agx_free_coherent(dev->os, b->va, b->bytes);
        b->va = 0;
        b->gpu = b->fwva = 0;
    }
    if (r->fw_resv != 0)
        (void)agx_mm_forget(mm, r->fw_resv);
    r->fw_resv = r->fw_resv_bytes = 0;
    r->done_mask = 0;
    r->allocated = 0;
}

static void rnd_kq(const struct agx_rnd *r, unsigned i, struct agx_ksm_q *kq)
{
    *kq = (struct agx_ksm_q){.q = (uint32_t)knobv(&r->cfg, i ? AGX_RK_Q_3D : AGX_RK_Q_TA), .dm = i ? AGX_DM_3D : AGX_DM_TA, .k80 = r->b[i ? AGX_RB_KQ_3D : AGX_RB_KQ_TA].gpu,
                             .k88 = r->b[i ? AGX_RB_KQ_3D : AGX_RB_KQ_TA].fwva};
}

/* UMABIND: the registry's UmaBind (k->uma_bind) and the pool's list VAs into the knobs agx_rnd_resolve / agx_rnd_pm_fill / the config record read */
static void rnd_uma_bind_knobs(struct agx_rnd *r, const struct agx_ksm *k)
{
    (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_UMA_BIND, k->uma_bind);
    if (k->uma_bind) {
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_UMA_PLIST, k->b[AGX_KSM_B_UMAL].gpu);
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_UMA_BLIST, k->b[AGX_KSM_B_UMAL].gpu + AGX_KSM_UMAL_LIST_BYTES);
    }
}

/* CHAIN3: the tag of record 0xf (+0x76) for the binding {S1, ctx} of HW-buffer ID id. PB_TAG != 0 = that fixed value (the old behaviour). Auto: a re-bind of the same S1 and context keeps the tag this image
 * gave it; anything else gets a fresh tag, a real CNTVCT reading strictly above the last one handed out (not last + 1: it must also exceed what an earlier driver image of the boot used, and the counter does
 * that). Never 0 or 1 (a dead timer: last + 1, still strictly increasing inside the image). RE-ANSWER-CHAIN2: the firmware takes the rebind path for any tag that differs from the stored one. */
static uint64_t rnd_pb_tag(agx_dev *dev, const struct agx_rnd_cfg *cfg, uint64_t s1, uint32_t ctx, uint32_t id)
{
    const uint64_t fixed = knobv(cfg, AGX_RK_PB_TAG) != 0 ? knobv(cfg, AGX_RK_PB_TAG) : dev->pb_tag_fixed;
    uint64_t t = 0;
    unsigned n;

    if (fixed != 0) {
        if (id < sizeof dev->pb_tag / sizeof dev->pb_tag[0])
            dev->pb_tag[id].tag = 0; /* CHAIN3 review: the firmware now holds the fixed tag for this ID: a later auto bind must not reuse an older auto tag as if it were still stored (it differs from the fixed one anyway, so this only keeps the table honest) */
        return fixed;
    }
    if (id < sizeof dev->pb_tag / sizeof dev->pb_tag[0] && dev->pb_tag[id].tag != 0 && dev->pb_tag[id].s1 == s1 && dev->pb_tag[id].ctx == ctx)
        return dev->pb_tag[id].tag;
    if (id < sizeof dev->pb_tag / sizeof dev->pb_tag[0] && dev->pb_tag[id].tag != 0 && dev->pb_tag[id].ctx != ctx) /* CHAIN3 review (RE-ANSWER-CHAIN2 F4): with fresh tags the firmware no longer catches a second owner of one ID */
        agx_log(dev->os, "agx: PB bind: HW-buffer ID %u was bound by context %u in this image and is now bound by context %u (a second live owner of the ID? RE F4)\n", id, dev->pb_tag[id].ctx, ctx);
    for (n = 0; n < 64; n++) { /* at most a few ticks (42 ns each) until the counter has moved past the last tag */
        t = agx_gtimer(dev->os);
        if (t == 0)
            t = agx_now_ticks(dev->os);
        if (t > dev->pb_tag_last && t > 1)
            break;
    }
    if (t <= dev->pb_tag_last || t <= 1)
        t = (dev->pb_tag_last > 1 ? dev->pb_tag_last : 1) + 1; /* a dead or stuck timer */
    dev->pb_tag_last = t;
    if (id < sizeof dev->pb_tag / sizeof dev->pb_tag[0]) {
        dev->pb_tag[id].s1 = s1;
        dev->pb_tag[id].ctx = ctx;
        dev->pb_tag[id].tag = t;
    }
    return t;
}

/* record 0xf of channel i (0 TA, 1 3D): the record bytes, the push into the channel's command array, the DataMaster ring entry and the kick. The second half of agx_rnd_chan_setup's loop body,
 * split out so that the AGX_RND_REBIND experiment repeats exactly these steps (same code, not a copy). The channel state words (P / H) are NOT initialised here. */
static agx_status rnd_chan_push_cfg_at(agx_dev *dev, struct agx_chans *chans, struct agx_rnd *r, unsigned i, uint32_t cfg_off)
{
    agx_status st;
    const unsigned ch = i ? AGX_RB_CH_3D : AGX_RB_CH_TA, ring = AGX_CHAN_RING_DM(i ? AGX_DM_3D : AGX_DM_TA, 0);
    struct agx_chan_ring *rg = &chans->ring[ring];
    uint8_t *p = r->b[ch].va;
    uint64_t f = r->b[ch].fwva;
    struct agx_ksm_q kq;
    agx_dm_entry e = {0};

    rnd_kq(r, i, &kq);
    /* record 0xf: +0x1a = 1, +0x22 = DataMaster (0 TA / 1 3D, K: initKSMKickQueueConfigUpdateCommand), +0x32 = context */
    st = agx_ksm_cfg_record(&kq, 1, i ? AGX_DM_3D : AGX_DM_TA, (uint32_t)knobv(&r->cfg, AGX_RK_CTX), 0, 0, p + cfg_off);
    if (st == AGX_OK && knobv(&r->cfg, AGX_RK_UMA_BIND)) { /* the research notes Q4 / D1: Apple's +0x36 pool state, +0x3e list id (any fixed id but -1), +0x46 slot 0; +0x1a stays as agx_ksm_cfg_record set it */
        uint8_t *cf = p + cfg_off;

        p64(cf, 0x36, r->b[AGX_RB_PMS].fwva + AGX_RND_PM_UMAST);
        p64(cf, 0x3e, 1);
        p32(cf, 0x46, 0);
    }
    if (st == AGX_OK && i == 0 && knobv(&r->cfg, AGX_RK_PB_BIND)) { /* TA submitBuffer kext: bind the PB state to its HW-buffer ID */
        uint8_t *cf = p + cfg_off;

        const uint64_t s1 = r->b[AGX_RB_PMS].fwva + AGX_RND_PM_S1;
        const uint32_t id = (uint32_t)knobv(&r->cfg, AGX_RK_PM_PAGES), ctx = (uint32_t)knobv(&r->cfg, AGX_RK_CTX);

        if (id > AGX_RND_CHAIN_ID_MAX) { /* CHAIN3 review: record 0xf does no range check on +0x7e (RE-ANSWER-CHAIN2: the table holds IDs 0..126; a larger ID writes the firmware's other state): never sent */
            agx_log(dev->os, "agx: PB bind: HW-buffer ID %u is past the firmware's table (<= %u): record 0xf not sent\n", id, (unsigned)AGX_RND_CHAIN_ID_MAX);
            st = AGX_EINVAL;
        } else {
            const uint64_t tag = rnd_pb_tag(dev, &r->cfg, s1, ctx, id);

            p64(cf, 0x6e, s1);
            p64(cf, 0x76, tag);
            p32(cf, 0x7e, id);
            agx_log(dev->os, "agx: PB bind: HW-buffer ID %u S1 0x%llx ctx %u tag 0x%llx%s\n", id, (unsigned long long)s1, ctx, (unsigned long long)tag,
                    knobv(&r->cfg, AGX_RK_PB_TAG) != 0 || dev->pb_tag_fixed != 0 ? " (fixed)" : "");
            p32(cf, 0x82, (uint32_t)knobv(&r->cfg, AGX_RK_Q_3D));
        }
    }
    if (st == AGX_OK)
        st = agx_chan_dm_push(p + AGX_KSM_PG_H, (uint64_t *)(p + AGX_KSM_PG_ARRAY), AGX_KSM_CHAN_N, f + cfg_off);
    e.channel = f + AGX_KSM_PG_P;
    e.type = i ? AGX_DM_3D : AGX_DM_TA;
    e.stamp = (uint16_t)*(volatile uint32_t *)(p + AGX_KSM_PG_H + 0x40);
    e.slot = (uint8_t)kq.q;
    e.flags = 1;
    agx_dcache_clean(dev->os, p, AGX_UAT_PAGE);
    agx_dcache_clean(dev->os, r->b[i ? AGX_RB_3D : AGX_RB_TA].va, AGX_UAT_PAGE);
    if (st == AGX_OK)
        st = agx_chan_push_dm(chans, ring, &e);
    agx_dcache_clean(dev->os, rg->entries, rg->entries_bytes);
    agx_dcache_clean(dev->os, rg->hdr, sizeof *rg->hdr);
    if (st == AGX_OK)
        st = agx_rtkit_send_kick(dev, 0, AGX_KICK_DM(0, i ? AGX_DM_3D : AGX_DM_TA));
    return st;
}

static agx_status rnd_chan_push_cfg(agx_dev *dev, struct agx_chans *chans, struct agx_rnd *r, unsigned i)
{
    return rnd_chan_push_cfg_at(dev, chans, r, i, AGX_KSM_PG_CFG);
}

/* CHAIN stage 1: record 0xf of every extra slot. The PB-state binding (+0x6e S1 FW VA, +0x7e HW-buffer ID) is what F0:0x1248c case 0xf stores in the firmware's per-ID slot table DAT_70560, which the
 * recovery walk F0:0xfc98 reads for EVERY ID bit of DAT_72d20: a slot whose ID was never bound would be an empty entry in that walk (ta0-2b: FAR 0x14, a firmware crash). So each extra slot pushes its own
 * record (same builder as slot 0's, the slot's PM state and ID, at AGX_RND_SLOT_CFG_OFF + 0x100 * (s - 1) of the channel page, one DM-ring entry and kick each) right after slot 0's. TA channel: with PB_BIND
 * (the default); both channels with UMA_BIND (the pool state words +0x36 / +0x3e / +0x46 name the slot's PM struct). OPEN(whether the firmware accepts record 0xf again for the same queue: the
 * AGX_RND_REBIND experiment did exactly this on slot 0 only; T3 on hardware decides). */
static agx_status rnd_chan_bind_slots(agx_dev *dev, struct agx_chans *chans, struct agx_rnd *r)
{
    agx_status st = AGX_OK;
    const _Bool had_pm = r->cfg.set[AGX_RK_PM_PAGES];
    const uint64_t pm0 = r->cfg.v[AGX_RK_PM_PAGES];

    for (unsigned s = 1; s < r->chain.n && st == AGX_OK; s++) {
        agx_rnd_slot_select(r, s);
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_PM_PAGES, agx_rnd_chain_hwid(r, s));
        for (unsigned i = 0; i < 2 && st == AGX_OK; i++)
            if ((i == 0 && knobv(&r->cfg, AGX_RK_PB_BIND)) || knobv(&r->cfg, AGX_RK_UMA_BIND))
                st = rnd_chan_push_cfg_at(dev, chans, r, i, AGX_RND_SLOT_CFG_OFF + 0x100u * (s - 1u));
    }
    agx_rnd_slot_select(r, 0);
    r->cfg.set[AGX_RK_PM_PAGES] = had_pm;
    r->cfg.v[AGX_RK_PM_PAGES] = pm0;
    return st;
}

agx_status agx_rnd_chan_setup(agx_dev *dev, struct agx_chans *chans, struct agx_ksm *k, struct agx_rnd *r)
{
    agx_status st = AGX_OK;

    if (!dev || !dev->os || !chans || !k || !r || !r->allocated)
        return AGX_EINVAL;
    rnd_uma_bind_knobs(r, k);
    for (unsigned i = 0; i < 2 && st == AGX_OK; i++) {
        const unsigned ch = i ? AGX_RB_CH_3D : AGX_RB_CH_TA, rec = i ? AGX_RB_3D : AGX_RB_TA;
        uint8_t *p = r->b[ch].va;
        uint64_t f = r->b[ch].fwva;
        uint32_t tsq = i ? AGX_RND_3D_TSQ : AGX_RND_TA_TSQ;

        st = agx_chan_dm_state_init(p + AGX_KSM_PG_P, p + AGX_KSM_PG_H, f + AGX_KSM_PG_H, f + AGX_KSM_PG_ARRAY, 0, 0, 0, AGX_KSM_CHAN_N);
        if (st != AGX_OK)
            break;
        p32(p, AGX_KSM_PG_P + 0x28, 0); /* priority k = ring 0 (as the compute queue) */
        p64(p, AGX_KSM_PG_P + 0x10, r->b[rec].fwva + tsq); /* the channel's time-stamp queue lives in its record page, as the CL one */
        p64((uint8_t *)r->b[rec].va, tsq + 8, r->b[rec].fwva + tsq);
        st = rnd_chan_push_cfg(dev, chans, r, i);
    }
    if (st == AGX_OK && r->chain.n >= 2)
        st = rnd_chan_bind_slots(dev, chans, r);
    r->queues = st == AGX_OK;
    return st;
}

#if AGX_RND_REBIND
agx_status agx_rnd_pb_repush(agx_dev *dev, struct agx_chans *chans, struct agx_rnd *r)
{
    if (!dev || !dev->os || !chans || !r || !r->allocated || !r->queues)
        return AGX_EINVAL;
    return rnd_chan_push_cfg(dev, chans, r, 0);
}

agx_status agx_rnd_tsq_reset(agx_dev *dev, struct agx_rnd *r)
{
    if (!dev || !dev->os || !r || !r->allocated || !r->queues)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 2; i++) {
        const unsigned rec = i ? AGX_RB_3D : AGX_RB_TA;
        const uint32_t tsq = i ? AGX_RND_3D_TSQ : AGX_RND_TA_TSQ;
        uint8_t *q = (uint8_t *)r->b[rec].va + tsq;

        for (unsigned b = 0; b < 0x20; b++)
            q[b] = 0;
        p64((uint8_t *)r->b[rec].va, tsq + 8, r->b[rec].fwva + tsq);
        agx_dcache_clean(dev->os, q, 0x20);
    }
    r->ts[0] = r->ts[1] = 1;
    r->count[0] = r->count[1] = 0;
    r->last_ta_ts = r->last_3d_ts = 0;
    r->have_prev3d = 0;
    r->prepared = 0;
    return AGX_OK;
}

void agx_rnd_hw_forget(struct agx_rnd *r)
{
    if (r)
        r->hw[0] = r->hw[1] = 0;
}
#endif

bool agx_rnd_chan_done(const struct agx_chans *chans, const struct agx_rnd *r)
{
    if (!chans || !r || !r->queues)
        return false;
    for (unsigned i = 0; i < 2; i++) {
        const agx_chan_record *h = chans->ring[AGX_CHAN_RING_DM(i ? AGX_DM_3D : AGX_DM_TA, 0)].hdr;
        const volatile uint32_t *p = (const volatile uint32_t *)r->b[i ? AGX_RB_CH_3D : AGX_RB_CH_TA].va;
        uint32_t end = p[(AGX_KSM_PG_H + 0x40) / 4];

        if (h->read != h->write || p[AGX_KSM_PG_H / 4] != end || p[(AGX_KSM_PG_H + 0x30) / 4] != end)
            return false;
    }
    return true;
}

agx_status agx_rnd_hw_config(agx_dev *dev, struct agx_rnd *r)
{
    if (!dev || !dev->os || !r || !r->allocated)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 2; i++) {
        struct agx_ksm_q kq;
        uint64_t a, b;
        agx_status st;

        if (r->hw[i])
            continue;
        rnd_kq(r, i, &kq);
        st = agx_ksm_doorbell_words(&kq, &a, &b);
        if (st != AGX_OK)
            return st;
        agx_wr64(dev->os, dev->gfx_base + AGX_KSM_DOORBELL_A_OFF, a);
        agx_wr64(dev->os, dev->gfx_base + AGX_KSM_DOORBELL_B_OFF, b);
        agx_wr64(dev->os, dev->gfx_base + AGX_KSM_PIO_KICK_SET + 8, kq.q >= 64 ? 1ULL << (kq.q & 63) : 0);
        agx_wr64(dev->os, dev->gfx_base + AGX_KSM_PIO_KICK_SET, kq.q < 64 ? 1ULL << (kq.q & 63) : 0);
        r->hw[i] = 1;
    }
    return AGX_OK;
}

/* the doorbell of one queue: addKicks through the indirect port (kext) */
static agx_status ring_add(agx_dev *dev, unsigned q, uint64_t ts)
{
    uint64_t a = 0;
    uint32_t cnt = 0;
    agx_status st = agx_ksm_addkicks_words(q, 1, &a, &cnt);

    if (st != AGX_OK)
        return st;
    agx_ksm_lsub_note(dev, q, ts); /* FWREC.md: the last submitted TS of queue q, read by the firmware's recovery walk */
    agx_wr64(dev->os, dev->gfx_base + AGX_KSM_DOORBELL_A_OFF, a);
    agx_wr64(dev->os, dev->gfx_base + AGX_KSM_DOORBELL_B_OFF, cnt);
    return AGX_OK;
}

static agx_status ring_kick(agx_dev *dev, unsigned q, uint64_t ts)
{
    agx_status st = ring_add(dev, q, ts);

    return st == AGX_OK ? agx_rtkit_send_kick(dev, 0, AGX_KICK_KSM_WAKE) : st;
}

agx_status agx_rnd_send(agx_dev *dev, struct agx_ksm *k, struct agx_rnd *r, unsigned which, uint32_t value)
{
    agx_status st = agx_rnd_prepare(dev, k, r, which, value);

    return st == AGX_OK ? agx_rnd_kick(dev, r, which, value) : st;
}

agx_status agx_rnd_prepare(agx_dev *dev, struct agx_ksm *k, struct agx_rnd *r, unsigned which, uint32_t value)
{
    uint64_t val[AGX_RK_COUNT], rtm_z;
    uint8_t *ta, *r3, *sta, *s3d;
    agx_status st;
    _Bool lay_ok;
    uint64_t pt[7] = {0}, pcl[AGX_RB_COUNT] = {0}; /* BYSTANDER: PREPSPLIT step ticks (dev->prep_split) */

    if (!dev || !dev->os || !k || !r || !r->allocated || !r->queues || which < 1 || which > 2 || !k->b[AGX_KSM_B_STAMP].va)
        return AGX_EINVAL;
    if (dev->prep_split)
        pt[0] = agx_now_ticks(dev->os);
    st = agx_rnd_hw_config(dev, r);
    if (st != AGX_OK)
        return st;
    rnd_uma_bind_knobs(r, k);
    r->lay.ts_ta = r->ts[0];
    r->lay.ts_3d = r->ts[1];
    r->lay.val_ta = value;
    r->lay.val_3d = value + 1;
    r->lay.count_ta = r->count[0];
    r->lay.count_3d = r->count[1];
    r->lay.job = 0x5a5a0000ull | (value & 0xffff);
    st = agx_rnd_resolve(&r->cfg, &r->lay, val);
    if (st != AGX_OK)
        return st;
    lay_ok = agx_rnd_rtm_layout(val, &r->rtm_lay) == AGX_OK;
    if (lay_ok && r->rtm_lay.need > r->b[AGX_RB_RTM].bytes)
        return AGX_ENOMEM; /* the tiler would write past the mapped RTM buffer (a page fault, or silently into the next buffer): refused before anything is written or kicked; the monitor logs the sizes */
    rtm_z = agx_rnd_rtm_zero_span(r->b[AGX_RB_RTM].bytes, dev->rtm_zero_need, lay_ok, r->rtm_lay.need, r->rtm_hw_va != NULL && r->rtm_hw_va == r->b[AGX_RB_RTM].va, r->rtm_hw);
    if (dev->prep_split)
        pt[1] = agx_now_ticks(dev->os);
    ta = r->b[AGX_RB_TA].va;
    r3 = r->b[AGX_RB_3D].va;
    sta = (uint8_t *)r->b[AGX_RB_KQ_TA].va + (r->ts[0] & 0xff) * AGX_KSM_ENTRY_BYTES;
    s3d = (uint8_t *)r->b[AGX_RB_KQ_3D].va + (r->ts[1] & 0xff) * AGX_KSM_ENTRY_BYTES;
    /* buffers that a job fills or reads: rebuilt every run so a repeat starts from the same bytes */
    if (agx_rnd_rtm_zero_skip(dev->rtm_zero_pass_off, V(KEEP_SCENE) != 0, lay_ok, r->rtm_pz_va, r->rtm_pz_need, r->b[AGX_RB_RTM].va, lay_ok ? r->rtm_lay.need : 0)) {
        /* RTMCAP, RtmZeroPass 0: this slot's RTM was zeroed for a pass of the same need and nothing since left it in a state the next pass must not see (the kext never zeroes a window: Q5 of RE-ANSWER-NATIVEPERF);
         * nothing is written, so nothing is cleaned either; rtm_hw stays as it is (the same need) */
        rtm_z = 0;
        r->rtm_pz_skips++;
    } else if (!V(KEEP_SCENE)) { /* KEEP_SCENE: a 3D-only stage reads the previous TA-only stage's tile map and parameter pages untouched */
        if (!dev->rtm_zero_need)
            for (size_t i = 0; i < r->b[AGX_RB_RTM].bytes; i++)
                ((uint8_t *)r->b[AGX_RB_RTM].va)[i] = 0;
        else
            memset(r->b[AGX_RB_RTM].va, 0, (size_t)rtm_z);
    }
    if (dev->rtm_zero_need) { /* what this job's tiler may write: its need; after a zeroing nothing else is non-zero, KEEP_SCENE adds to what was there */
        const uint64_t need = lay_ok ? r->rtm_lay.need : r->b[AGX_RB_RTM].bytes;
        const _Bool kept = r->rtm_hw_va != NULL && r->rtm_hw_va == r->b[AGX_RB_RTM].va;

        if (V(KEEP_SCENE))
            r->rtm_hw = kept ? (need > r->rtm_hw ? need : r->rtm_hw) : r->b[AGX_RB_RTM].bytes;
        else
            r->rtm_hw = need;
        r->rtm_hw_va = r->b[AGX_RB_RTM].va;
    } else
        r->rtm_hw_va = NULL;
    if (rtm_z != 0 && !V(KEEP_SCENE) && lay_ok) { /* RTMCAP: what this slot's RTM was zeroed for (a skip leaves it as it was); anything else forgets it */
        r->rtm_pz_va = r->b[AGX_RB_RTM].va;
        r->rtm_pz_need = r->rtm_lay.need;
    } else if (rtm_z != 0) {
        r->rtm_pz_va = NULL;
        r->rtm_pz_need = 0;
    }
    if (dev->prep_split)
        pt[2] = agx_now_ticks(dev->os);
    if (!V(KEEP_SCENE) && (V(PMB_FILL) & 0xff)) { /* diagnostic: no PM page reads as zero */
        for (size_t i = 0; i < r->b[AGX_RB_PMB].bytes; i++)
            ((uint8_t *)r->b[AGX_RB_PMB].va)[i] = (uint8_t)V(PMB_FILL);
        agx_dcache_clean(dev->os, r->b[AGX_RB_PMB].va, r->b[AGX_RB_PMB].bytes);
    }
    agx_rnd_stream(val, r->b[AGX_RB_STREAM].va, r->b[AGX_RB_STREAM].bytes);
    if (!r->keep_rt)
        for (size_t i = 0; i < r->b[AGX_RB_RT].bytes; i += 4)
            p32(r->b[AGX_RB_RT].va, i, (uint32_t)val[AGX_RK_RT_SENTINEL]);
    st = V(KEEP_SCENE) ? AGX_OK : agx_rnd_pm_fill(val, &r->lay, r->b[AGX_RB_PMS].va, r->b[AGX_RB_PML].va, (uint32_t)r->b[AGX_RB_PML].bytes);
    if (st != AGX_OK)
        return st;
    if (!V(KEEP_SCENE)) /* the lists were just rebuilt with the knob's initial block count: the blocks listed by earlier growth answers are gone, so the count of them is too */
        r->exposed = 0;
    if (!V(KEEP_SCENE) && V(PBD) && k->b[AGX_KSM_B_PBD].va && V(PM_PAGES) < AGX_PBD_TABLE_BYTES / 16) { /* loadPBDesc -> halLoadPBDesc before the TA (kext) */
        uint32_t *e = (uint32_t *)((uint8_t *)k->b[AGX_KSM_B_PBD].va + 16 * V(PM_PAGES));
        const uint8_t *s1 = (const uint8_t *)r->b[AGX_RB_PMS].va + AGX_RND_PM_S1;
        static const uint32_t ring0[4] = {0, 0, 0, 0}; /* a fresh manager: resetHWParamBufferState zeroes HWPB+0x34..+0x43 */
        uint64_t a = 0;
        uint32_t cnt = s1[0x34] | s1[0x35] << 8 | s1[0x36] << 16 | (uint32_t)s1[0x37] << 24, w[4] = {e[0], e[1], e[2], e[3]};

        for (unsigned b = 0; b < 8; b++)
            a |= (uint64_t)s1[0x28 + b] << (8 * b);
        agx_rnd_pbd_entry(a, cnt, ring0, w);
        for (unsigned i = 0; i < 4; i++)
            e[i] = w[i];
        agx_dcache_clean(dev->os, e, 16);
    }
    if (dev->prep_split)
        pt[3] = agx_now_ticks(dev->os);
    for (size_t i = 0; i < AGX_RND_TA_TSQ; i++) /* record, notifier, threshold word; the time-stamp queue stays */
        ta[i] = 0;
    for (size_t i = 0; i < AGX_RND_3D_TSQ; i++)
        r3[i] = 0;
    st = agx_ksm_ta_record(val, r->lay.gpu[AGX_RB_TA], ta);
    if (st == AGX_OK)
        st = agx_ksm_3d_record(val, r->lay.gpu[AGX_RB_3D], r3);
    if (st != AGX_OK)
        return st;
    if (r->rpl.on) {
        agx_rpl_mirror(r->rpl.rec, sizeof r->rpl.rec, r3); /* the 3D record's replayed part: always rebuilt (it is execution state, not picture) */
        if (!r->keep_rt) { /* keep mode skips exactly the target-size part: the prefill, its clean and the pre-pass images */
            if (r->rpl.rt_bytes) /* the replayed render target starts from the sentinel (and the macOS pre-pass tags, RPL_TAG) every run */
                agx_rnd_rt_prefill((uint8_t *)r->rpl.stage + r->rpl.rt_off, r->rpl.rt_bytes, (uint32_t)(val[AGX_RK_RT_W] * val[AGX_RK_RT_H] * 4), (uint32_t)val[AGX_RK_RT_SENTINEL],
                                   (unsigned)val[AGX_RK_RPL_TAG]);
            if (r->rpl.stage != NULL) /* M2 (agx_gpu_submit_render_proc): memory the core did not stage itself has no stage: nothing to clean here (the caller's cache hook did it) */
                agx_dcache_clean(dev->os, (uint8_t *)r->rpl.stage + r->rpl.rt_off, r->rpl.rt_bytes < 0x10000 ? r->rpl.rt_bytes : 0x10000);
            if (r->rpl.npre) { /* gate 12: every compared target starts as macOS had it (AGXEXP02 pre-pass runs) */
                agx_rnd_pre_apply(r->rpl.stage, r->rpl.stage_bytes, r->rpl.pre, r->rpl.npre);
                rpl_pre_clean(dev, r);
            }
        }
    }
    agx_rnd_notifier(ta, AGX_RND_TA_NOTE, r->lay.fw[AGX_RB_TA], r->count[0]);
    agx_rnd_notifier(r3, AGX_RND_3D_NOTE, r->lay.fw[AGX_RB_3D], r->count[1]);
    if (dev->prep_split)
        pt[4] = agx_now_ticks(dev->os);
    st = agx_ksm_ta_kick(val, r->lay.gpu[AGX_RB_TA], r->lay.fw[AGX_RB_TA], r->lay.fw[AGX_RB_CH_TA] + AGX_KSM_PG_P, r->ts[0], r->ts[0] - 1, r->have_prev3d ? r->last_3d_ts : 0, ta, sta);
    if (st == AGX_OK && V(DEP_TA) && r->have_prev3d) { /* CHAIN stage 0a: proof that the parent reached the entry (agx_ksm_ta_kick wrote it, read back from the entry itself) */
        uint64_t m = 0, p0 = 0, p1 = 0, t = 0;

        for (unsigned i = 0; i < 8; i++) {
            m |= (uint64_t)sta[0x20 + i] << (8 * i);
            p0 |= (uint64_t)sta[0x28 + i] << (8 * i);
            p1 |= (uint64_t)sta[0x30 + i] << (8 * i);
            t |= (uint64_t)sta[0x180 + i] << (8 * i);
        }
        if (r->dep_ta_kicks < 3 || r->dep_ta_type != (uint32_t)V(DEPT_TA))
            agx_log(dev->os, "agx: CHAIN 0a: TA kick ts %llu carries the previous 3D: mask 0x%llx parent0 0x%llx parent1 0x%llx types 0x%llx (DEPT_TA %llu)\n", (unsigned long long)r->ts[0], (unsigned long long)m,
                    (unsigned long long)p0, (unsigned long long)p1, (unsigned long long)t, (unsigned long long)V(DEPT_TA));
        r->dep_ta_kicks++;
        r->dep_ta_type = (uint32_t)V(DEPT_TA);
    }
    if (st == AGX_OK && which == 2)
        st = agx_ksm_3d_kick(val, r->lay.gpu[AGX_RB_3D], r->lay.fw[AGX_RB_3D], r->lay.fw[AGX_RB_CH_3D] + AGX_KSM_PG_P, r->ts[1], r->ts[1] - 1, r->ts[0], r3, s3d);
    if (st != AGX_OK)
        return st;
    if (dev->prep_split)
        pt[5] = agx_now_ticks(dev->os);
    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        if (i != AGX_RB_KQ_TA && i != AGX_RB_KQ_3D && !(i == AGX_RB_RTM && rtm_z == 0)) {
            const uint64_t c0 = dev->prep_split ? agx_now_ticks(dev->os) : 0;

            agx_dcache_clean(dev->os, r->b[i].va, i == AGX_RB_RTM ? (size_t)rtm_z : r->b[i].bytes < 0x10000 ? r->b[i].bytes : 0x10000); /* the RTM: the part zeroed above (the whole buffer unless RtmZeroNeed) */
            if (dev->prep_split)
                pcl[i] = agx_now_ticks(dev->os) - c0;
        }
    agx_dcache_clean(dev->os, sta, AGX_KSM_ENTRY_BYTES);
    agx_dcache_clean(dev->os, s3d, AGX_KSM_ENTRY_BYTES);
    r->prepared = which;
    if (dev->prep_split) {
        const uint64_t hz = agx_tick_hz(dev->os) ? agx_tick_hz(dev->os) : 1, n = ++dev->prep_n;
        unsigned i;

        pt[6] = agx_now_ticks(dev->os);
        if (n <= 4 || (n & 63u) == 1) { /* BYSTANDER: the first few and every 64th (the log is small): where the time of one prepare goes (us) */
            agx_log(dev->os, "agx: PREPSPLIT n %u rtm %p bytes %llu zspan %llu hw %llu zneed %d rpl %d: us setup %llu rtmz %llu strm_pm %llu rec %llu kick %llu clean %llu total %llu\n", (unsigned)n, r->b[AGX_RB_RTM].va,
                    (unsigned long long)r->b[AGX_RB_RTM].bytes, (unsigned long long)rtm_z, (unsigned long long)r->rtm_hw, (int)dev->rtm_zero_need, (int)r->rpl.on, (unsigned long long)((pt[1] - pt[0]) * 1000000u / hz),
                    (unsigned long long)((pt[2] - pt[1]) * 1000000u / hz), (unsigned long long)((pt[3] - pt[2]) * 1000000u / hz), (unsigned long long)((pt[4] - pt[3]) * 1000000u / hz),
                    (unsigned long long)((pt[5] - pt[4]) * 1000000u / hz), (unsigned long long)((pt[6] - pt[5]) * 1000000u / hz), (unsigned long long)((pt[6] - pt[0]) * 1000000u / hz));
            for (i = 0; i < AGX_RB_COUNT; i++)
                if (pcl[i] * 1000000u / hz >= 5)
                    agx_log(dev->os, "agx: PREPSPLIT n %u clean buf %u (%llu bytes, va %p): %llu us\n", (unsigned)n, i, (unsigned long long)r->b[i].bytes, r->b[i].va, (unsigned long long)(pcl[i] * 1000000u / hz));
        }
    }
    return AGX_OK;
}

agx_status agx_rnd_kick(agx_dev *dev, struct agx_rnd *r, unsigned which, uint32_t value)
{
    uint32_t qta, q3d;
    agx_status st;

    if (!dev || !r || which < 1 || which > 2 || r->prepared != which)
        return AGX_EINVAL;
    r->prepared = 0;
    if (knobv(&r->cfg, AGX_RK_UMA_BIND)) { /* UMABIND: the counter word of the pool state (+0x6c) counts the kicks sent; the firmware's +0x74 counts the completions (idle = equal) */
        volatile uint64_t *cnt = (volatile uint64_t *)((uint8_t *)r->b[AGX_RB_PMS].va + AGX_RND_PM_UMAST + AGX_RND_PM_UMACNT);

        *cnt += which;
        agx_dcache_clean(dev->os, (const void *)cnt, 8);
    }
    qta = (uint32_t)knobv(&r->cfg, AGX_RK_Q_TA);
    q3d = (uint32_t)knobv(&r->cfg, AGX_RK_Q_3D);
    if (r->kick_once && which == 2) { /* PERF.md section 9: both doorbells, then one wake word (the MMIO kick wakes the firmware by itself, WORK-SUBMISSION-RE addendum 3) */
        st = ring_add(dev, qta, r->ts[0]);
        if (st == AGX_OK)
            st = ring_add(dev, q3d, r->ts[1]);
        if (st == AGX_OK)
            st = agx_rtkit_send_kick(dev, 0, AGX_KICK_KSM_WAKE);
    } else {
        st = ring_kick(dev, qta, r->ts[0]);
        if (st == AGX_OK && which == 2)
            st = ring_kick(dev, q3d, r->ts[1]);
    }
    if (st != AGX_OK)
        return st;
    r->val_ta = value;
    r->val_3d = value + 1;
    r->kick_q[0] = qta;
    r->kick_q[1] = q3d;
    r->last_ta_ts = r->ts[0];
    r->ts[0]++;
    r->count[0]++;
    if (which == 2) {
        r->last_3d_ts = r->ts[1];
        r->have_prev3d = 1;
        r->ts[1]++;
        r->count[1]++;
    }
    return AGX_OK;
}

/* one PM state buffer's PB counters (the body of agx_rnd_pb_release): 1 when it wrote */
static int pb_release_one(agx_dev *dev, void *pms, uint32_t *ta_out, uint32_t *d3_out)
{
    volatile uint32_t *s = (volatile uint32_t *)((uint8_t *)pms + AGX_RND_PM_S1);
    uint32_t ta, d3;

    agx_dcache_inval(dev->os, (const void *)s, 0x20); /* the firmware wrote the counters */
    d3 = s[0];
    ta = s[0x14 / 4];
    if (ta_out)
        *ta_out = ta;
    if (d3_out)
        *d3_out = d3;
    if (ta == d3)
        return 0;
    s[0] = ta;
    agx_dcache_clean(dev->os, (const void *)s, 0x20);
    return 1;
}

int agx_rnd_pb_release(agx_dev *dev, struct agx_rnd *r, uint32_t *ta_out, uint32_t *d3_out)
{
    int wrote;

    if (ta_out)
        *ta_out = 0;
    if (d3_out)
        *d3_out = 0;
    agx_rnd_rtm_dirty(r); /* RTMCAP: a recovery (the only caller) may have cut a pass short: the next prepare of every slot zeroes its RTM */
    if (!dev || !dev->os || !r || !r->allocated || !r->b[AGX_RB_PMS].va)
        return 0;
    wrote = pb_release_one(dev, r->b[AGX_RB_PMS].va, ta_out, d3_out);
    /* CHAIN stage 1: every pass slot has its own PB state under its own HW-buffer ID; a recovery that skipped the 3D kick of a chained pass paused THAT PB's TA queue (reason 5), so each slot's counters are made
     * consistent the same way (the outputs report the first slot that needed a write, else slot 0's words) */
    for (unsigned sl = 1; r->chain.n >= 2 && sl < r->chain.n; sl++) {
        const struct agx_ksm_buf *b = agx_rnd_slot_buf_of(r, sl, AGX_RB_PMS);
        uint32_t ta = 0, d3 = 0;

        if (b != NULL && b->va != NULL && pb_release_one(dev, b->va, &ta, &d3)) {
            if (!wrote && ta_out)
                *ta_out = ta;
            if (!wrote && d3_out)
                *d3_out = d3;
            wrote = 1;
        }
    }
    return wrote;
}

bool agx_rnd_done(const struct agx_ksm *k, const struct agx_rnd *r, unsigned which)
{
    const volatile uint32_t *s;

    if (!k || !r || !k->b[AGX_KSM_B_STAMP].va)
        return false;
    s = (const volatile uint32_t *)k->b[AGX_KSM_B_STAMP].va;
    return s[knobv(&r->cfg, AGX_RK_Q_TA)] == r->val_ta && (which < 2 || s[knobv(&r->cfg, AGX_RK_Q_3D)] == r->val_3d);
}
