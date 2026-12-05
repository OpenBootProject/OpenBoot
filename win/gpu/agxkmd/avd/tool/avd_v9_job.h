// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avd_v9_job.h: a VP9 job directory (gen/vp9_prep.py) -> the IOCTL_AVD_DECODE_VP9 input blob. Header-only, plain C99, shared by avdctl.c and the host test.
 * seq.txt: '#avd-v9-seq 1', '#dim W H stride_y stride_c out_bytes', '#alloc W H TILE_COLS_LOG2 TILE_ROWS_LOG2 NSLOTS', per decoded frame
 * '#frame <i> <dir> <cur_slot> <refs a,b,c or -> <type> <show> <adapt> <md5 or ->', per show_existing_frame '#show <i> <decoded frame index> <md5 or ->'.
 * fNNN/: head.bin, wu.bin, patches.tsv (numeric rows), bitstream.bin, ctl.bin (struct avd_v9_ctl + deltas). */
#ifndef AVD_V9_JOB_H
#define AVD_V9_JOB_H
#include "avd_job.h"
#include "../core/avd_vp9.h"

static u32 ld32le(const unsigned char *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

struct v9_frame_file {
    char dir[64], type[16], md5[40];
    u32 cur_slot, nref, show, adapt;
    u8 ref_slot[4];
};

struct v9_show_file {
    u32 idx, from;
    char md5[40];
};

struct v9_seq_file {
    u32 w, h, stride_y, stride_c, out_bytes;
    u32 aw, ah, tcl2, trl2, nslots;
    u32 nframes, nshow;
    struct v9_frame_file fr[AVD_V9_FRAMES_MAX];
    struct v9_show_file show[AVD_V9_FRAMES_MAX];
};

static int v9_seq_parse(const char *text, struct v9_seq_file *q, char *err, size_t errsz)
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
        if (!strcmp(tok[0], "#avd-v9-seq")) {
            if (nt < 2 || strcmp(tok[1], "1"))
                FAIL("line %d: unsupported VP9 job version", lineno);
            ver = 1;
        } else if (!strcmp(tok[0], "#dim")) {
            if (nt != 6 || avd_job_num(tok[1], &v[0]) || avd_job_num(tok[2], &v[1]) || avd_job_num(tok[3], &v[2]) || avd_job_num(tok[4], &v[3]) || avd_job_num(tok[5], &v[4]))
                FAIL("line %d: bad #dim", lineno);
            q->w = (u32)v[0]; q->h = (u32)v[1]; q->stride_y = (u32)v[2]; q->stride_c = (u32)v[3]; q->out_bytes = (u32)v[4];
        } else if (!strcmp(tok[0], "#alloc")) {
            if (nt != 6 || avd_job_num(tok[1], &v[0]) || avd_job_num(tok[2], &v[1]) || avd_job_num(tok[3], &v[2]) || avd_job_num(tok[4], &v[3]) || avd_job_num(tok[5], &v[4]))
                FAIL("line %d: bad #alloc", lineno);
            q->aw = (u32)v[0]; q->ah = (u32)v[1]; q->tcl2 = (u32)v[2]; q->trl2 = (u32)v[3]; q->nslots = (u32)v[4];
        } else if (!strcmp(tok[0], "#frame")) {
            struct v9_frame_file *f;
            char *p;
            if (nt != 9 || q->nframes >= AVD_V9_FRAMES_MAX || avd_job_num(tok[1], &v[0]) || strlen(tok[2]) >= sizeof(f->dir) || avd_job_num(tok[3], &v[1]) ||
                v[1] >= AVD_V9_SLOTS_MAX || strlen(tok[5]) >= sizeof(f->type) || avd_job_num(tok[6], &v[2]) || avd_job_num(tok[7], &v[3]) ||
                (strcmp(tok[8], "-") && strlen(tok[8]) != 32))
                FAIL("line %d: bad #frame (index, dir, slot, refs, type, show, adapt, md5)", lineno);
            f = &q->fr[q->nframes++];
            strcpy(f->dir, tok[2]);
            f->cur_slot = (u32)v[1];
            strcpy(f->type, tok[5]);
            f->show = (u32)v[2];
            f->adapt = (u32)v[3];
            if (strcmp(tok[8], "-"))
                strcpy(f->md5, tok[8]);
            if (strcmp(tok[4], "-"))
                for (p = tok[4]; *p;) {
                    char *e;
                    unsigned long r = strtoul(p, &e, 10);
                    if (e == p || r >= AVD_V9_SLOTS_MAX || f->nref >= 3 || (*e && *e != ','))
                        FAIL("line %d: bad reference slot list", lineno);
                    f->ref_slot[f->nref++] = (u8)r;
                    p = *e ? e + 1 : e;
                }
        } else if (!strcmp(tok[0], "#show")) {
            struct v9_show_file *s;
            if (nt != 4 || q->nshow >= AVD_V9_FRAMES_MAX || avd_job_num(tok[1], &v[0]) || avd_job_num(tok[2], &v[1]) || (strcmp(tok[3], "-") && strlen(tok[3]) != 32))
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
    if (!ver || !q->nframes || !q->out_bytes || !q->aw || !q->nslots)
        FAIL("seq.txt lacks #avd-v9-seq, #dim, #alloc or #frame lines");
    rc = 0;
out:
#undef FAIL
    free(copy);
    return rc;
}

struct v9_frame_data {
    unsigned char *head, *wu, *bs, *ctl;
    u32 headn, wun, bsn, ctln, npatch;
    struct avd_patch patches[AVD_PATCH_MAX];
};

static inline void v9_frame_free(struct v9_frame_data *fd)
{
    free(fd->head); free(fd->wu); free(fd->bs); free(fd->ctl);
    fd->head = fd->wu = fd->bs = fd->ctl = NULL;
}

/* patches.tsv: numeric rows 'fp_off buffer addend mask shift bitfield size' (header line and '#' lines skipped) */
static int v9_patches_parse(const char *text, struct v9_frame_data *fd, char *err, size_t errsz)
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
        if (nt != 7 || fd->npatch >= AVD_PATCH_MAX || avd_job_num(tok[0], &v[0]) || (id = avd_v9_buf_id(tok[1])) < 0 || avd_job_num(tok[2], &v[1]) ||
            avd_job_num(tok[3], &v[2]) || avd_job_num(tok[4], &v[3]) || avd_job_num(tok[5], &v[4]) || avd_job_num(tok[6], &v[5])) {
            snprintf(err, errsz, "patches.tsv line %d: bad patch row (7 numeric columns, VP9 buffer names)", lineno);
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

static int v9_load_frame(const char *jobdir, const struct v9_frame_file *f, struct v9_frame_data *fd, char *err, size_t errsz)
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
    rc = v9_patches_parse((const char *)tsv, fd, err, errsz);
    free(tsv);
    return rc;
}

/* the IOCTL input for the first n frames; pokes = optional (off, mask, val) triples; NULL on allocation failure */
static void *v9_blob(const struct v9_seq_file *q, const struct v9_frame_data *fd, u32 n, u32 flags, unsigned long long dva_base, u32 timeout_ms, u32 npoke,
                     const u32 *poke, u32 *len)
{
    u32 off = AVD_DEC_ALIGN8((u32)sizeof(struct avd_v9_in)) + n * (u32)sizeof(struct avd_v9_frame), total = off, i, bs_max = 0;
    unsigned char *b;
    struct avd_v9_in *in;
    struct avd_v9_frame *fr;
    for (i = 0; i < n; i++) {
        total += AVD_DEC_ALIGN8(fd[i].headn) + AVD_DEC_ALIGN8(fd[i].wun) + AVD_DEC_ALIGN8(fd[i].npatch * (u32)sizeof(struct avd_patch)) + AVD_DEC_ALIGN8(fd[i].bsn) +
                 AVD_DEC_ALIGN8(fd[i].ctln);
        if (fd[i].bsn > bs_max)
            bs_max = fd[i].bsn;
    }
    b = (unsigned char *)calloc(1, total);
    if (!b)
        return NULL;
    in = (struct avd_v9_in *)(void *)b;
    fr = (struct avd_v9_frame *)(void *)(b + AVD_DEC_ALIGN8((u32)sizeof(struct avd_v9_in)));
    in->magic = AVD_V9_MAGIC;
    in->version = AVD_V9_VERSION;
    in->flags = flags;
    in->timeout_ms = timeout_ms;
    in->dva_base = dva_base;
    in->nframes = n;
    in->nslots = q->nslots;
    in->w = q->aw; in->h = q->ah; in->tile_cols_log2 = q->tcl2; in->tile_rows_log2 = q->trl2;
    in->out_size = q->out_bytes;
    in->bs_max = bs_max;
    in->poke_n = npoke > AVD_V9_POKES ? AVD_V9_POKES : npoke;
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
        fr[i].cur_slot = q->fr[i].cur_slot;
        fr[i].nref = q->fr[i].nref;
        memcpy(fr[i].ref_slot, q->fr[i].ref_slot, 3);
    }
    *len = total;
    return b;
}

/* summary of a count buffer (data at +4): plausibility numbers for the first hardware decode; the printed values are libvpx's own count groups */
static inline void v9_counts_summary(const unsigned char *cnt, u32 w, u32 h, char *buf, size_t n)
{
    u32 i, nz = 0, words = (AVD_V9_COUNTS_BYTES - 4u) / 4u, skip = 0, part = 0, coef = 0, eob = 0, txc = 0;
    for (i = 0; i < words; i++)
        nz += ld32le(cnt + 4 + 4 * i) != 0;
    for (i = 0; i < 6; i++)
        skip += ld32le(cnt + 4 + 0x2988 + 4 * i);
    for (i = 0; i < 64; i++)
        part += ld32le(cnt + 4 + 0x2d30 + 4 * i);
    for (i = 0; i < 4 * 2 * 2 * 0x210 / 4; i++)
        coef += ld32le(cnt + 4 + 0x888 + 4 * i);
    for (i = 0; i < 4 * 2 * 2 * 0x84 / 4; i++)
        eob += ld32le(cnt + 4 + 0x48 + 4 * i);
    for (i = 0; i < 18; i++)
        txc += ld32le(cnt + 4 + 4 * i);
    snprintf(buf, n, "head %08x, %u of %u data words non-zero; skip total %u (8x8 blocks in the frame: %u), partition total %u, tx %u, eob_branch %u, coef-model total %u",
             ld32le(cnt), nz, words, skip, ((w + 7) / 8) * ((h + 7) / 8), part, txc, eob, coef);
}
#endif
