// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the HEVC fp translator (win/gpu/agxumd/agxumd_avd_hevc.[ch]): DXVA_PicParams_HEVC + DXVA_Slice_HEVC_Short + the bitstream buffer (written by tools/avd/hevc_dxva.py the way a
 * D3D11 HEVC caller fills them from hevc_fp.Seq's parse) through avd_hevc_facts_from_dxva / pic_from_dxva / find_nal / parse_slice / build_fp, compared byte for byte with hevc_fp.build_pic's
 * fp head, work units and patch list, and (after avd_hevc_resolve with fake addresses) with hevc_fp.apply_patch's result. Data: `make hevcdata` (build/hevc, AGXUMD_HEVC_DIR overrides);
 * the test SKIPs when it is absent. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_avd_hevc.h"

static const char *hdir(void)
{
    const char *d = getenv("AGXUMD_HEVC_DIR");

    return d && *d ? d : "build/hevc";
}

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
    b = (uint8_t *)malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (b) { b[n] = 0; *len = (size_t)n; }
    return b;
}

static const uint8_t *blob(const uint8_t **p, const uint8_t *end, uint32_t *n)
{
    const uint8_t *b;

    if (end - *p < 4)
        return NULL;
    *n = (uint32_t)((*p)[0] | (*p)[1] << 8 | (*p)[2] << 16 | (uint32_t)(*p)[3] << 24);
    *p += 4;
    if ((size_t)(end - *p) < *n)
        return NULL;
    b = *p;
    *p += *n;
    return b;
}

/* the fake addresses of hevc_dxva.py */
static uint64_t t_va(void *user, unsigned buf, unsigned idx) { (void)user; return ((uint64_t)buf * 16 + idx + 1) * 0x100400100ull; }

typedef struct t_ctx {
    const uint8_t *map;                  /* 128 x (slot, irap) */
    avd_hevc_sizes sz;
    uint64_t slice_off[AVD_HEVC_MAX_SLICES];
} t_ctx;

static uint64_t t_add(void *user, unsigned add, unsigned idx)
{
    const t_ctx *c = (const t_ctx *)user;

    switch (add) {
    case AVD_HEVC_ADD_REF_CHROMA: return c->sz.ref_chroma_off;
    case AVD_HEVC_ADD_OUT_CHROMA: return c->sz.out_chroma_off;
    case AVD_HEVC_ADD_SLICE: return c->slice_off[idx];
    default: return 0;
    }
}

static int t_map(void *user, unsigned idx, avd_hevc_surf *o)
{
    const t_ctx *c = (const t_ctx *)user;

    if (idx >= 128 || c->map[2 * idx] == 0xff)
        return -1;
    o->slot = c->map[2 * idx];
    o->irap = c->map[2 * idx + 1];
    return 0;
}

typedef struct stream_result { int frames, bad; unsigned long patches; } stream_result;

/* compares the C fp with the Python one; returns the number of differing sections (and prints the first difference of each) */
static unsigned compare_fp(const char *name, int idx, const avd_hevc_fp *fp, const uint8_t *head, uint32_t nhead, const uint8_t *wu, uint32_t nwu, const char *tsv, uint32_t ntsv)
{
    unsigned bad = 0, k;
    const uint32_t n = fp->nslices;
    const char *p = tsv, *const tend = tsv + ntsv;

    if (nhead != AVD_HEVC_SLICE_BASE + n * AVD_HEVC_SLICE_STRIDE || memcmp(fp->head, head, nhead) != 0) {
        for (k = 0; k < nhead && k < sizeof fp->head; k += 4)
            if (memcmp(fp->head + k, head + k, 4) != 0) {
                fprintf(stderr, "%s f%03d: fp head differs at 0x%x: python %08x, C %08x\n", name, idx, k,
                        (unsigned)(head[k] | head[k + 1] << 8 | head[k + 2] << 16 | (unsigned)head[k + 3] << 24), avd_hevc_fp_r32(fp, k));
                break;
            }
        bad++;
    }
    if (nwu != n * AVD_HEVC_WORK_STRIDE || memcmp(fp->wu, wu, nwu) != 0) { fprintf(stderr, "%s f%03d: work units differ\n", name, idx); bad++; }
    for (k = 0; k < fp->npatches; k++) {
        const avd_hevc_patch *pt = &fp->patches[k];
        char nm[32], an[32], want[256], got[256];
        const char *e = p < tend ? memchr(p, '\n', (size_t)(tend - p)) : NULL;
        size_t l = e ? (size_t)(e - p) : 0;

        avd_hevc_patch_buf_name(pt, nm, sizeof nm);
        avd_hevc_patch_add_name(pt, an, sizeof an);
        snprintf(got, sizeof got, "0x%x\t%s\t%s\t0x%llx\t%u\t0x%x\t%u", pt->fp_off, nm, an, (unsigned long long)pt->mask, pt->shift, pt->bitfield, pt->size);
        if (!e || l >= sizeof want) { fprintf(stderr, "%s f%03d: C has more patches (%u) than python\n", name, idx, fp->npatches); bad++; return bad; }
        memcpy(want, p, l); want[l] = 0;
        if (strcmp(want, got) != 0) { fprintf(stderr, "%s f%03d: patch %u: python '%s', C '%s'\n", name, idx, k, want, got); bad++; return bad; }
        p = e + 1;
    }
    if (p < tend) { fprintf(stderr, "%s f%03d: python has more patches than C (%u)\n", name, idx, fp->npatches); bad++; }
    return bad;
}

static int run_stream(const char *name, stream_result *r)
{
    char path[512];
    size_t nf = 0;
    uint8_t *fr;
    const uint8_t *q, *end;
    uint32_t n, i;
    static avd_hevc_fp fp, rfp;
    static avd_hevc_slice sl[AVD_HEVC_MAX_SLICES];
    static t_ctx ctx;

    snprintf(path, sizeof path, "%s/%s.frames", hdir(), name);
    fr = slurp(path, &nf);
    if (!fr)
        return -1;
    if (nf < 8 || memcmp(fr, "HEVD", 4) != 0) { free(fr); return -1; }
    n = (uint32_t)(fr[4] | fr[5] << 8 | fr[6] << 16 | (uint32_t)fr[7] << 24);
    q = fr + 8; end = fr + nf;
    for (i = 0; i < n; i++) {
        uint32_t len[11], k;
        const uint8_t *b[11];
        agx_dxva_pp_hevc pp;
        avd_hevc_facts facts;
        avd_hevc_pic pic;
        const char *why = "?";
        unsigned ns, bad = 0;

        for (k = 0; k < 11; k++)
            if (!(b[k] = blob(&q, end, &len[k]))) { fprintf(stderr, "%s: bad container at frame %u\n", name, i); r->bad++; free(fr); return r->frames; }
        if (len[0] != sizeof pp || len[1] % sizeof(agx_dxva_slice_hevc_short) || len[7] != 256 || len[8] != 60) { fprintf(stderr, "%s f%03u: bad blob sizes\n", name, i); r->bad++; break; }
        memcpy(&pp, b[0], sizeof pp);
        ns = len[1] / (uint32_t)sizeof(agx_dxva_slice_hevc_short);
        ctx.map = b[7];
        if (avd_hevc_facts_from_dxva(&pp, &facts, &why) != 0 || avd_hevc_pic_from_dxva(&pp, t_map, &ctx, &pic, &why) != 0) { fprintf(stderr, "%s f%03u: refused: %s\n", name, i, why); r->bad++; break; }
        {   /* sizes */
            uint32_t want[15];
            const avd_hevc_sizes *z = &ctx.sz;

            avd_hevc_sizes_of(&facts, &ctx.sz);
            memcpy(want, b[8], sizeof want);
            if (want[0] != z->w124 || want[1] != z->w128 || want[2] != z->w12c || want[3] != z->w13c || want[4] != z->w144 || want[5] != z->mv || want[6] != z->hdr_luma ||
                want[7] != z->hdr_chroma || want[8] != z->ref_stride || want[9] != z->ref_chroma_off || want[10] != z->ref_total || want[11] != z->out_stride_y ||
                want[12] != z->out_stride_c || want[13] != z->out_chroma_off || want[14] != z->out_total) { fprintf(stderr, "%s f%03u: buffer sizes differ\n", name, i); bad++; }
        }
        {
            const avd_hevc_slice *prev = NULL;

            if (ns > AVD_HEVC_MAX_SLICES) { fprintf(stderr, "%s f%03u: %u slices\n", name, i, ns); bad++; }
            for (k = 0; k < ns && !bad; k++) {
                agx_dxva_slice_hevc_short s;
                size_t noff, nlen;

                memcpy(&s, b[1] + k * sizeof s, sizeof s);
                if (avd_hevc_find_nal(b[2], len[2], &s, &noff, &nlen, &why) != 0 ||
                    avd_hevc_parse_slice(&facts, &pic, b[2] + noff, nlen, prev, &sl[k], &why) != 0) {
                    fprintf(stderr, "%s f%03u slice %u: refused: %s\n", name, i, k, why); bad++; break;
                }
                if (!sl[k].dependent) prev = &sl[k];
                ctx.slice_off[k] = noff + sl[k].data_start;
            }
        }
        if (!bad && avd_hevc_build_fp(&facts, sl, ns, &pic, &fp, &why) != 0) { fprintf(stderr, "%s f%03u: build refused: %s\n", name, i, why); bad++; }
        if (!bad) {
            avd_hevc_va_ops ops;

            bad += compare_fp(name, (int)i, &fp, b[3], len[3], b[4], len[4], (const char *)b[9], len[9]);
            r->patches += fp.npatches;
            rfp = fp;
            ops.user = &ctx; ops.buf_va = t_va; ops.addend = t_add;
            avd_hevc_resolve(&rfp, &ops);
            if (len[5] != len[3] || len[6] != len[4] || memcmp(rfp.head, b[5], len[5]) != 0 || memcmp(rfp.wu, b[6], len[6]) != 0) {
                fprintf(stderr, "%s f%03u: the resolved fp differs from hevc_fp.apply_patch's\n", name, i); bad++;
            }
        }
        r->bad += bad != 0;
        r->frames++;
        if (bad)
            break;
    }
    free(fr);
    return r->frames;
}

static const char *const g_streams[] = {"hevc-i3", "hevc-p8", "hevc-b10", "hevc-slices", "hevc-ctb32", "hevc-ctb16-odd", "hevc-wpp", "hevc-wp",
                                        "hevc-fade", "hevc-b4", "hevc-opengop", "hevc-amp", "hevc-nodbf"};

TEST(hevc_fp_and_patches_equal_hevc_fp_for_every_picture)
{
    int total = 0, bad = 0, nst = 0;
    unsigned long patches = 0;
    unsigned i;

    for (i = 0; i < sizeof g_streams / sizeof g_streams[0]; i++) {
        stream_result r = {0, 0, 0};
        const int n = run_stream(g_streams[i], &r);

        if (n < 0) {
            if (i == 0) { agx_skip("no build/hevc data (make hevcdata: ./scratch/avd-venv python with PyAV + tools/avd/hevc_dxva.py + data/hevc/*.hevc)"); return; }
            fprintf(stderr, "stream %s: no data\n", g_streams[i]);
            bad++;
            continue;
        }
        total += n;
        bad += r.bad;
        patches += r.patches;
        nst++;
    }
    printf("  hevc oracle: %d streams, %d pictures, %lu patch rows compared, %d mismatching pictures\n", nst, total, patches, bad);
    CHECK_EQ(bad, 0);
    CHECK_EQ(nst, (int)(sizeof g_streams / sizeof g_streams[0]));
    CHECK(total >= 100);
}

/* mutation check: a flipped bit in any compared section is caught by the same comparison */
TEST(hevc_oracle_catches_a_flipped_bit)
{
    char path[512];
    size_t nf = 0;
    uint8_t *fr;
    const uint8_t *q, *end, *b[11];
    uint32_t len[11], k, ns;
    agx_dxva_pp_hevc pp;
    avd_hevc_facts facts;
    avd_hevc_pic pic;
    static avd_hevc_fp fp;
    static avd_hevc_slice sl[AVD_HEVC_MAX_SLICES];
    static t_ctx ctx;
    const avd_hevc_slice *prev = NULL;
    const char *why = "?";

    snprintf(path, sizeof path, "%s/hevc-b10.frames", hdir());
    fr = slurp(path, &nf);
    if (!fr) { agx_skip("no build/hevc data"); return; }
    q = fr + 8; end = fr + nf;
    for (k = 0; k < 11; k++) b[k] = blob(&q, end, &len[k]);       /* the first picture: an IDR */
    memcpy(&pp, b[0], sizeof pp);
    ns = len[1] / (uint32_t)sizeof(agx_dxva_slice_hevc_short);
    ctx.map = b[7];
    CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &facts, &why), 0);
    CHECK_EQ(avd_hevc_pic_from_dxva(&pp, t_map, &ctx, &pic, &why), 0);
    for (k = 0; k < ns; k++) {
        agx_dxva_slice_hevc_short s;
        size_t noff, nlen;

        memcpy(&s, b[1] + k * sizeof s, sizeof s);
        CHECK_EQ(avd_hevc_find_nal(b[2], len[2], &s, &noff, &nlen, &why), 0);
        CHECK_EQ(avd_hevc_parse_slice(&facts, &pic, b[2] + noff, nlen, prev, &sl[k], &why), 0);
        if (!sl[k].dependent) prev = &sl[k];
    }
    CHECK_EQ(avd_hevc_build_fp(&facts, sl, ns, &pic, &fp, &why), 0);
    CHECK_EQ(compare_fp("mut", 0, &fp, b[3], len[3], b[4], len[4], (const char *)b[9], len[9]), 0);
    fp.head[0x58] ^= 0x10;                                           /* a head word */
    CHECK(compare_fp("mut", 0, &fp, b[3], len[3], b[4], len[4], (const char *)b[9], len[9]) != 0);
    fp.head[0x58] ^= 0x10;
    fp.wu[0x1c] ^= 1;                                                /* a work-unit word */
    CHECK(compare_fp("mut", 0, &fp, b[3], len[3], b[4], len[4], (const char *)b[9], len[9]) != 0);
    fp.wu[0x1c] ^= 1;
    fp.patches[3].mask ^= 1;                                         /* a patch row */
    CHECK(compare_fp("mut", 0, &fp, b[3], len[3], b[4], len[4], (const char *)b[9], len[9]) != 0);
    fp.patches[3].mask ^= 1;
    CHECK_EQ(compare_fp("mut", 0, &fp, b[3], len[3], b[4], len[4], (const char *)b[9], len[9]), 0);   /* reverted: equal again */
    free(fr);
}

/* ---- refusals ---- */
static void base_pp(agx_dxva_pp_hevc *pp)
{
    memset(pp, 0, sizeof *pp);
    pp->PicWidthInMinCbsY = 40; pp->PicHeightInMinCbsY = 30;       /* 320 x 240 with 8x8 min CBs */
    pp->format = 1 << AGX_HEVC_F_CHROMA | 0 << AGX_HEVC_F_LOG2_POC_LSB;
    pp->CurrPic = 0;
    pp->log2_min_luma_coding_block_size_minus3 = 0; pp->log2_diff_max_min_luma_coding_block_size = 3;   /* CTB 64 */
    pp->log2_min_transform_block_size_minus2 = 0; pp->log2_diff_max_min_transform_block_size = 3;
    memset(pp->RefPicList, 0xff, sizeof pp->RefPicList);
    memset(pp->RefPicSetStCurrBefore, 0xff, 8); memset(pp->RefPicSetStCurrAfter, 0xff, 8); memset(pp->RefPicSetLtCurr, 0xff, 8);
}

static int any_map(void *user, unsigned idx, avd_hevc_surf *o)
{
    (void)user;
    o->slot = idx; o->irap = 0;
    return idx < 16 ? 0 : -1;
}

TEST(hevc_refuses_what_hevc_fp_refuses)
{
    agx_dxva_pp_hevc pp;
    avd_hevc_facts f;
    const char *why;

    base_pp(&pp);
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), 0);
    CHECK_EQ(f.width, 320); CHECK_EQ(f.height, 240); CHECK_EQ(f.wc, 5); CHECK_EQ(f.hc, 4);
    base_pp(&pp); pp.setting |= 1u << AGX_HEVC_S_TILES;
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "tiles"));
    base_pp(&pp); pp.coding |= 1u << AGX_HEVC_C_SCALING;
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "scaling"));
    base_pp(&pp); pp.format = 2 << AGX_HEVC_F_CHROMA;
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "4:2:0"));
    base_pp(&pp); pp.format |= 2u << AGX_HEVC_F_BD_LUMA;
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "8-bit"));
    base_pp(&pp); pp.format |= 1u << AGX_HEVC_F_SEPARATE;
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "colour"));
    base_pp(&pp); pp.log2_diff_max_min_luma_coding_block_size = 4;   /* CTB 128 */
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "CTB"));
    base_pp(&pp); pp.log2_diff_max_min_luma_coding_block_size = 0;   /* CTB 8 */
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "CTB"));
    base_pp(&pp); pp.PicWidthInMinCbsY = 1;
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "size"));
    base_pp(&pp); pp.PicWidthInMinCbsY = 2000;
    why = NULL; CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), -1); CHECK(why && strstr(why, "size"));
}

static const uint8_t g_zero_fp[sizeof(avd_hevc_fp)];

/* a minimal P slice: a bit writer for the header */
typedef struct bw { uint8_t b[64]; unsigned n; } bw;
static void put(bw *w, unsigned nbits, uint32_t v) { while (nbits--) { if (w->n % 8 == 0) w->b[w->n / 8] = 0; w->b[w->n / 8] |= (uint8_t)(((v >> nbits) & 1u) << (7 - w->n % 8)); w->n++; } }
static void put_ue(bw *w, uint32_t v) { unsigned z = 0; while (((v + 1) >> (z + 1)) != 0) z++; put(w, z, 0); put(w, z + 1, v + 1); }

TEST(hevc_lists_use_long_term_and_cycle_like_8_3_4)
{
    static avd_hevc_fp fp;
    static avd_hevc_slice s;
    agx_dxva_pp_hevc pp;
    avd_hevc_facts f;
    avd_hevc_pic pic;
    bw w;
    uint8_t nal[80];
    const char *why = "?";
    unsigned k;
    static const uint8_t l0[5] = {0, 1, 2, 0, 1}, l1[5] = {1, 0, 2, 1, 0};

    base_pp(&pp);
    pp.coding |= 1u << AGX_HEVC_C_LONG_TERM;
    pp.num_short_term_ref_pic_sets = 1;
    pp.setting |= 1u << AGX_HEVC_S_LF_SLICES;
    pp.CurrPicOrderCntVal = 10;
    pp.RefPicList[0] = 3; pp.PicOrderCntValList[0] = 8;                       /* StCurrBefore */
    pp.RefPicList[1] = 4; pp.PicOrderCntValList[1] = 12;                      /* StCurrAfter */
    pp.RefPicList[2] = 5 | 0x80; pp.PicOrderCntValList[2] = 2;                /* LtCurr */
    pp.RefPicSetStCurrBefore[0] = 0; pp.RefPicSetStCurrAfter[0] = 1; pp.RefPicSetLtCurr[0] = 2;
    CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), 0);
    CHECK_EQ(avd_hevc_pic_from_dxva(&pp, any_map, NULL, &pic, &why), 0);
    CHECK_EQ(pic.n_before, 1); CHECK_EQ(pic.n_after, 1); CHECK_EQ(pic.n_lt, 1);
    memset(&w, 0, sizeof w);
    put(&w, 1, 1); put_ue(&w, 0);                 /* first_slice_segment_in_pic_flag, pps id */
    put_ue(&w, 0);                                /* slice_type B */
    put(&w, 4, 10); put(&w, 1, 1);                /* poc lsb, short_term_ref_pic_set_sps_flag (one set: no index bits) */
    put_ue(&w, 0);                                /* num_long_term_pics */
    put(&w, 1, 1); put_ue(&w, 4); put_ue(&w, 4);  /* override: 5 + 5 entries */
    put(&w, 1, 0);                                /* mvd_l1_zero_flag */
    put_ue(&w, 0);                                /* five_minus_max_num_merge_cand */
    put_ue(&w, 0);                                /* slice_qp_delta se(0) */
    put(&w, 1, 0);                                /* slice_loop_filter_across_slices_enabled_flag */
    put(&w, 1, 1);                                /* alignment */
    while (w.n % 8) put(&w, 1, 0);
    nal[0] = 0x02; nal[1] = 0x01;                 /* TRAIL_R, tid 0 */
    memcpy(nal + 2, w.b, w.n / 8);
    nal[2 + w.n / 8] = 0xaa; nal[3 + w.n / 8] = 0x80;
    CHECK_EQ(avd_hevc_parse_slice(&f, &pic, nal, 4 + w.n / 8, NULL, &s, &why), 0);
    CHECK_EQ(s.data_start, 2 + w.n / 8);
    CHECK_EQ(s.data_size, 2);
    CHECK_EQ(s.nlist[0], 5); CHECK_EQ(s.nlist[1], 5);
    for (k = 0; k < 5; k++) { CHECK_EQ(s.list[0][k], l0[k]); CHECK_EQ(s.list[1][k], l1[k]); }
    CHECK_EQ(avd_hevc_build_fp(&f, &s, 1, &pic, &fp, &why), 0);
    /* three distinct references, positions in list order; the long-term one carries bit 17 of its POC word */
    CHECK_EQ(avd_hevc_fp_r32(&fp, 0x160) & 0x20000, 0);
    CHECK_EQ(avd_hevc_fp_r32(&fp, 0x168) & 0x20000, 0x20000);
    CHECK_EQ(avd_hevc_fp_r32(&fp, 0x168) >> 28, 2);
    CHECK_EQ(avd_hevc_fp_r32(&fp, 0x168) & 0x1ffff, 8);                       /* 10 - 2 */
    /* no current references: a P/B slice is refused */
    pic.n_before = pic.n_after = pic.n_lt = 0;
    CHECK_EQ(avd_hevc_parse_slice(&f, &pic, nal, 4 + w.n / 8, NULL, &s, &why), -1);
}

TEST(hevc_build_refusals_leave_no_partial_output)
{
    static avd_hevc_fp fp;
    static avd_hevc_slice sl[AVD_HEVC_MAX_SLICES + 1];
    agx_dxva_pp_hevc pp;
    avd_hevc_facts f;
    avd_hevc_pic pic;
    const char *why = "?";
    unsigned i;

    base_pp(&pp);
    pp.setting |= 1u << AGX_HEVC_S_WP;
    pp.CurrPicOrderCntVal = 20;
    for (i = 0; i < 9; i++) { pp.RefPicList[i] = (uint8_t)(i + 1); pp.PicOrderCntValList[i] = (int32_t)i; }
    for (i = 0; i < 8; i++) pp.RefPicSetStCurrBefore[i] = (uint8_t)i;
    CHECK_EQ(avd_hevc_facts_from_dxva(&pp, &f, &why), 0);
    CHECK_EQ(avd_hevc_pic_from_dxva(&pp, any_map, NULL, &pic, &why), 0);
    memset(sl, 0, sizeof sl);
    sl[0].slice_type = 1; sl[0].num_ref[0] = 1; sl[0].nlist[0] = 1; sl[0].list[0][0] = 0; sl[0].data_size = 10;
    CHECK_EQ(avd_hevc_build_fp(&f, sl, 1, &pic, &fp, &why), 0);       /* a small P slice builds */
    CHECK(fp.npatches > 0);
    /* 65 slice segments */
    for (i = 1; i <= AVD_HEVC_MAX_SLICES; i++) sl[i] = sl[0];
    memset(&fp, 0x5a, sizeof fp);
    CHECK_EQ(avd_hevc_build_fp(&f, sl, AVD_HEVC_MAX_SLICES + 1, &pic, &fp, &why), -1);
    CHECK(why && strstr(why, "slice count"));
    CHECK_MEM(&fp, g_zero_fp, sizeof fp);
    /* 9 distinct references */
    sl[0].num_ref[0] = 9; sl[0].nlist[0] = 9;
    for (i = 0; i < 9; i++) sl[0].list[0][i] = (uint8_t)i;
    CHECK_EQ(avd_hevc_build_fp(&f, sl, 1, &pic, &fp, &why), -1);
    CHECK(why && strstr(why, "8 distinct"));
    CHECK_MEM(&fp, g_zero_fp, sizeof fp);
    /* weight entries: 15 references with luma + chroma weights = 45 > 24, found after the first words were written */
    sl[0].num_ref[0] = 15; sl[0].nlist[0] = 15;
    for (i = 0; i < 15; i++) { sl[0].list[0][i] = (uint8_t)(i % 3); sl[0].wt[0][i].lflag = sl[0].wt[0][i].cflag = 1; }
    memset(&fp, 0x5a, sizeof fp);
    CHECK_EQ(avd_hevc_build_fp(&f, sl, 1, &pic, &fp, &why), -1);
    CHECK(why && strstr(why, "24 weight"));
    CHECK_MEM(&fp, g_zero_fp, sizeof fp);
    /* a reference in the slot of the current picture */
    pp.RefPicList[0] = 0;                                              /* any_map: slot = index = CurrPic's */
    CHECK_EQ(avd_hevc_pic_from_dxva(&pp, any_map, NULL, &pic, &why), -1);
    CHECK(why && strstr(why, "slot"));
    /* a slice outside the buffer / without a start code */
    {
        agx_dxva_slice_hevc_short s = {0, 10, 0};
        uint8_t bs[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
        size_t o, l;

        CHECK_EQ(avd_hevc_find_nal(bs, sizeof bs, &s, &o, &l, &why), -1);
        s.SliceBytesInBuffer = 100;
        CHECK_EQ(avd_hevc_find_nal(bs, sizeof bs, &s, &o, &l, &why), -1);
        bs[0] = 0; bs[1] = 0; bs[2] = 1; s.SliceBytesInBuffer = 16;
        CHECK_EQ(avd_hevc_find_nal(bs, sizeof bs, &s, &o, &l, &why), 0);
        CHECK_EQ(o, 3); CHECK_EQ(l, 13);
    }
}
