// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avd_job.h: parse the A3 job description (patches.tsv written by gen/a3_prep.py) and build the IOCTL_AVD_DECODE input blob.
 * Header-only, plain C99, shared by avdctl.c and the host test. patches.tsv format:
 *   #avd-a3-job 1
 *   #dim W H stride_y stride_c out_bytes        picture size in pixels, NV12 strides, bytes of the output surface to read back
 *   #md5 <32 hex>                               md5 of the cropped reference NV12 (W*H luma + W*H/2 CbCr)
 *   #buf <name> <bytes>                         buffer sizes (the fp and the bitstream are sized from the files)
 *   fp_off buffer addend mask shift bitfield size     (header line, then one row per patch, numbers in 0x hex or decimal) */
#ifndef AVD_JOB_H
#define AVD_JOB_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../core/avd_ioctl.h"

struct avd_job_file {
    u32 w, h, stride_y, stride_c, out_bytes;
    char md5[40];
    u32 buf_size[AVD_SEQ_BUF_COUNT]; /* the A3 blob uses the first AVD_BUF_COUNT */
    u32 npatch;
    struct avd_patch patches[AVD_PATCH_MAX];
};

static int avd_job_buf_id(const char *n)
{
    static const struct { const char *name; int id; } fixed[] = {
        {"bitstream", AVD_BUF_BITSTREAM}, {"out_nv12", AVD_BUF_OUT}, {"ref_pic", AVD_BUF_REF}, {"colocated_mv", AVD_BUF_COLOC},
        {"hdr_luma", AVD_BUF_HDR_LUMA}, {"hdr_chroma", AVD_BUF_HDR_CHROMA}, {"sps_work", AVD_BUF_SPS_WORK},
    };
    size_t i;
    char *end;
    unsigned long k;
    static const char *const slot_kind[4] = {"ref_pic", "colocated_mv", "hdr_luma", "hdr_chroma"}; /* AVD_SLOT_* order */
    for (i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        if (!strcmp(n, fixed[i].name))
            return fixed[i].id;
    for (i = 0; i < 4; i++) { /* A4 per-slot names: ref_pic<s>, colocated_mv<s>, hdr_luma<s>, hdr_chroma<s>, s < AVD_SEQ_SLOTS */
        size_t l = strlen(slot_kind[i]);
        if (!strncmp(n, slot_kind[i], l) && n[l] >= '0' && n[l] <= '9' && (k = strtoul(n + l, &end, 10)) < AVD_SEQ_SLOTS && *end == 0)
            return (int)AVD_SLOT_BUF((u32)k, (u32)i);
    }
    if (!strncmp(n, "work", 4) && (k = strtoul(n + 4, &end, 10)) < 3 && *end == 0 && end != n + 4)
        return AVD_BUF_WORK0 + (int)k;
    if (!strncmp(n, "pps_tile", 8) && (k = strtoul(n + 8, &end, 10)) < 4 && *end == 0 && end != n + 8)
        return AVD_BUF_PPS_TILE0 + (int)k;
    if (!strncmp(n, "vp_fifo", 7) && (k = strtoul(n + 7, &end, 10)) < 15 && *end == 0 && end != n + 7)
        return AVD_BUF_FIFO0 + (int)k;
    return -1;
}

/* split one line into at most max whitespace-separated tokens (in place); returns the count */
static int avd_job_tok(char *line, char **tok, int max)
{
    int n = 0;
    char *p = line;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\t' || *p == '\r')
            *p++ = 0;
        if (!*p)
            break;
        tok[n++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r')
            p++;
    }
    return n;
}

static int avd_job_num(const char *s, unsigned long long *v)
{
    char *end;
    if (!s || !*s)
        return -1;
    *v = strtoull(s, &end, 0);
    return *end ? -1 : 0;
}

/* returns 0 or -1 with a message in err */
static int avd_job_parse(const char *text, struct avd_job_file *j, char *err, size_t errsz)
{
    char *copy = malloc(strlen(text) + 1), *line, *next;
    int lineno = 0, rc = -1;
    memset(j, 0, sizeof(*j));
    if (!copy)
        return -1;
    strcpy(copy, text);
#define FAIL(...) { snprintf(err, errsz, __VA_ARGS__); goto out; }
    for (line = copy; line && *line; line = next) {
        char *tok[8];
        int nt;
        unsigned long long v[7];
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        lineno++;
        nt = avd_job_tok(line, tok, 8);
        if (nt == 0)
            continue;
        if (tok[0][0] == '#') {
            if (!strcmp(tok[0], "#avd-a3-job")) {
                if (nt < 2 || strcmp(tok[1], "1"))
                    FAIL("line %d: unsupported job version", lineno);
            } else if (!strcmp(tok[0], "#dim")) {
                if (nt != 6 || avd_job_num(tok[1], &v[0]) || avd_job_num(tok[2], &v[1]) || avd_job_num(tok[3], &v[2]) || avd_job_num(tok[4], &v[3]) || avd_job_num(tok[5], &v[4]))
                    FAIL("line %d: bad #dim", lineno);
                j->w = (u32)v[0]; j->h = (u32)v[1]; j->stride_y = (u32)v[2]; j->stride_c = (u32)v[3]; j->out_bytes = (u32)v[4];
            } else if (!strcmp(tok[0], "#md5")) {
                if (nt != 2 || strlen(tok[1]) != 32)
                    FAIL("line %d: bad #md5", lineno);
                strcpy(j->md5, tok[1]);
            } else if (!strcmp(tok[0], "#buf")) {
                int id;
                if (nt != 3 || (id = avd_job_buf_id(tok[1])) < 0 || id == AVD_BUF_BITSTREAM || avd_job_num(tok[2], &v[0]) || v[0] > AVD_BUF_MAX)
                    FAIL("line %d: bad #buf", lineno);
                j->buf_size[id] = (u32)v[0];
            } else {
                FAIL("line %d: unknown directive %s", lineno, tok[0]);
            }
            continue;
        }
        if (!strcmp(tok[0], "fp_off"))
            continue; /* column header */
        {
            struct avd_patch *p;
            int id;
            if (nt != 7 || j->npatch >= AVD_PATCH_MAX)
                FAIL("line %d: patch row needs 7 columns (symbolic addends are not accepted; use gen/a3_prep.py), or too many patches", lineno);
            if (avd_job_num(tok[0], &v[0]) || (id = avd_job_buf_id(tok[1])) < 0 || avd_job_num(tok[2], &v[1]) || avd_job_num(tok[3], &v[2]) ||
                avd_job_num(tok[4], &v[3]) || avd_job_num(tok[5], &v[4]) || avd_job_num(tok[6], &v[5]))
                FAIL("line %d: bad patch row (unknown buffer name or number)", lineno);
            p = &j->patches[j->npatch++];
            p->fp_off = (u32)v[0]; p->buf = (u32)id; p->addend = v[1]; p->mask = v[2]; p->shift = (u32)v[3]; p->bitfield = (u32)v[4]; p->size = (u32)v[5]; p->pad = 0;
        }
    }
    rc = 0;
out:
#undef FAIL
    free(copy);
    return rc;
}

/* build the input blob; *len gets its size. NULL on allocation failure. out_size = j->out_bytes. */
static void *avd_job_blob(const struct avd_job_file *j, const unsigned char *fp, u32 fpn, const unsigned char *bs, u32 bsn, u32 flags, unsigned long long dva_base,
                          u32 timeout_ms, u32 *len)
{
    u32 off_p = AVD_DEC_ALIGN8((u32)sizeof(struct avd_dec_in)), off_fp = AVD_DEC_ALIGN8(off_p + j->npatch * (u32)sizeof(struct avd_patch));
    u32 off_bs = AVD_DEC_ALIGN8(off_fp + fpn), total = off_bs + bsn;
    unsigned char *b = calloc(1, total);
    struct avd_dec_in *in = (struct avd_dec_in *)(void *)b;
    if (!b)
        return NULL;
    in->magic = AVD_DEC_MAGIC;
    in->version = AVD_DEC_VERSION;
    in->flags = flags;
    in->timeout_ms = timeout_ms;
    in->dva_base = dva_base;
    in->fp_size = fpn;
    in->npatch = j->npatch;
    in->bs_size = bsn;
    in->out_size = j->out_bytes;
    memcpy(in->buf_size, j->buf_size, sizeof(in->buf_size));
    memcpy(b + off_p, j->patches, j->npatch * sizeof(struct avd_patch));
    memcpy(b + off_fp, fp, fpn);
    memcpy(b + off_bs, bs, bsn);
    *len = total;
    return b;
}

/* ---- A4a sequence jobs (gen/a4_prep.py): seq.txt + one directory per frame (fp.bin, patches.tsv, bitstream.bin, ref.nv12) ----
 * seq.txt: '#avd-a4-seq 1', '#dim W H stride_y stride_c out_bytes', '#slots K', '#refdump BYTES', '#buf name bytes' (all buffers), then per picture in
 * decoding order '#frame <i> <dir> <cur_slot> <ref slots a,b,c or -> <types> <poc> <md5 or ->'. */
struct avd_seq_frame_file {
    char dir[64], types[16], md5[40];
    u32 cur_slot, nref, poc;
    u8 ref_slot[16];
};

struct avd_seq_file {
    u32 w, h, stride_y, stride_c, out_bytes, nslots, ref_dump, nframes;
    u32 buf_size[AVD_SEQ_BUF_COUNT];
    struct avd_seq_frame_file fr[AVD_SEQ_FRAMES_MAX];
};

static unsigned char *avd_job_slurp(const char *path, u32 *n)
{
    FILE *fh = fopen(path, "rb");
    unsigned char *b;
    long len;
    if (!fh)
        return NULL;
    fseek(fh, 0, SEEK_END);
    len = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    b = (unsigned char *)calloc(1, (size_t)len + 1);
    if (!b || len < 0 || fread(b, 1, (size_t)len, fh) != (size_t)len) {
        free(b);
        fclose(fh);
        return NULL;
    }
    fclose(fh);
    *n = (u32)len;
    return b;
}

static int avd_seq_parse(const char *text, struct avd_seq_file *q, char *err, size_t errsz)
{
    char *copy = (char *)malloc(strlen(text) + 1), *line, *next;
    int lineno = 0, rc = -1, ver = 0;
    memset(q, 0, sizeof(*q));
    if (!copy)
        return -1;
    strcpy(copy, text);
#define FAIL(...) { snprintf(err, errsz, __VA_ARGS__); goto out; }
    for (line = copy; line && *line; line = next) {
        char *tok[10];
        int nt;
        unsigned long long v[5];
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        lineno++;
        nt = avd_job_tok(line, tok, 10);
        if (nt == 0)
            continue;
        if (!strcmp(tok[0], "#avd-a4-seq")) {
            if (nt < 2 || strcmp(tok[1], "1"))
                FAIL("line %d: unsupported sequence job version", lineno);
            ver = 1;
        } else if (!strcmp(tok[0], "#dim")) {
            if (nt != 6 || avd_job_num(tok[1], &v[0]) || avd_job_num(tok[2], &v[1]) || avd_job_num(tok[3], &v[2]) || avd_job_num(tok[4], &v[3]) || avd_job_num(tok[5], &v[4]))
                FAIL("line %d: bad #dim", lineno);
            q->w = (u32)v[0]; q->h = (u32)v[1]; q->stride_y = (u32)v[2]; q->stride_c = (u32)v[3]; q->out_bytes = (u32)v[4];
        } else if (!strcmp(tok[0], "#slots")) {
            if (nt != 2 || avd_job_num(tok[1], &v[0]) || !v[0] || v[0] > AVD_SEQ_SLOTS)
                FAIL("line %d: bad #slots", lineno);
            q->nslots = (u32)v[0];
        } else if (!strcmp(tok[0], "#refdump")) {
            if (nt != 2 || avd_job_num(tok[1], &v[0]) || v[0] > AVD_BUF_MAX)
                FAIL("line %d: bad #refdump", lineno);
            q->ref_dump = (u32)v[0];
        } else if (!strcmp(tok[0], "#buf")) {
            int id;
            if (nt != 3 || (id = avd_job_buf_id(tok[1])) < 0 || id == AVD_BUF_BITSTREAM || avd_job_num(tok[2], &v[0]) || v[0] > AVD_BUF_MAX)
                FAIL("line %d: bad #buf", lineno);
            q->buf_size[id] = (u32)v[0];
        } else if (!strcmp(tok[0], "#frame")) {
            struct avd_seq_frame_file *f;
            char *p;
            if (nt != 8 || q->nframes >= AVD_SEQ_FRAMES_MAX || avd_job_num(tok[1], &v[0]) || v[0] != q->nframes || strlen(tok[2]) >= sizeof(f->dir) ||
                avd_job_num(tok[3], &v[1]) || v[1] >= AVD_SEQ_SLOTS || strlen(tok[5]) >= sizeof(f->types) || avd_job_num(tok[6], &v[2]) ||
                (strcmp(tok[7], "-") && strlen(tok[7]) != 32))
                FAIL("line %d: bad #frame (index, dir, slot, refs, types, poc, md5)", lineno);
            f = &q->fr[q->nframes++];
            strcpy(f->dir, tok[2]);
            f->cur_slot = (u32)v[1];
            strcpy(f->types, tok[5]);
            f->poc = (u32)v[2];
            if (strcmp(tok[7], "-"))
                strcpy(f->md5, tok[7]);
            if (strcmp(tok[4], "-"))
                for (p = tok[4]; *p;) {
                    char *e;
                    unsigned long r = strtoul(p, &e, 10);
                    if (e == p || r >= AVD_SEQ_SLOTS || f->nref >= 16 || (*e && *e != ','))
                        FAIL("line %d: bad reference slot list", lineno);
                    f->ref_slot[f->nref++] = (u8)r;
                    p = *e ? e + 1 : e;
                }
        } else {
            FAIL("line %d: unknown line %s", lineno, tok[0]);
        }
    }
    if (!ver || !q->nframes || !q->nslots || !q->out_bytes)
        FAIL("seq.txt lacks #avd-a4-seq, #dim, #slots or #frame lines");
    rc = 0;
out:
#undef FAIL
    free(copy);
    return rc;
}

/* one frame's files, loaded */
struct avd_seq_frame_data {
    unsigned char *fp, *bs;
    u32 fpn, bsn, head, wu;
    struct avd_job_file pj; /* its patches.tsv */
};

/* fp.bin -> the two sections the driver copies: head = 0x918 + nslices * 0x3bc (8-aligned), work units = nwu * 0x2c at 0xd2a08; everything
 * else in fp.bin must be zero (the driver zero-fills it). 0 = ok. */
static int avd_seq_sections(const unsigned char *fp, u32 fpn, u32 *head, u32 *wu, char *err, size_t errsz)
{
    u32 nsl, nwu, i;
    if (fpn < AVD_FP_MIN + 0x2c || fpn > AVD_FP_MAX) {
        snprintf(err, errsz, "fp.bin has %u bytes", fpn);
        return -1;
    }
    nsl = fp[0x1a] | (u32)fp[0x1b] << 8;
    nwu = fp[0x1c] | (u32)fp[0x1d] << 8;
    *head = AVD_DEC_ALIGN8(0x918u + nsl * 0x3bcu);
    *wu = nwu * 0x2cu;
    if (!nsl || !nwu || *head > AVD_FP_MIN || AVD_FP_MIN + *wu > fpn) {
        snprintf(err, errsz, "fp.bin slice / work-unit counts %u / %u do not fit", nsl, nwu);
        return -1;
    }
    for (i = *head; i < AVD_FP_MIN; i++)
        if (fp[i]) {
            snprintf(err, errsz, "fp.bin byte 0x%x between the slice records and the work units is not zero", i);
            return -1;
        }
    for (i = AVD_FP_MIN + *wu; i < fpn; i++)
        if (fp[i]) {
            snprintf(err, errsz, "fp.bin byte 0x%x after the work units is not zero", i);
            return -1;
        }
    return 0;
}

/* build the IOCTL_AVD_DECODE_SEQ input from the parsed seq.txt and the loaded frames (first n frames); NULL on allocation failure */
static void *avd_seq_blob(const struct avd_seq_file *q, const struct avd_seq_frame_data *fd, u32 n, u32 flags, unsigned long long dva_base, u32 timeout_ms, u32 *len)
{
    u32 off = AVD_DEC_ALIGN8((u32)sizeof(struct avd_seq_in)) + n * (u32)sizeof(struct avd_seq_frame), total = off, i, bs_max = 0;
    unsigned char *b;
    struct avd_seq_in *in;
    struct avd_seq_frame *fr;
    for (i = 0; i < n; i++) {
        total += AVD_DEC_ALIGN8(fd[i].head) + AVD_DEC_ALIGN8(fd[i].wu) + AVD_DEC_ALIGN8(fd[i].pj.npatch * (u32)sizeof(struct avd_patch)) + AVD_DEC_ALIGN8(fd[i].bsn);
        if (fd[i].bsn > bs_max)
            bs_max = fd[i].bsn;
    }
    b = (unsigned char *)calloc(1, total);
    if (!b)
        return NULL;
    in = (struct avd_seq_in *)(void *)b;
    fr = (struct avd_seq_frame *)(void *)(b + AVD_DEC_ALIGN8((u32)sizeof(struct avd_seq_in)));
    in->magic = AVD_SEQ_MAGIC;
    in->version = AVD_SEQ_VERSION;
    in->flags = flags;
    in->timeout_ms = timeout_ms;
    in->dva_base = dva_base;
    in->nframes = n;
    in->nslots = q->nslots;
    in->out_size = q->out_bytes;
    in->ref_dump = (flags & AVD_SEQ_F_DUMP_REF) ? q->ref_dump : 0;
    in->bs_max = bs_max;
    memcpy(in->buf_size, q->buf_size, sizeof(in->buf_size));
    for (i = 0; i < n; i++) {
        fr[i].head_off = off; fr[i].head_size = fd[i].head;
        memcpy(b + off, fd[i].fp, fd[i].head); off += AVD_DEC_ALIGN8(fd[i].head);
        fr[i].wu_off = off; fr[i].wu_size = fd[i].wu;
        memcpy(b + off, fd[i].fp + AVD_FP_MIN, fd[i].wu); off += AVD_DEC_ALIGN8(fd[i].wu);
        fr[i].patch_off = off; fr[i].npatch = fd[i].pj.npatch;
        memcpy(b + off, fd[i].pj.patches, fd[i].pj.npatch * sizeof(struct avd_patch)); off += AVD_DEC_ALIGN8(fd[i].pj.npatch * (u32)sizeof(struct avd_patch));
        fr[i].bs_off = off; fr[i].bs_size = fd[i].bsn;
        memcpy(b + off, fd[i].bs, fd[i].bsn); off += AVD_DEC_ALIGN8(fd[i].bsn);
        fr[i].cur_slot = q->fr[i].cur_slot;
        fr[i].nref = q->fr[i].nref;
        memcpy(fr[i].ref_slot, q->fr[i].ref_slot, sizeof(fr[i].ref_slot));
    }
    *len = total;
    return b;
}

/* load frame i of a sequence job directory (path buffers are local); 0 = ok */
static int avd_seq_load_frame(const char *jobdir, const struct avd_seq_frame_file *f, struct avd_seq_frame_data *fd, char *err, size_t errsz)
{
    char p[600];
    unsigned char *tsv;
    u32 tn = 0;
    int rc;
    memset(fd, 0, sizeof(*fd));
    snprintf(p, sizeof(p), "%s/%s/fp.bin", jobdir, f->dir);
    if (!(fd->fp = avd_job_slurp(p, &fd->fpn))) { snprintf(err, errsz, "cannot read %.150s", p); return -1; }
    snprintf(p, sizeof(p), "%s/%s/bitstream.bin", jobdir, f->dir);
    if (!(fd->bs = avd_job_slurp(p, &fd->bsn))) { snprintf(err, errsz, "cannot read %.150s", p); return -1; }
    snprintf(p, sizeof(p), "%s/%s/patches.tsv", jobdir, f->dir);
    if (!(tsv = avd_job_slurp(p, &tn))) { snprintf(err, errsz, "cannot read %.150s", p); return -1; }
    rc = avd_job_parse((const char *)tsv, &fd->pj, err, errsz);
    free(tsv);
    if (rc)
        return -1;
    return avd_seq_sections(fd->fp, fd->fpn, &fd->head, &fd->wu, err, errsz);
}
#endif
