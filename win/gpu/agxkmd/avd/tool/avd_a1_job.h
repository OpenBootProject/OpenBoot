// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avd_a1_job.h: an AV1 job directory (gen/av1_prep.py) -> the IOCTL_AVD_DECODE_AV1 input blob. Header-only, plain C99, shared by avdctl.c and the host test.
 * seq.txt: '#avd-a1-seq 1', '#dim W H stride out_bytes', '#alloc W H SB128 NPOOL', per decoded frame
 * '#frame <i> <dir> <pool> <type> <show> <cdf_update> <md5 or ->', per show_existing_frame '#show <i> <decoded frame index> <md5 or ->'.
 * cdf_q0..3.bin (default CDF images); fNNN/: head.bin, wu.bin, patches.tsv (numeric rows), bitstream.bin, ctl.bin (struct avd_a1_ctl). */
#ifndef AVD_A1_JOB_H
#define AVD_A1_JOB_H
#include "avd_job.h"
#include "../core/avd_av1.h"

struct a1_frame_file {
    char dir[64], type[16], md5[40];
    u32 pool, show, cdf_update;
};

struct a1_show_file {
    u32 idx, from;
    char md5[40];
};

struct a1_seq_file {
    u32 w, h, stride, out_bytes;
    u32 aw, ah, sb128, npool;
    u32 nframes, nshow;
    struct a1_frame_file fr[AVD_A1_FRAMES_MAX];
    struct a1_show_file show[AVD_A1_FRAMES_MAX];
};

static int a1_seq_parse(const char *text, struct a1_seq_file *q, char *err, size_t errsz)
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
        unsigned long long v[8];
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        lineno++;
        nt = avd_job_tok(line, tok, 10);
        if (nt == 0)
            continue;
        if (!strcmp(tok[0], "#avd-a1-seq")) {
            if (nt < 2 || strcmp(tok[1], "1"))
                FAIL("line %d: unsupported AV1 job version", lineno);
            ver = 1;
        } else if (!strcmp(tok[0], "#dim")) {
            if (nt != 5 || avd_job_num(tok[1], &v[0]) || avd_job_num(tok[2], &v[1]) || avd_job_num(tok[3], &v[2]) || avd_job_num(tok[4], &v[3]))
                FAIL("line %d: bad #dim", lineno);
            q->w = (u32)v[0]; q->h = (u32)v[1]; q->stride = (u32)v[2]; q->out_bytes = (u32)v[3];
        } else if (!strcmp(tok[0], "#alloc")) {
            if (nt != 5 || avd_job_num(tok[1], &v[0]) || avd_job_num(tok[2], &v[1]) || avd_job_num(tok[3], &v[2]) || avd_job_num(tok[4], &v[3]))
                FAIL("line %d: bad #alloc", lineno);
            q->aw = (u32)v[0]; q->ah = (u32)v[1]; q->sb128 = (u32)v[2]; q->npool = (u32)v[3];
        } else if (!strcmp(tok[0], "#frame")) {
            struct a1_frame_file *f;
            if (nt != 8 || q->nframes >= AVD_A1_FRAMES_MAX || avd_job_num(tok[1], &v[0]) || strlen(tok[2]) >= sizeof(f->dir) || avd_job_num(tok[3], &v[1]) ||
                v[1] >= AVD_A1_POOL || strlen(tok[4]) >= sizeof(f->type) || avd_job_num(tok[5], &v[2]) || avd_job_num(tok[6], &v[3]) ||
                (strcmp(tok[7], "-") && strlen(tok[7]) != 32))
                FAIL("line %d: bad #frame (index, dir, pool, type, show, cdf_update, md5)", lineno);
            f = &q->fr[q->nframes++];
            strcpy(f->dir, tok[2]);
            f->pool = (u32)v[1];
            strcpy(f->type, tok[4]);
            f->show = (u32)v[2];
            f->cdf_update = (u32)v[3];
            if (strcmp(tok[7], "-"))
                strcpy(f->md5, tok[7]);
        } else if (!strcmp(tok[0], "#show")) {
            struct a1_show_file *s;
            if (nt != 4 || q->nshow >= AVD_A1_FRAMES_MAX || avd_job_num(tok[1], &v[0]) || avd_job_num(tok[2], &v[1]) || (strcmp(tok[3], "-") && strlen(tok[3]) != 32))
                FAIL("line %d: bad #show", lineno);
            s = &q->show[q->nshow++];
            s->idx = (u32)v[0];
            s->from = (u32)v[1];
            if (strcmp(tok[3], "-"))
                strcpy(s->md5, tok[3]);
        } else {
            FAIL("line %d: unknown line %s", lineno, tok[0]);
        }
    }
    if (!ver || !q->nframes || !q->out_bytes || !q->aw || !q->npool)
        FAIL("seq.txt lacks #avd-a1-seq, #dim, #alloc or #frame lines");
    rc = 0;
out:
#undef FAIL
    free(copy);
    return rc;
}

struct a1_frame_data {
    unsigned char *head, *wu, *bs, *ctl;
    u32 headn, wun, bsn, ctln, npatch;
    struct avd_patch patches[AVD_PATCH_MAX];
};

static inline void a1_frame_free(struct a1_frame_data *fd)
{
    free(fd->head); free(fd->wu); free(fd->bs); free(fd->ctl);
    fd->head = fd->wu = fd->bs = fd->ctl = NULL;
}

static int a1_patches_parse(const char *text, struct a1_frame_data *fd, char *err, size_t errsz)
{
    char *copy = (char *)malloc(strlen(text) + 1), *line, *next;
    int lineno = 0, rc = -1;
    if (!copy)
        return -1;
    strcpy(copy, text);
    fd->npatch = 0;
    for (line = copy; line && *line; line = next) {
        char *tok[8];
        int nt, id;
        unsigned long long v[6];
        struct avd_patch *p;
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        lineno++;
        nt = avd_job_tok(line, tok, 8);
        if (nt == 0 || tok[0][0] == '#' || !strcmp(tok[0], "fp_off"))
            continue;
        if (nt != 7 || fd->npatch >= AVD_PATCH_MAX || avd_job_num(tok[0], &v[0]) || (id = avd_a1_buf_id(tok[1])) < 0 || avd_job_num(tok[2], &v[1]) ||
            avd_job_num(tok[3], &v[2]) || avd_job_num(tok[4], &v[3]) || avd_job_num(tok[5], &v[4]) || avd_job_num(tok[6], &v[5])) {
            snprintf(err, errsz, "patches.tsv line %d: bad patch row (7 numeric columns, AV1 buffer names)", lineno);
            goto out;
        }
        p = &fd->patches[fd->npatch++];
        p->fp_off = (u32)v[0]; p->buf = (u32)id; p->addend = v[1]; p->mask = v[2]; p->shift = (u32)v[3]; p->bitfield = (u32)v[4]; p->size = (u32)v[5]; p->pad = 0;
    }
    rc = 0;
out:
    free(copy);
    return rc;
}

static int a1_load_frame(const char *jobdir, const struct a1_frame_file *f, struct a1_frame_data *fd, char *err, size_t errsz)
{
    char p[600];
    unsigned char *tsv;
    u32 tn = 0;
    int rc;
    memset(fd, 0, sizeof(*fd));
#define LOAD(field, n, name) snprintf(p, sizeof(p), "%s/%s/" name, jobdir, f->dir); if (!(fd->field = avd_job_slurp(p, &fd->n))) { snprintf(err, errsz, "cannot read %.150s", p); return -1; }
    LOAD(head, headn, "head.bin")
    LOAD(wu, wun, "wu.bin")
    LOAD(bs, bsn, "bitstream.bin")
    LOAD(ctl, ctln, "ctl.bin")
#undef LOAD
    snprintf(p, sizeof(p), "%s/%s/patches.tsv", jobdir, f->dir);
    if (!(tsv = avd_job_slurp(p, &tn))) { snprintf(err, errsz, "cannot read %.150s", p); return -1; }
    rc = a1_patches_parse((const char *)tsv, fd, err, errsz);
    free(tsv);
    return rc;
}

/* the four default CDF images of the job directory (4 * AVD_A1_CDF bytes) */
static unsigned char *a1_load_cdfs(const char *jobdir, char *err, size_t errsz)
{
    unsigned char *all = (unsigned char *)calloc(1, 4u * AVD_A1_CDF);
    u32 q;
    if (!all)
        return NULL;
    for (q = 0; q < 4; q++) {
        char p[600];
        u32 n = 0;
        unsigned char *b;
        snprintf(p, sizeof(p), "%s/cdf_q%u.bin", jobdir, q);
        b = avd_job_slurp(p, &n);
        if (!b || n != AVD_A1_CDF) {
            snprintf(err, errsz, "cannot read %.150s (0x%x bytes)", p, AVD_A1_CDF);
            free(b);
            free(all);
            return NULL;
        }
        memcpy(all + (size_t)q * AVD_A1_CDF, b, AVD_A1_CDF);
        free(b);
    }
    return all;
}

/* the IOCTL input for the first n frames; pokes = optional (off, mask, val) triples; NULL on allocation failure */
static void *a1_blob(const struct a1_seq_file *q, const struct a1_frame_data *fd, const unsigned char *cdfs, u32 n, u32 flags, unsigned long long dva_base, u32 timeout_ms,
                     u32 npoke, const u32 *poke, u32 *len)
{
    u32 off = AVD_DEC_ALIGN8((u32)sizeof(struct avd_a1_in)) + n * (u32)sizeof(struct avd_a1_frame), total, i, bs_max = 0, cdf_off;
    unsigned char *b;
    struct avd_a1_in *in;
    struct avd_a1_frame *fr;
    cdf_off = off;
    total = off + 4u * AVD_A1_CDF;
    for (i = 0; i < n; i++) {
        total += AVD_DEC_ALIGN8(fd[i].headn) + AVD_DEC_ALIGN8(fd[i].wun) + AVD_DEC_ALIGN8(fd[i].npatch * (u32)sizeof(struct avd_patch)) + AVD_DEC_ALIGN8(fd[i].bsn) +
                 AVD_DEC_ALIGN8(fd[i].ctln);
        if (fd[i].bsn > bs_max)
            bs_max = fd[i].bsn;
    }
    b = (unsigned char *)calloc(1, total);
    if (!b)
        return NULL;
    in = (struct avd_a1_in *)(void *)b;
    fr = (struct avd_a1_frame *)(void *)(b + AVD_DEC_ALIGN8((u32)sizeof(struct avd_a1_in)));
    in->magic = AVD_A1_MAGIC;
    in->version = AVD_A1_VERSION;
    in->flags = flags;
    in->timeout_ms = timeout_ms;
    in->dva_base = dva_base;
    in->nframes = n;
    in->npool = q->npool;
    in->w = q->aw; in->h = q->ah; in->sb128 = q->sb128;
    in->out_size = q->out_bytes;
    in->bs_max = bs_max;
    in->cdf_off = cdf_off;
    memcpy(b + cdf_off, cdfs, 4u * AVD_A1_CDF);
    off = cdf_off + 4u * AVD_A1_CDF;
    in->poke_n = npoke > AVD_A1_POKES ? AVD_A1_POKES : npoke;
    for (i = 0; i < in->poke_n; i++) {
        in->poke_off[i] = poke[3 * i]; in->poke_mask[i] = poke[3 * i + 1]; in->poke_val[i] = poke[3 * i + 2];
    }
    for (i = 0; i < n; i++) {
        fr[i].head_off = off; fr[i].head_size = fd[i].headn;
        memcpy(b + off, fd[i].head, fd[i].headn); off += AVD_DEC_ALIGN8(fd[i].headn);
        fr[i].wu_off = off; fr[i].wu_size = fd[i].wun;
        memcpy(b + off, fd[i].wu, fd[i].wun); off += AVD_DEC_ALIGN8(fd[i].wun);
        fr[i].patch_off = off; fr[i].npatch = fd[i].npatch;
        memcpy(b + off, fd[i].patches, fd[i].npatch * sizeof(struct avd_patch)); off += AVD_DEC_ALIGN8(fd[i].npatch * (u32)sizeof(struct avd_patch));
        fr[i].bs_off = off; fr[i].bs_size = fd[i].bsn;
        memcpy(b + off, fd[i].bs, fd[i].bsn); off += AVD_DEC_ALIGN8(fd[i].bsn);
        fr[i].ctl_off = off; fr[i].ctl_size = fd[i].ctln;
        memcpy(b + off, fd[i].ctl, fd[i].ctln); off += AVD_DEC_ALIGN8(fd[i].ctln);
    }
    *len = total;
    return b;
}

/* plausibility of a CDF image read back from the hardware: how many 16-bit words changed against the image the frame loaded (adaptation happened) */
static inline u32 a1_cdf_changed(const unsigned char *a, const unsigned char *b)
{
    u32 i, n = 0;
    for (i = 0; i + 1 < AVD_A1_CDF; i += 2)
        n += (a[i] != b[i]) || (a[i + 1] != b[i + 1]);
    return n;
}
#endif
