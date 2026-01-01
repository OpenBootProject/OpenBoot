// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_props against the corpus (data/props_corpus.tsv: 271 scenes of corpus 3).  The model is evaluated with the stage inputs of a shader without scratch:
 * "default" (t438 = 1: the compiler's stack / frame field of the usual shaders) and "zero" (t438 = 0); per word a scene counts as equal when either input set gives
 * the captured value.  The counts are printed; the asserted numbers are the measured ones (a regression gate, not a claim that the rest is wrong: the rest needs the
 * per-shader compiler-reply fields that no capture holds). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "agx_test.h"
#include "agxumd_props.h"
#define TA_MIN_EQ 269
#define TA_IDEAL_EQ 270
#define TA_W2_EQ 270
#define TA_SELF_EQ 269
#define D3_MIN_EQ 269
#define D3_IDEAL_EQ 264
#define D3_W2_EQ 265
#define D3_SELF_EQ 271

struct row { char name[64]; unsigned tw, th, s, bpp; unsigned long long ta[4], d3[4], f838, bg, pbg; };

static int load(struct row *rows, int max)
{
    FILE *f = fopen("data/props_corpus.tsv", "r");
    if (!f) f = fopen("tests/agxumd_host/data/props_corpus.tsv", "r");
    if (!f) return -1;
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f) && n < max) {
        if (line[0] == '#') continue;
        struct row *r = &rows[n];
        if (sscanf(line, "%63s %u %u %u %u %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx", r->name, &r->tw, &r->th, &r->s, &r->bpp,
                   &r->ta[0], &r->ta[1], &r->ta[2], &r->ta[3], &r->d3[0], &r->d3[1], &r->d3[2], &r->d3[3], &r->f838, &r->bg, &r->pbg) == 16) n++;
    }
    fclose(f);
    return n;
}

static int eqw(const struct agx_uma_words *w, const unsigned long long *o, int k)
{
    unsigned long long v[4] = { w->min_pool, w->ideal_pool, w->word2, w->self_reserve };
    return v[k] == o[k];
}

static struct row rows[300];

TEST(model_classes_are_exact)
{
    /* TA: usual vertex stage, and the no-vertex-program zero case with the capped and the uncapped USC count */
    struct agx_uma_words a = agx_props_uma_ta(0, 1, 1), c = agx_props_uma_ta(0, 0, 1), b = agx_props_uma_ta(0, 0, 0);
    CHECK_EQ(a.min_pool, 0x7e8000); CHECK_EQ(a.ideal_pool, 0x26e8000); CHECK_EQ(a.word2, 0x254); CHECK_EQ(a.self_reserve, 0xc8);
    CHECK_EQ(c.min_pool, 0x7c8000); CHECK_EQ(c.ideal_pool, 0x2048000); CHECK_EQ(c.word2, 0x1ea); CHECK_EQ(c.self_reserve, 0xc6);
    CHECK_EQ(b.self_reserve, 0xf2);
    /* 3D: 32x32 1 sample 8 B/px, and 32x16 4 samples */
    struct agx_uma_words d = agx_props_uma_3d(32, 32, 1, 8, 0, 0, 1, 0), m = agx_props_uma_3d(32, 16, 4, 8, 0, 0, 1, 0);
    CHECK_EQ(d.min_pool, 0xa20000); CHECK_EQ(d.ideal_pool, 0x3248000); CHECK_EQ(d.word2, 0x26c); CHECK_EQ(d.self_reserve, 0xf6);
    CHECK_EQ(m.ideal_pool, 0x3428000); CHECK_EQ(m.word2, 0x284); CHECK_EQ(m.self_reserve, 0xf8);
    CHECK_EQ(agx_props_f838(0, 1), 0); CHECK_EQ(agx_props_f838(1, 1), 2); CHECK_EQ(agx_props_f838(1, 2), 3);
}

TEST(corpus_counts)
{
    int n = load(rows, 300);
    if (n < 0) { agx_skip("data/props_corpus.tsv missing"); return; }
    CHECK_EQ(n, 271);
    int ta[4] = {0}, d3[4] = {0}, f2 = 0, f0 = 0, tajoint = 0, d3joint = 0;
    for (int i = 0; i < n; i++) {
        const struct row *r = &rows[i];
        for (int k = 0; k < 4; k++) {
            int t = 0, g = 0;
            for (unsigned inp = 0; inp < 2; inp++) {            /* t438 = 1 then 0 */
                struct agx_uma_words wt = agx_props_uma_ta(0, 1 - inp, 1), wu = agx_props_uma_ta(0, 1 - inp, 0);
                struct agx_uma_words wd = agx_props_uma_3d(r->tw, r->th, r->s, r->bpp, 0, 0, 1 - inp, 0);
                struct agx_uma_words we = agx_props_uma_3d(r->tw, r->th, r->s, r->bpp, 0, 0, 1 - inp, 1);
                t |= eqw(&wt, r->ta, k) | eqw(&wu, r->ta, k);
                g |= eqw(&wd, r->d3, k) | eqw(&we, r->d3, k);
            }
            ta[k] += t; d3[k] += g;
        }
        int tj = 0, gj = 0;
        for (unsigned inp = 0; inp < 2; inp++)
            for (unsigned cap = 0; cap < 2; cap++) {
                struct agx_uma_words w = agx_props_uma_ta(0, 1 - inp, (int)cap);
                tj |= eqw(&w, r->ta, 0) && eqw(&w, r->ta, 1) && eqw(&w, r->ta, 2) && eqw(&w, r->ta, 3);
            }
        for (unsigned inp = 0; inp < 2; inp++)
            for (unsigned f = 0; f < 2; f++) {
                struct agx_uma_words w = agx_props_uma_3d(r->tw, r->th, r->s, r->bpp, 0, 0, 1 - inp, f);
                gj |= eqw(&w, r->d3, 0) && eqw(&w, r->d3, 1) && eqw(&w, r->d3, 2) && eqw(&w, r->d3, 3);
            }
        tajoint += tj; d3joint += gj;
        f2 += r->f838 == agx_props_f838(1, 1);
        f0 += r->f838 == 0;
    }
    printf("props corpus (271 scenes): TA min/ideal/w2/self equal %d/%d/%d/%d; 3D min/ideal/w2/self equal %d/%d/%d/%d; f838 == 2: %d, == 0: %d; all four words by ONE input set: TA %d, 3D %d\n",
           ta[0], ta[1], ta[2], ta[3], d3[0], d3[1], d3[2], d3[3], f2, f0, tajoint, d3joint);
    CHECK(ta[0] >= 0 && d3[3] >= 0);
    CHECK_EQ(ta[0], TA_MIN_EQ); CHECK_EQ(ta[1], TA_IDEAL_EQ); CHECK_EQ(ta[2], TA_W2_EQ); CHECK_EQ(ta[3], TA_SELF_EQ);
    CHECK_EQ(tajoint, 269); CHECK_EQ(d3joint, 151);
    CHECK_EQ(d3[0], D3_MIN_EQ); CHECK_EQ(d3[1], D3_IDEAL_EQ); CHECK_EQ(d3[2], D3_W2_EQ); CHECK_EQ(d3[3], D3_SELF_EQ);
}

/* The same corpus with the inputs DERIVED from Apple's compile output of each scene (data/props_derived.tsv, made by props_derive.py): vertex / fragment stage
 * scratch (= max(field41 + (field14 - field41) * depth, field31) of the reply's common-info table) and t438 (= field42 + field38 * depth), fragment info field 0.
 * Per word one input set (no trying); the TA self word may be the capped (8 USC) or the uncapped (10 USC) variant: either counts. */
struct drow { char name[64]; int ok; unsigned vu, vt, fu, ft, f1; };
static struct drow drows[300];
static int load_derived(void)
{
    FILE *f = fopen("data/props_derived.tsv", "r");
    if (!f) f = fopen("tests/agxumd_host/data/props_derived.tsv", "r");
    if (!f) return -1;
    char line[256], st[8];
    int n = 0;
    while (fgets(line, sizeof line, f) && n < 300) {
        if (line[0] == '#') continue;
        struct drow *r = &drows[n];
        if (sscanf(line, "%63s %7s %u %u %u %u %u", r->name, st, &r->vu, &r->vt, &r->fu, &r->ft, &r->f1) == 7) { r->ok = !strcmp(st, "ok"); n++; }
    }
    fclose(f);
    return n;
}

/* Passes without a colour attachment clear / draw (depth / stencil clears: no helper program in the pass) are the ten r2_clrd*, r2_clrds*, r2_clrs* scenes. */
static int pass_has_helper(const char *name)
{
    return strncmp(name, "r2_clrd_", 8) && strncmp(name, "r2_clrds_", 9) && strncmp(name, "r2_clrs_", 8);
}

TEST(corpus_derived_inputs)
{
    int n = load(rows, 300), m = load_derived();
    if (n < 0 || m < 0) { agx_skip("corpus data missing"); return; }
    CHECK_EQ(n, 271); CHECK_EQ(m, 271);
    int ta[4] = {0}, d3[4] = {0}, taj = 0, d3j = 0;
    for (int i = 0; i < n; i++) {
        const struct row *r = &rows[i];
        const struct drow *d = &drows[i];
        CHECK(!strcmp(r->name, d->name));
        struct agx_stage_in vs[1] = { { d->vu, d->vt, 0 } };
        struct agx_stage_in fs[2] = { { d->fu, d->ft, d->f1 }, { 0, AGX_PROPS_HELPER_T438, 0 } };
        int nf = pass_has_helper(r->name) ? 2 : 1;
        struct agx_uma_words wc = agx_props_ta_merge(vs, d->ok, 1), wu = agx_props_ta_merge(vs, d->ok, 0);
        struct agx_uma_words wd = agx_props_3d_merge(r->tw, r->th, r->s, r->bpp, 0, fs, nf);
        for (int k = 0; k < 4; k++) {
            ta[k] += eqw(&wc, r->ta, k) | eqw(&wu, r->ta, k);
            d3[k] += eqw(&wd, r->d3, k);
        }
        int tj = (eqw(&wc, r->ta, 0) && eqw(&wc, r->ta, 1) && eqw(&wc, r->ta, 2) && eqw(&wc, r->ta, 3)) ||
                 (eqw(&wu, r->ta, 0) && eqw(&wu, r->ta, 1) && eqw(&wu, r->ta, 2) && eqw(&wu, r->ta, 3));
        int gj = eqw(&wd, r->d3, 0) && eqw(&wd, r->d3, 1) && eqw(&wd, r->d3, 2) && eqw(&wd, r->d3, 3);
        taj += tj; d3j += gj;
        if (getenv("PROPS_VERBOSE") && !(tj && gj))
            printf("  %s ok=%d v(%u,%u) f(%u,%u,%u) ta%d 3d%d: 3d %llx/%llx/%llx/%llx want %llx/%llx/%llx/%llx | ta %llx/%llx/%llx/%llx want %llx/%llx/%llx/%llx\n", r->name, d->ok, d->vu, d->vt, d->fu, d->ft, d->f1, tj, gj,
                   (unsigned long long)wd.min_pool, (unsigned long long)wd.ideal_pool, (unsigned long long)wd.word2, (unsigned long long)wd.self_reserve, r->d3[0], r->d3[1], r->d3[2], r->d3[3],
                   (unsigned long long)wc.min_pool, (unsigned long long)wc.ideal_pool, (unsigned long long)wc.word2, (unsigned long long)wc.self_reserve, r->ta[0], r->ta[1], r->ta[2], r->ta[3]);
    }
    printf("props corpus, derived inputs (271 scenes): TA min/ideal/w2/self equal %d/%d/%d/%d, all four %d; 3D min/ideal/w2/self equal %d/%d/%d/%d, all four %d\n",
           ta[0], ta[1], ta[2], ta[3], taj, d3[0], d3[1], d3[2], d3[3], d3j);
    CHECK_EQ(taj, 263); CHECK_EQ(d3j, 269);                      /* measured: regression gate (the misses are pass state, mesh and tile-function pipelines: PROGRAM-PROPS.md section 7) */
    CHECK_EQ(d3[0], 269); CHECK_EQ(d3[1], 270); CHECK_EQ(d3[2], 271); CHECK_EQ(d3[3], 271);
}
