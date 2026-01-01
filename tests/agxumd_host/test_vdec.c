// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the B2 H.264 decode path (AVD-WDDM.md B2): DXVA buffers (recorded by tools/avd/dxva_pack.py the way Chromium fills them) through
 * agx_vdec_h264_frame -> the fp and the patch list, compared byte for byte with h264_fp.py (the generator of the A4-002 jobs; dxva_pack.py checks
 * its fps against those hardware-proven fp.bin files first). Data: `make vdecdata` (build/vdec, AGXUMD_VDEC_DIR overrides). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_vdec.h"
#include "agxumd_avd_job.h"

static const char *vdir(void)
{
    const char *d = getenv("AGXUMD_VDEC_DIR");

    return d && *d ? d : "build/vdec";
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

static int kv(const char *txt, const char *key, unsigned *v1, unsigned *v2)
{
    char pat[32];
    const char *p;

    snprintf(pat, sizeof pat, "%s ", key);
    for (p = txt; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (strncmp(p, pat, strlen(pat)) == 0)
            return sscanf(p + strlen(pat), "%u %u", v1, v2 ? v2 : v1);
    return 0;
}

typedef struct vstream {
    agx_vdec_heap heap;
    uint32_t W, H, nsurf, slots;
    uint32_t res[40], sub[40];
} vstream;

typedef struct vframe {
    uint8_t *pp, *qm, *sl, *bs, *fp, *tsv, *txt;
    size_t npp, nqm, nsl, nbs, nfp, ntsv, ntxt;
    agx_vdec_frame_in in;
    unsigned out, slot;
} vframe;

static void vframe_free(vframe *f)
{
    free(f->pp); free(f->qm); free(f->sl); free(f->bs); free(f->fp); free(f->tsv); free(f->txt);
    memset(f, 0, sizeof *f);
}

static int vframe_load(const char *sdir, unsigned i, vstream *s, vframe *f)
{
    char p[512];
    unsigned d1 = 0, d2 = 0;

    memset(f, 0, sizeof *f);
#define LD(field, name) snprintf(p, sizeof p, "%s/f%03u/" name, sdir, i); f->field = slurp(p, &f->n##field); if (!f->field) return -1;
    LD(pp, "pp.bin") LD(qm, "qm.bin") LD(sl, "sl.bin") LD(bs, "bs.bin") LD(fp, "fp.bin") LD(tsv, "patches.tsv") LD(txt, "frame.txt")
#undef LD
    kv((char *)f->txt, "out", &f->out, NULL);
    kv((char *)f->txt, "slot", &f->slot, NULL);
    kv((char *)f->txt, "nsurf", &s->nsurf, NULL);
    kv((char *)f->txt, "slots", &s->slots, NULL);
    kv((char *)f->txt, "dim", &d1, &d2);
    s->W = d1; s->H = d2;
    f->in.pp = (const agx_dxva_pp_h264 *)f->pp;
    f->in.qm = (const agx_dxva_qm_h264 *)f->qm;
    f->in.sl = (const agx_dxva_slice_h264_short *)f->sl;
    f->in.nsl = (uint32_t)(f->nsl / sizeof(agx_dxva_slice_h264_short));
    f->in.bs = f->bs;
    f->in.bs_len = f->nbs;
    f->in.bs_va = 0x5a00000000ull + 0x100000ull * i;
    f->in.nref_tex = s->nsurf;
    f->in.ref_res_id = s->res;
    f->in.ref_subres = s->sub;
    f->in.out_res_id = s->res[f->out];
    f->in.out_subres = 0;
    f->in.out_pitch = agx_vdec_nv12_pitch(s->W);
    f->in.out_chroma_off = agx_vdec_nv12_uv_offset(f->in.out_pitch, s->H);
    f->in.out_len = agx_vdec_nv12_bytes(f->in.out_pitch, s->H);
    f->in.out_va = 0x7100000000ull + 0x1000000ull * f->out;
    f->in.out_width = s->W;
    f->in.out_height = s->H;
    return 0;
}

static int nframes(const char *sdir)
{
    char p[512];
    size_t n;
    uint8_t *t;
    int k = 0;

    snprintf(p, sizeof p, "%s/frames.txt", sdir);
    t = slurp(p, &n);
    if (!t)
        return -1;
    k = atoi((char *)t);
    free(t);
    return k;
}

static int stream_init(vstream *s, const char *sdir, uint32_t max_dpb_extra)
{
    vframe f;
    const char *why = NULL;
    unsigned i;

    memset(s, 0, sizeof *s);
    if (vframe_load(sdir, 0, s, &f) != 0)
        return -1;
    vframe_free(&f);
    for (i = 0; i < 40; i++) { s->res[i] = 1000 + i * 7; s->sub[i] = 0; }
    if (agx_vdec_layout_of(s->W, s->H, s->slots - 1 + max_dpb_extra, &s->heap.l, &why) != 0) {
        fprintf(stderr, "layout: %s\n", why);
        return -1;
    }
    return 0;
}

/* one stream: every frame's fp sections and patch rows equal h264_fp's; returns the number of frames compared (or -1) */
static int oracle_stream(const char *name, uint32_t max_dpb_extra, int *bad)
{
    char sdir[400];
    vstream *s = (vstream *)calloc(1, sizeof *s);
    agx_vdec_frame *fr = (agx_vdec_frame *)malloc(sizeof *fr);
    int n, i, done = 0;

    snprintf(sdir, sizeof sdir, "%s/%s", vdir(), name);
    n = nframes(sdir);
    if (n <= 0 || stream_init(s, sdir, max_dpb_extra) != 0) {
        free(s); free(fr);
        return -1;
    }
    for (i = 0; i < n; i++) {
        vframe f;
        const char *why = NULL;
        uint32_t k, head;
        char *line;

        if (vframe_load(sdir, (unsigned)i, s, &f) != 0) { *bad += 1; break; }
        if (agx_vdec_h264_frame_nopatch(&s->heap, &f.in, fr, &why) != 0) {
            fprintf(stderr, "%s f%03d: refused: %s\n", name, i, why);
            *bad += 1; vframe_free(&f); break;
        }
        head = AVD_FP_SLICE_BASE + fr->fp.nslices * AVD_FP_SLICE_STRIDE;
        if (f.nfp != head + fr->fp.nslices * AVD_FP_WORK_STRIDE || memcmp(f.fp, fr->fp.head, head) != 0 || memcmp(f.fp + head, fr->fp.wu, fr->fp.nslices * AVD_FP_WORK_STRIDE) != 0) {
            for (k = 0; k < head && k < f.nfp; k++)
                if (f.fp[k] != fr->fp.head[k]) { fprintf(stderr, "%s f%03d: fp differs first at 0x%x (py %02x c %02x)\n", name, i, k, f.fp[k], fr->fp.head[k]); break; }
            if (k == head)
                fprintf(stderr, "%s f%03d: work units differ\n", name, i);
            *bad += 1;
        }
        if (fr->pic.cur_slot != f.slot) { fprintf(stderr, "%s f%03d: slot %u, h264_fp %u\n", name, i, fr->pic.cur_slot, f.slot); *bad += 1; }
        line = (char *)f.tsv;
        for (k = 0; k < fr->fp.npatches; k++) {
            const avd_patch *p = &fr->fp.patches[k];
            char nm[32], want[160], got[160], *nl;

            avd_patch_buf_name(p, nm, sizeof nm);
            snprintf(got, sizeof got, "0x%x\t%s\t0x%llx\t0x%llx\t%u\t0x%x\t%u", p->fp_off, nm, (unsigned long long)agx_vdec_addend(&s->heap, &f.in, fr, p->add, p->add_idx),
                     (unsigned long long)p->mask, p->shift, p->bitfield, p->size);
            if (!line || !*line) { fprintf(stderr, "%s f%03d: C has %u patches, h264_fp fewer\n", name, i, fr->fp.npatches); *bad += 1; break; }
            nl = strchr(line, '\n');
            snprintf(want, sizeof want, "%.*s", (int)(nl ? nl - line : (long)strlen(line)), line);
            if (strcmp(want, got) != 0) { fprintf(stderr, "%s f%03d: patch %u: h264_fp '%s', C '%s'\n", name, i, k, want, got); *bad += 1; break; }
            line = nl ? nl + 1 : NULL;
        }
        if (k == fr->fp.npatches && line && *line) { fprintf(stderr, "%s f%03d: h264_fp has more patches than C (%u)\n", name, i, fr->fp.npatches); *bad += 1; }
        vframe_free(&f);
        done++;
    }
    free(s); free(fr);
    return done;
}

static const char *const g_streams[] = {"caba2", "caba3", "caba1d", "caba1", "caba2e", "caba3c", "mods", "cavlc", "slices"};

TEST(vdec_fp_and_patches_equal_h264_fp_for_every_frame)
{
    int total = 0, bad = 0, nst = 0;
    unsigned i;

    for (i = 0; i < sizeof g_streams / sizeof g_streams[0]; i++) {
        const int n = oracle_stream(g_streams[i], 0, &bad);

        if (n < 0) {
            if (i == 0) { agx_skip("no build/vdec data (make vdecdata: python3 + tests/agxumd_host/data/avd)"); return; }
            fprintf(stderr, "stream %s: no data\n", g_streams[i]);
            bad++;
            continue;
        }
        total += n;
        nst++;
    }
    printf("  vdec oracle: %d streams, %d frames, %d mismatches\n", nst, total, bad);
    CHECK_EQ(bad, 0);
    CHECK(total >= 700);
}

TEST(vdec_a_larger_heap_gives_the_same_fps)
{
    int bad = 0;
    const int n = oracle_stream("caba3", 16 - 5, &bad);   /* MaxDecodePictureBufferCount 16 instead of 5: the lowest free slot is the same */

    if (n < 0) { agx_skip("no build/vdec data"); return; }
    CHECK_EQ(bad, 0);
    CHECK_EQ(n, 33);
}

/* the VA path: every patched field equals apply_patch(unpatched) with the heap / output / bitstream VAs; FIFO fields stay 0; strides = the texture pitch */
TEST(vdec_resolved_fields_and_job_blob)
{
    char sdir[400];
    vstream *s1 = (vstream *)calloc(1, sizeof *s1), *s2 = (vstream *)calloc(1, sizeof *s2);
    agx_vdec_frame *a = (agx_vdec_frame *)malloc(sizeof *a), *b = (agx_vdec_frame *)malloc(sizeof *b);
    static uint8_t job[AGXUMD_AVD_JOB_PRIV_MAX];
    int n, i, bad = 0;

    snprintf(sdir, sizeof sdir, "%s/caba3", vdir());
    n = nframes(sdir);
    if (n <= 0 || stream_init(s1, sdir, 0) != 0 || stream_init(s2, sdir, 0) != 0) { agx_skip("no build/vdec data"); free(s1); free(s2); free(a); free(b); return; }
    s2->heap.va = 0x6300000000ull;
    for (i = 0; i < n; i++) {
        vframe f;
        const char *why = NULL;
        uint32_t k, len = 0;
        const struct agx_avd_job *jh = (const struct agx_avd_job *)job;
        const struct agx_avd_h264 *jb = (const struct agx_avd_h264 *)(job + sizeof *jh);
        const struct agx_avd_range *jr = (const struct agx_avd_range *)(job + sizeof *jh + sizeof *jb);

        CHECK_EQ(vframe_load(sdir, (unsigned)i, s1, &f), 0);
        f.in.out_pitch = 256;                 /* a texture pitch other than getSWRStride's 192 */
        f.in.out_chroma_off = agx_vdec_nv12_uv_offset(256, s1->H);
        CHECK_EQ(agx_vdec_h264_frame_nopatch(&s1->heap, &f.in, a, &why), 0);
        CHECK_EQ(agx_vdec_h264_frame(&s2->heap, &f.in, b, &why), 0);
        for (k = 0; k < a->fp.npatches; k++) {
            const avd_patch *p = &a->fp.patches[k];
            const uint64_t va = agx_vdec_buf_va(&s2->heap, &f.in, p->buf, p->idx);
            const uint32_t want = p->buf == AVD_BUF_VP_FIFO ? 0 :
                                  avd_apply_patch(p->size == 2 ? avd_fp_r16(&a->fp, p->fp_off) : avd_fp_r32(&a->fp, p->fp_off), va, agx_vdec_addend(&s2->heap, &f.in, a, p->add, p->add_idx),
                                                  p->mask, p->shift, p->bitfield, p->size);
            const uint32_t got = p->size == 2 ? avd_fp_r16(&b->fp, p->fp_off) : avd_fp_r32(&b->fp, p->fp_off);

            if (want != got) { bad++; fprintf(stderr, "f%03d patch %u at 0x%x: want 0x%x got 0x%x\n", i, k, p->fp_off, want, got); break; }
        }
        CHECK_EQ(avd_fp_r32(&b->fp, 0x258), (uint32_t)f.in.out_va & ~0x3fu);   /* DVA bits [6..31] in place (bitfield 0xffffffc0) */
        CHECK_EQ(avd_fp_r32(&b->fp, 0x25c), (uint32_t)(f.in.out_va + f.in.out_chroma_off) & ~0x3fu);
        CHECK_EQ(avd_fp_r32(&b->fp, 0x3e8), (uint32_t)(f.in.out_va >> 32));
        CHECK_EQ(avd_fp_r32(&b->fp, 0x260), 256u);
        CHECK_EQ(avd_fp_r32(&b->fp, 0x264), 256u);
        CHECK_EQ(avd_fp_r32(&b->fp, 0x5c), 0u);
        CHECK_EQ(avd_fp_r32(&b->fp, AVD_FP_SLICE_BASE + 0x3a4), (uint32_t)(f.in.bs_va + b->slice_off[0]));
        CHECK_EQ(agx_vdec_h264_job(b, &f.in, i == 0 ? 1u : 0u, 0, (uint64_t)i + 77, job, sizeof job, &len, &why), 0);
        /* AVD.md "B1 node-1 submit format", field by field */
        CHECK_EQ(jh->magic, AGX_AVD_JOB_MAGIC);
        CHECK_EQ(jh->version, 1u);
        CHECK_EQ(jh->size, len);
        CHECK_EQ(jh->codec, AGX_AVD_CODEC_H264);
        CHECK_EQ(jb->head_bytes, 0x918u);
        CHECK_EQ(jb->n_slices, b->fp.nslices);
        CHECK_EQ(jb->n_wu, b->fp.nslices);
        CHECK_EQ(jb->n_slices, avd_fp_r16(&b->fp, 0x1a));
        CHECK_EQ(jb->n_wu, avd_fp_r16(&b->fp, 0x1c));
        CHECK_EQ(avd_fp_r16(&b->fp, 0x1e), 0u);
        CHECK_EQ(avd_fp_r32(&b->fp, 0x24), 0u);
        CHECK_EQ(avd_fp_r32(&b->fp, 0x20), 0xd2a08u);
        CHECK_EQ(b->fp.head[0x450], 0u);
        CHECK_EQ(jb->bs_va, f.in.bs_va);
        CHECK_EQ(jb->bs_bytes, f.in.bs_len);
        CHECK_EQ(jb->cookie, (uint64_t)i + 77);
        CHECK_EQ(jb->n_ranges, 1u);
        CHECK(jr->va == f.in.out_va && jr->bytes == f.in.out_len && jr->flags == AGX_AVD_RANGE_AFTER);
        CHECK_EQ(len, AGX_AVD_H264_BYTES(1u, b->fp.nslices, b->fp.nslices));
        const uint8_t *sec = job + AGX_AVD_JOB_HDR_BYTES + AGX_AVD_H264_HDR_BYTES + 16u * jb->n_ranges;   /* after the build: n_ranges is this job's */

        CHECK_MEM(sec, b->fp.head, AVD_FP_SLICE_BASE + b->fp.nslices * AVD_FP_SLICE_STRIDE);
        CHECK_MEM(sec + AVD_FP_SLICE_BASE + b->fp.nslices * AVD_FP_SLICE_STRIDE, b->fp.wu, b->fp.nslices * AVD_FP_WORK_STRIDE);
        {   /* the slice data window lies inside [bs_va, bs_va + bs_bytes) (the KMD's E_VA check) */
            uint32_t q;

            for (q = 0; q < b->fp.nslices; q++) {
                const uint32_t so = AVD_FP_SLICE_BASE + q * AVD_FP_SLICE_STRIDE;
                const uint64_t va = (uint64_t)(avd_fp_r32(&b->fp, so + 0x39c) & 0x3ff) << 32 | avd_fp_r32(&b->fp, so + 0x3a4);

                CHECK(va >= jb->bs_va && va + avd_fp_r32(&b->fp, so + 0x3a8) <= jb->bs_va + jb->bs_bytes);
            }
        }
        vframe_free(&f);
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(agx_vdec_nop_job(job, sizeof job), 32u);
    free(s1); free(s2); free(a); free(b);
}

TEST(vdec_refuses_what_avd_or_the_port_cannot_do)
{
    char sdir[400];
    vstream *s = (vstream *)calloc(1, sizeof *s);
    agx_vdec_frame *fr = (agx_vdec_frame *)malloc(sizeof *fr);
    agx_dxva_pp_h264 pp;
    agx_dxva_qm_h264 qm;
    agx_dxva_slice_h264_short sl;
    vframe f;
    const char *why = NULL;

    snprintf(sdir, sizeof sdir, "%s/caba2", vdir());
    if (stream_init(s, sdir, 0) != 0 || vframe_load(sdir, 0, s, &f) != 0) { agx_skip("no build/vdec data"); free(s); free(fr); return; }
    memcpy(&pp, f.pp, sizeof pp);
    f.in.pp = &pp;
    pp.wBitFields |= 1;                                    /* field_pic_flag */
    CHECK(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why) != 0 && strstr(why, "field"));
    memcpy(&pp, f.pp, sizeof pp);
    pp.bit_depth_luma_minus8 = 2;
    CHECK(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why) != 0 && strstr(why, "bit depth"));
    memcpy(&pp, f.pp, sizeof pp);
    pp.wBitFields = (uint16_t)((pp.wBitFields & ~0x30u) | (2u << 4));   /* 4:2:2 */
    CHECK(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why) != 0 && strstr(why, "4:2:0"));
    memcpy(&pp, f.pp, sizeof pp);
    memset(&qm, 16, sizeof qm);
    qm.bScalingLists8x8[1][5] = 20;
    f.in.qm = &qm;
    CHECK(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why) != 0 && strstr(why, "scaling"));
    f.in.qm = (const agx_dxva_qm_h264 *)f.qm;
    sl = *f.in.sl;
    sl.BSNALunitDataLocation += 4;                         /* the NAL header byte: no start code there */
    sl.SliceBytesInBuffer -= 4;
    f.in.sl = &sl;
    CHECK(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why) != 0 && strstr(why, "start code"));
    sl.BSNALunitDataLocation = (uint32_t)f.nbs;            /* outside the buffer */
    CHECK(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why) != 0 && strstr(why, "outside"));
    f.in.sl = (const agx_dxva_slice_h264_short *)f.sl;
    f.in.out_pitch = 128;                                  /* narrower than 176 */
    CHECK(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why) != 0 && strstr(why, "smaller"));
    f.in.out_pitch = 200;
    CHECK(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why) != 0 && strstr(why, "aligned"));
    f.in.out_pitch = agx_vdec_nv12_pitch(s->W);
    CHECK_EQ(s->heap.frames, 0u);                          /* nothing above changed the heap */
    CHECK_EQ(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why), 0);
    CHECK_EQ(s->heap.frames, 1u);
    vframe_free(&f);
    free(s); free(fr);
}

TEST(vdec_heap_slots_follow_the_output_surface)
{
    char sdir[400];
    vstream *s = (vstream *)calloc(1, sizeof *s);
    agx_vdec_frame *fr = (agx_vdec_frame *)malloc(sizeof *fr);
    int i, n;

    snprintf(sdir, sizeof sdir, "%s/caba2", vdir());
    n = nframes(sdir);
    if (n <= 0 || stream_init(s, sdir, 0) != 0) { agx_skip("no build/vdec data"); free(s); free(fr); return; }
    for (i = 0; i < n; i++) {
        vframe f;
        const char *why = NULL;
        unsigned k, bound = 0;

        CHECK_EQ(vframe_load(sdir, (unsigned)i, s, &f), 0);
        CHECK_EQ(agx_vdec_h264_frame(&s->heap, &f.in, fr, &why), 0);
        for (k = 0; k < s->heap.l.nslots; k++)
            if (s->heap.slot[k].bound && s->heap.slot[k].res_id == f.in.out_res_id)
                bound++;
        CHECK_EQ(bound, 1u);                               /* exactly one slot holds the surface just decoded */
        CHECK(s->heap.slot[fr->pic.cur_slot].order == s->heap.next_order);
        for (k = 1; k < fr->pic.nref; k++)
            CHECK(fr->pic.refs[k - 1].order < fr->pic.refs[k].order);   /* the picture-level array in decoding order */
        vframe_free(&f);
    }
    free(s); free(fr);
}

TEST(vdec_layout_and_nv12_rules)
{
    agx_vdec_layout l;
    const char *why = NULL;

    CHECK_EQ(agx_vdec_layout_of(1920, 1080, 16, &l, &why), 0);
    CHECK_EQ(l.nslots, 17u);
    CHECK_EQ(l.wmb, 120u);
    CHECK_EQ(l.hmb, 68u);
    CHECK_EQ(l.z.ref_total, 1920u * 1088u * 3u / 2u);
    CHECK_EQ(l.z.coloc_mv, 76u * 120u * 68u);
    CHECK((l.off_ref & 0x3fff) == 0 && (l.slot_bytes & 0x3fff) == 0 && (l.slot_base & 0x3fff) == 0);
    CHECK(l.off_ref + l.ref_bytes <= l.slot_bytes);
    CHECK(agx_vdec_layout_of(8192, 1080, 16, &l, &why) != 0);
    CHECK(agx_vdec_layout_of(1920, 1080, 40, &l, &why) != 0);
    CHECK_EQ(agx_vdec_nv12_pitch(1920), 1920u);
    CHECK_EQ(agx_vdec_nv12_pitch(176), 192u);
    CHECK_EQ(agx_vdec_nv12_uv_offset(1920, 1080), 1920ull * 1088);
    CHECK_EQ(agx_vdec_nv12_bytes(1920, 1080), 1920ull * 1088 * 3 / 2);
}

TEST(vdec_slice_parser_matches_known_headers)
{
    /* the A3 stream's IDR slice: CABA1_Sony_D frame 0 (h264_fp: QP 28 = 26 + 2? no: pic_init_qp 26 + slice delta 0 -> fp slice +0x390 checked by the oracle); here: SPS / PPS facts */
    static const char *path = "data/avd/CABA1_Sony_D.jsv";
    size_t n = 0, i, s0 = 0;
    uint8_t *d = slurp(path, &n);
    avd_h264_facts f;
    const char *why = NULL;
    int got_sps = 0, got_pps = 0;

    if (!d) { agx_skip("data/avd/CABA1_Sony_D.jsv absent"); return; }
    memset(&f, 0, sizeof f);
    for (i = 0; i + 3 < n; i++) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            size_t e = i + 3;

            while (e + 3 < n && !(d[e] == 0 && d[e + 1] == 0 && (d[e + 2] == 1 || (d[e + 2] == 0 && d[e + 3] == 1))))
                e++;
            s0 = i + 3;
            if ((d[s0] & 0x1f) == 7) got_sps = avd_h264_parse_sps(d + s0, e - s0, &f, &why) == 0;
            if ((d[s0] & 0x1f) == 8) got_pps = avd_h264_parse_pps(d + s0, e - s0, &f, &why) == 0;
            if ((d[s0] & 0x1f) == 5 && got_sps && got_pps) {
                avd_h264_slice sl;

                CHECK_EQ(avd_h264_parse_slice(&f, d + s0, e - s0, &sl, &why), 0);
                CHECK_EQ(sl.first_mb, 0u);
                CHECK_EQ(sl.slice_type, 2u);
                CHECK_EQ(sl.nal_type, 5u);
                CHECK(sl.data_start > 1 && sl.data_start + sl.data_size == e - s0);
                break;
            }
            i = e - 1;
        }
    }
    CHECK(got_sps && got_pps);
    CHECK_EQ(f.wmb, 11u);
    CHECK_EQ(f.hmb, 9u);
    CHECK_EQ(f.entropy, 1u);
    free(d);
}

/* GUID text -> its 16 bytes in memory (Data1..3 little-endian, Data4 as written) */
static void guid_bytes(const char *t, uint8_t o[16])
{
    unsigned d1, d2, d3, b[8];

    sscanf(t, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]);
    o[0] = (uint8_t)d1; o[1] = (uint8_t)(d1 >> 8); o[2] = (uint8_t)(d1 >> 16); o[3] = (uint8_t)(d1 >> 24);
    o[4] = (uint8_t)d2; o[5] = (uint8_t)(d2 >> 8); o[6] = (uint8_t)d3; o[7] = (uint8_t)(d3 >> 8);
    for (int i = 0; i < 8; i++)
        o[8 + i] = (uint8_t)b[i];
}

/* AVD.md "B2 fix": the decode half of d3d12core's CDevice::CacheVideoCaps (28000 arm64, version 12 path), replayed on the predicate the video GetCaps answers come from.
 * For every reported profile it asks DECODE_FORMAT_COUNT with {profile, D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_NONE, NONE} and then FIELD_BASED; a zero count for NONE
 * on a non-1_0 feature level throws and QueryInterface(ID3D12VideoDevice) answers E_NOINTERFACE (the agx-int-129 vdec12 failure). */
TEST(vdec_runtime_format_count_query_matches_h264)
{
    uint8_t h264[16], noenc[16], zero[16] = {0}, other[16];

    guid_bytes("1b81be68-a0c7-11d3-b984-00c04f2e73c5", h264);    /* D3D12_VIDEO_DECODE_PROFILE_H264 */
    guid_bytes("1b81bed0-a0c7-11d3-b984-00c04f2e73c5", noenc);   /* D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_NONE = DXVA_NoEncrypt */
    CHECK(memcmp(h264, agx_vdec_guid_h264, 16) == 0);
    CHECK(memcmp(noenc, agx_vdec_guid_noencrypt, 16) == 0);
    CHECK_EQ(agx_vdec_config_is_h264(h264, noenc, 0), 1);       /* the runtime's query: must be ours (FORMAT_COUNT 1) */
    CHECK_EQ(agx_vdec_config_is_h264(h264, noenc, 1), 0);       /* FIELD_BASED: count 0 is allowed there */
    CHECK_EQ(agx_vdec_config_is_h264(h264, zero, 0), 1);        /* GUID_NULL stays accepted */
    guid_bytes("1b81be69-a0c7-11d3-b984-00c04f2e73c5", other);   /* H.264 with FGT */
    CHECK_EQ(agx_vdec_config_is_h264(other, noenc, 0), 0);
    guid_bytes("7b8e3a72-1d61-4b69-90b7-64a7ddb5f2b6", other);   /* some encryption scheme */
    CHECK_EQ(agx_vdec_config_is_h264(h264, other, 0), 0);
}
