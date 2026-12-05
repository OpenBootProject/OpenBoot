// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agxumd_props.h.  Formulas transcribed from the analysed AGXMetalG17X (addresses in the header comment). */
#include "agxumd_props.h"

static uint32_t max_u(uint32_t a, uint32_t b) { return a > b ? a : b; }
static uint32_t sub_clamp(uint32_t a, uint32_t b) { return a > b ? a - b : 0; }
static uint32_t al8(uint32_t x) { return (x + 7u) & ~7u; }

void agx_props_stage(struct agx_stage_spill *o, uint32_t u24, uint32_t t438)
{
    o->a = (u24 * 32u + 0x1437fu) >> 16;
    o->b = (t438 * 32u + 0xffffu) >> 16;
    o->iv1 = ((t438 * 32u + 0xfffu) >> 12) + ((u24 * 32u + 0x537fu) >> 12);
    o->iv2 = o->a + o->b;
    o->p0 = o->iv2 * 10u + o->iv1 * 0x60u;            /* pipeline +0x44 (vertex) / +0x48 (fragment, plus the +0x1004 terms) */
    o->p4 = o->iv2 + o->iv1;
}

struct agx_uma_words agx_props_uma_ta(uint32_t u24, uint32_t t438, int capped)
{
    struct agx_stage_spill s;
    struct agx_uma_words w;
    agx_props_stage(&s, u24, t438);
    uint32_t p58 = AGX_PROPS_USC_TA, p5c = AGX_PROPS_N2_TA;            /* SpillInfoGen4: min(N, 8), min(N2, 16) */
    uint32_t p54 = p58 * (AGX_PROPS_PTC + 11) + 58;
    uint32_t i19 = sub_clamp(s.p4, AGX_PROPS_PTC), i1 = sub_clamp(s.p0, AGX_PROPS_PTC);
    uint32_t c14 = al8((i19 * p58 + p5c * s.iv2 + s.iv2 + p54 + 0x40) * AGX_PROPS_D1);
    uint32_t c18 = al8((p54 + i1 * p58 + s.iv2 + 0x40) * AGX_PROPS_D1);
    uint32_t n = capped ? AGX_PROPS_USC_TA : AGX_PROPS_USC_MAX;
    w.min_pool = (uint64_t)c14 << 12;
    w.ideal_pool = (uint64_t)c18 << 12;
    w.word2 = s.p0;
    w.self_reserve = (s.a + n * 11u + s.b + 10u) * AGX_PROPS_D1;
    return w;
}

struct agx_uma_words agx_props_uma_3d(uint32_t tw, uint32_t th, uint32_t S, uint32_t bpp, uint32_t a, uint32_t u24, uint32_t t438, uint32_t f1004)
{
    struct agx_stage_spill s;
    struct agx_uma_words w;
    agx_props_stage(&s, u24, t438);
    uint32_t x = f1004 ? (f1004 << 7) | 0x40u : 0, y = f1004 ? (max_u(f1004 << 7, 0x4000u) | 0x40u) : 0;
    uint32_t pw = ((x + 0xfffu) >> 12) * 0x40u + ((x + 0xffffu) >> 16) * 5u;      /* fragment pipeline +0x48 terms */
    uint32_t p0c = ((y + 0xffffu) >> 16) + ((y + 0xfffu) >> 12);                  /* fragment pipeline +0x54 */
    s.p0 += pw;
    uint32_t b = tw * th * S * bpp, c;
    if (S == 2) c = tw == 16 ? ((bpp * th) & 0xfffffffu) << 3 : (tw * th * bpp) >> 2;
    else if (S == 4) c = tw * th * bpp;
    else if (S == 8) c = tw * th * bpp * 4u;
    else c = 0;
    uint32_t bp = b ? b + 0x40u : 0;
    uint32_t u12 = (a + 0xffffu) >> 16, u13 = (bp + 0xffffu) >> 16, u11 = (c + 0xffffu) >> 16;
    uint32_t q2 = u12 + u11 + u13;
    uint32_t q17 = ((bp + 0xfffu) >> 12) + ((a + 0xfffu) >> 12) + ((c + 0xfffu) >> 12);
    uint32_t u30 = 6;                                                  /* ctx[0x1011]+0x4327 == 0 in every capture; 11 otherwise */
    uint32_t u9 = u30 < 8 ? u30 : 8;
    uint32_t q0 = u9 * q2 + u30 * q17, q4 = q2 + q17;
    uint32_t p50 = AGX_PROPS_USC_MAX * (AGX_PROPS_PTC + 11) + 58;
    uint32_t i7 = sub_clamp(q4 + s.p4, AGX_PROPS_PTC), i8 = sub_clamp(q0 + s.p0, AGX_PROPS_PTC);
    uint32_t i19 = u12 + u13 + s.a + s.b;
    uint32_t c14 = al8((p50 + u11 + (i7 + q4) * AGX_PROPS_USC_MAX + i19 + (p0c + s.iv2 + q2) * AGX_PROPS_N2 + 0x40) * AGX_PROPS_D1);
    uint32_t c18 = al8((i19 + i8 * AGX_PROPS_USC_MAX + p50 + u11 + 0x40) * AGX_PROPS_D1);
    w.min_pool = (uint64_t)c14 << 12;
    w.ideal_pool = (uint64_t)c18 << 12;
    w.word2 = q0 + s.p0;
    w.self_reserve = (s.a + AGX_PROPS_USC_MAX * 11u + s.b + u12 + u13 + u11 + 10u) * AGX_PROPS_D1;
    return w;
}

static struct agx_uma_words wmax(struct agx_uma_words a, struct agx_uma_words b)
{
    a.min_pool = a.min_pool > b.min_pool ? a.min_pool : b.min_pool;
    a.ideal_pool = a.ideal_pool > b.ideal_pool ? a.ideal_pool : b.ideal_pool;
    a.word2 = a.word2 > b.word2 ? a.word2 : b.word2;
    a.self_reserve = a.self_reserve > b.self_reserve ? a.self_reserve : b.self_reserve;
    return a;
}

struct agx_uma_words agx_props_ta_merge(const struct agx_stage_in *st, int n, int capped)
{
    struct agx_uma_words w = agx_props_uma_ta(0, 0, capped);
    for (int i = 0; i < n; i++) w = wmax(w, agx_props_uma_ta(st[i].scratch, st[i].t438, capped));
    return w;
}

struct agx_uma_words agx_props_3d_merge(uint32_t tw, uint32_t th, uint32_t S, uint32_t bpp, uint32_t a, const struct agx_stage_in *st, int n)
{
    struct agx_uma_words w = agx_props_uma_3d(tw, th, S, bpp, a, 0, 0, 0);
    for (int i = 0; i < n; i++) w = wmax(w, agx_props_uma_3d(tw, th, S, bpp, a, st[i].scratch, st[i].t438, st[i].frag_1004));
    return w;
}

void agx_props_pass(const struct agx_stage_in *vs, const struct agx_stage_in *fs, uint32_t tw, uint32_t th, uint32_t S, uint32_t bpp, struct agx_uma_words *ta, struct agx_uma_words *d3)
{
    const struct agx_stage_in fst[2] = { *fs, { 0, AGX_PROPS_HELPER_T438, 0 } };

    *ta = agx_props_ta_merge(vs, 1, 1);
    *d3 = agx_props_3d_merge(tw, th, S, bpp, 0, fst, 2);
}

struct agx_stage_in agx_props_stage_from_reply(const struct agx_reply_stage *r, uint32_t depth)
{
    struct agx_stage_in s;
    uint32_t sc = r->f41 + (r->f14 - r->f41) * depth;
    s.scratch = sc > r->f31 ? sc : r->f31;
    s.t438 = r->f42 + r->f38 * depth;
    s.frag_1004 = r->frag_f0;
    return s;
}

struct agx_reply_stage agx_props_reply_from_agx3c(uint32_t frame_words, uint32_t base, uint32_t level, uint32_t f0)
{
    struct agx_reply_stage r = { 4u * frame_words, 4u * frame_words, 0, base, level, f0 };
    return r;
}

uint32_t agx_props_f838(int has_draw, uint32_t n) { return (has_draw && n) ? n + 1u : 0u; }
uint32_t agx_props_bg_low(int has_bg, uint32_t fb1324) { return has_bg ? fb1324 : 0u; }
