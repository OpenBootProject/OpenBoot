// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdctl: user tool for the avdkmd test driver. One command per IOCTL plus `all` (the A2 gate, stops at the first failure) and `restore`.
 *   avdctl power-read | power-on | identity | init | fw-load [path] | mcpu-start | start-cmd | restore | all [fw path]
 *   avdctl decode <fp.bin> <patches.tsv> <bitstream.bin> <out.nv12> [options]       one H.264 IDR frame (needs the A2 gate passed in this boot)
 *   avdctl all-decode <fp.bin> <patches.tsv> <bitstream.bin> <out.nv12> [options]    A2 path, decode, restore (restore also after a failed decode)
 *   avdctl decode-seq <jobdir> <outdir> [options]      A4a: a sequence of frames with references (gen/a4_prep.py job: seq.txt + fNNN/)
 *   avdctl all-decode-seq <jobdir> <outdir> [options]  A2 path, decode-seq, restore
 *   options: --fw <path>  --ref <ref.nv12 | refdir>  --levels 2|3 (default 2)  --dva-base <hex>  --timeout-ms <n>  --no-dart-tunables  --dart-diag
 *   avdctl decode-vp9 <jobdir> <outdir> [options]      VP9: a sequence of frames (gen/vp9_prep.py job: seq.txt + fNNN/); the driver adapts the probabilities from the hardware counts
 *   avdctl all-decode-vp9 <jobdir> <outdir> [options]  A2 path, decode-vp9, restore
 *   decode-vp9 only: --frames N  --big-hdr (tile-header stores 4x)  --dump-counts (return the count buffer after every frame: outdir/fNNN.counts)  --poke off=val[/mask] (up to 4 diagnostic fp head edits, e.g. --poke 0x18=0/0xffff)  --keep-going
 *   avdctl decode-av1 <jobdir> <outdir> [options]      AV1: a sequence of frames (gen/av1_prep.py job: seq.txt + cdf_q*.bin + fNNN/); CDFs are adapted by the hardware, the driver only keeps the slots
 *   avdctl all-decode-av1 <jobdir> <outdir> [options]  A2 path, decode-av1, restore
 *   decode-av1 only: --frames N  --dump-cdf (return the frame's own CDF buffer after every frame: outdir/fNNN.cdf)  --big-work (ten unported work buffers 4x)  --poke off=val[/mask] (up to 4, head < 0x674)  --keep-going
 *   decode-seq only: --frames N (first N pictures)  --dump-ref (also read back each current reference store)  --zero-slot  --keep-going
 * Exit code 0 = every step passed (warnings allowed), 1 = a step failed or was refused, 2 = usage or the device cannot be opened. */
#define _CRT_SECURE_NO_WARNINGS 1
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../core/avd_ioctl.h"
#include "avd_job.h"
#include "avd_v9_job.h"
#include "avd_a1_job.h"

#define DEFAULT_FW "C:\\avd\\avdM3.bin"

static const char *StatusName(unsigned s)
{
    static const char *n[] = {"OK", "ORDER", "POWER", "TIMEOUT", "IDENT", "FW", "VERIFY", "REPLY", "IO", "GUARD", "INPUT", "ALLOC", "DART"};
    return s < sizeof(n) / sizeof(n[0]) ? n[s] : "?";
}

static const char *StateName(unsigned s)
{
    static const char *n[] = {"NEW", "SEEN_OFF", "POWERED", "IDENT", "INIT", "FW", "M3_UP", "STARTED"};
    return s < sizeof(n) / sizeof(n[0]) ? n[s] : "?";
}

static const struct { unsigned long long pa; const char *name; } Names[] = {
    {0x23806001b0ull, "PMGR FAB1_SOC PS word (target 3:0, actual 7:4)"},
    {0x23806001d8ull, "PMGR AVD_SYS PS word (target 3:0, actual 7:4)"},
    {0x2388090004ull, "DKEY_CFG"},
    {0x2309100000ull, "AVD version (expect 0x00040020)"},
    {0x2309104114ull, "default version register"},
    {0x2309002014ull, "ADS status (mask 0x3807f0, DRM 0x780000)"},
    {0x2309002044ull, "ADS RTC lo"}, {0x2309002048ull, "ADS RTC hi"},
    {0x2309400014ull, "WRAPCTRL IDLE"}, {0x2309400018ull, "WRAPCTRL CLOCKGATEENABLE"}, {0x2309400050ull, "WRAPCTRL global-time idle"},
    {0x23090a8008ull, "MCPU control (1 run, 0xe halt)"}, {0x23090a8010ull, "int enable bank A"}, {0x23090a8048ull, "int enable bank B"},
    {0x23090a804cull, "int status clear"},
    {0x23090a8050ull, "inbox0 (bit16 full)"}, {0x23090a8054ull, "inbox0 data (doorbell)"},
    {0x23090a805cull, "outbox (bit17 empty)"}, {0x23090a8064ull, "outbox data"},
    {0x23090a8068ull, "inbox1"}, {0x23090a8074ull, "other mailbox enable"},
    {0x23090a8090ull, "M3 ready flag (1 = firmware up)"}, {0x23090a8098ull, "halt aux"},
    {0x2309080000ull, "code SRAM word 0 (blob: 0x10012000)"}, {0x2309080004ull, "code SRAM word 1 (blob: 0x00000275)"},
    {0x2309100008ull, "AVD_MCTLCONFIG_MODE"},
    {0x2309020200ull, "dart-avd0 PROTECT"}, {0x2309020c00ull, "dart-avd0 ENABLE_STREAMS"},
    {0x2309021000ull, "dart-avd0 TCR sid0"}, {0x2309021004ull, "dart-avd0 TCR sid1"}, {0x2309021008ull, "dart-avd0 TCR sid2"},
    {0x2309021400ull, "dart-avd0 TTBR sid0"},
    {0x2309070000ull, "PIODMA CFG"}, {0x2309070024ull, "PIODMA piord lo"}, {0x23090700f0ull, "PIODMA piord hi"},
    {0x2308000000ull, "AXI2AF flow ctrl up 0"}, {0x2308000030ull, "AXI2AF flow ctrl down 0"},
    {0x2309096cf8ull, "command ring slot 0"}, {0x2309097058ull, "ConfigureDMA block"},
};

static const char *InfoName(unsigned id)
{
    switch (id) {
    case AVD_INFO_EXPECTED: return "expected value of the line above";
    case AVD_INFO_ATTEMPTS: return "polls used by the last wait";
    case AVD_INFO_TUN_WRITTEN: return "tunables written";
    case AVD_INFO_TUN_MISMATCH: return "read-back mismatches";
    case AVD_INFO_FW_WORDS: return "firmware words copied";
    case AVD_INFO_REPLY_OFF: return "reply offset (outbox data)";
    case AVD_INFO_REPLY_W0: return "reply word0";
    case AVD_INFO_REPLY_ACK: return "reply ack field (word0 bits 8:5)";
    case AVD_INFO_SRAM_WORD: return "data SRAM word (failed boot dump)";
    case AVD_INFO_TUN_VERIFIED: return "tunables verified";
    case AVD_INFO_DEC_STEP: return "decode sub-step reached";
    case AVD_INFO_DART_ERR: return "DART error/exception word (sub = register offset)";
    case AVD_INFO_REPLY_W: return "reply word (sub = index)";
    case AVD_INFO_DART_TUN: return "dart-avd0 tunable read-back mismatches";
    case AVD_INFO_POLL_US: return "microseconds waiting for the reply";
    case AVD_INFO_DART_PARAMS: return "dart-avd0 PARAMS (+0x8, bits 21:16 = input address bits)";
    case AVD_INFO_DART_TCR: return "dart-avd0 TCR written (bit 3 = 3-level walk)";
    default: return "?";
    }
}

static const char *RegName(unsigned long long pa)
{
    size_t i;
    for (i = 0; i < sizeof(Names) / sizeof(Names[0]); i++)
        if (Names[i].pa == pa)
            return Names[i].name;
    if (pa >= 0x2309094000ull && pa < 0x23090a6000ull)
        return "data SRAM";
    return "";
}

static void Dump(const char *cmd, const struct avd_result *r, double ms)
{
    unsigned i;
    printf("== %s: status %u %s, step %u, state %u %s, flags 0x%x%s%s%s%s, violations %u, %.1f ms\n", cmd, r->status, StatusName(r->status), r->step, r->state,
           StateName(r->state), r->flags, (r->flags & AVD_FL_RESTORED) ? " RESTORED" : "", (r->flags & AVD_FL_WARN) ? " WARN" : "",
           (r->flags & AVD_FL_POWERED_BY_US) ? " POWERED_BY_US" : "", (r->flags & AVD_FL_NO_RESTORE) ? " NOTHING_TO_RESTORE" : "", r->violations, ms);
    printf("   msg: %s\n", r->msg);
    for (i = 0; i < r->nlog && i < AVD_LOG_MAX; i++) {
        const struct avd_log_ent *e = &r->log[i];
        switch (e->kind) {
        case AVD_LK_READ: printf("   R  0x%010llx = 0x%08x  %s\n", e->pa, e->val, RegName(e->pa)); break;
        case AVD_LK_WRITE: printf("   W  0x%010llx = 0x%08x  %s\n", e->pa, e->val, RegName(e->pa)); break;
        case AVD_LK_MISMATCH: printf("   MISMATCH 0x%010llx read 0x%08x  %s\n", e->pa, e->val, RegName(e->pa)); break;
        default:
            if (e->pa >> 32)
                printf("   I  %-40s [0x%llx] 0x%08x (%u)\n", InfoName((unsigned)e->pa), e->pa >> 32, e->val, e->val);
            else
                printf("   I  %-40s 0x%08x (%u)\n", InfoName((unsigned)e->pa), e->val, e->val);
            break;
        }
    }
    if (r->dropped)
        printf("   (%u log entries did not fit)\n", r->dropped);
    fflush(stdout);
}

static int Call(HANDLE h, const char *name, DWORD code, const void *in, DWORD inLen, struct avd_result *r)
{
    DWORD got = 0;
    LARGE_INTEGER t0, t1, f;
    BOOL ok;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    ok = DeviceIoControl(h, code, (LPVOID)in, inLen, r, sizeof(*r), &got, NULL);
    QueryPerformanceCounter(&t1);
    if (!ok || got < sizeof(*r)) {
        printf("== %s: DeviceIoControl failed, GetLastError %lu, bytes %lu\n", name, GetLastError(), got);
        return 1;
    }
    Dump(name, r, 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart);
    return r->status == AVD_ST_OK ? 0 : 1;
}

static int FwLoad(HANDLE h, const char *path, struct avd_result *r)
{
    struct avd_fw_load_in in;
    size_t i, n = strlen(path);
    if (n == 0 || n >= AVD_FW_PATH_MAX) {
        printf("firmware path too long or empty\n");
        return 1;
    }
    memset(&in, 0, sizeof(in));
    for (i = 0; i < n; i++)
        in.path[i] = (unsigned char)path[i];
    return Call(h, "fw-load", IOCTL_AVD_FW_LOAD, &in, sizeof(in), r);
}


/* ---- A3 decode ---- */

static unsigned char *ReadAll(const char *path, unsigned *n)
{
    FILE *fh = fopen(path, "rb");
    unsigned char *b;
    long len;
    if (!fh) {
        printf("cannot open %s\n", path);
        return NULL;
    }
    fseek(fh, 0, SEEK_END);
    len = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    b = (unsigned char *)calloc(1, (size_t)len + 1);
    if (!b || fread(b, 1, (size_t)len, fh) != (size_t)len) {
        printf("cannot read %s\n", path);
        free(b);
        fclose(fh);
        return NULL;
    }
    fclose(fh);
    *n = (unsigned)len;
    return b;
}

static int Md5Hex(const unsigned char *d, size_t n, char out[33])
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hh = NULL;
    UCHAR dig[16];
    int i, rc = -1;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, NULL, 0) < 0)
        return -1;
    if (BCryptCreateHash(alg, &hh, NULL, 0, NULL, 0, 0) >= 0 && BCryptHashData(hh, (PUCHAR)d, (ULONG)n, 0) >= 0 && BCryptFinishHash(hh, dig, sizeof(dig), 0) >= 0) {
        for (i = 0; i < 16; i++)
            sprintf(out + 2 * i, "%02x", dig[i]);
        rc = 0;
    }
    if (hh)
        BCryptDestroyHash(hh);
    BCryptCloseAlgorithmProvider(alg, 0);
    return rc;
}

/* the picture without the stride padding: W*H luma bytes, then W*H/2 interleaved CbCr bytes */
static unsigned char *Crop(const struct avd_job_file *j, const unsigned char *nv, size_t *n)
{
    unsigned y;
    unsigned char *c = (unsigned char *)malloc((size_t)j->w * j->h * 3 / 2);
    if (!c)
        return NULL;
    for (y = 0; y < j->h; y++)
        memcpy(c + (size_t)y * j->w, nv + (size_t)y * j->stride_y, j->w);
    for (y = 0; y < j->h / 2; y++)
        memcpy(c + (size_t)j->w * j->h + (size_t)y * j->w, nv + (size_t)j->stride_y * j->h + (size_t)y * j->stride_c, j->w);
    *n = (size_t)j->w * j->h * 3 / 2;
    return c;
}

static void PrintTrace(const unsigned *m3_log, unsigned m3_log_idx)
{
    unsigned i;
    {
        unsigned nzl = 0;
        for (i = 0; i < AVD_M3_LOG_WORDS; i++)
            nzl += m3_log[i] != 0;
        if (nzl) {
            /* the firmware trace: tag words are 4 ASCII bytes (e.g. 'Deco', 'AvpD'), each record ends with 0x6e567746 'FwVn' */
            printf("   M3 trace (index 0x%x, last %u words, oldest first):", m3_log_idx, AVD_M3_LOG_WORDS);
            for (i = 0; i < AVD_M3_LOG_WORDS; i++) {
                unsigned v = m3_log[i], k, asc = 1;
                char t[5];
                for (k = 0; k < 4; k++) {
                    t[k] = (char)(v >> (8 * k));
                    asc &= t[k] >= 0x20 && t[k] < 0x7f;
                }
                t[4] = 0;
                if (i % 8 == 0)
                    printf("\n     ");
                if (asc)
                    printf(" '%s'    ", t);
                else
                    printf(" %08x", v);
            }
            printf("\n");
        }
    }
}

struct dec_opts {
    const char *fw, *ref;
    unsigned flags, timeout_ms, frames;
    unsigned long long dva_base;
    unsigned npoke, poke[3 * AVD_V9_POKES]; /* off, mask, value */
};

static int DecodeOnce(HANDLE h, const char *fppath, const char *tsvpath, const char *bspath, const char *outpath, const struct dec_opts *o)
{
    unsigned fpn = 0, bsn = 0, tsvn = 0, len = 0, i;
    unsigned char *fp = ReadAll(fppath, &fpn), *bs = ReadAll(bspath, &bsn), *tsv = ReadAll(tsvpath, &tsvn), *blob, *crop, *ref = NULL;
    static struct avd_job_file job;
    struct avd_dec_out *out;
    size_t outsz, cropn = 0;
    char err[200], md5[33];
    DWORD got = 0;
    LARGE_INTEGER t0, t1, f;
    BOOL ok;
    int rc = 1;
    unsigned refn = 0;

    if (!fp || !bs || !tsv)
        return 2;
    if (avd_job_parse((const char *)tsv, &job, err, sizeof(err)) != 0) {
        printf("%s: %s\n", tsvpath, err);
        return 2;
    }
    blob = (unsigned char *)avd_job_blob(&job, fp, fpn, bs, bsn, o->flags, o->dva_base, o->timeout_ms, &len);
    outsz = sizeof(*out) + job.out_bytes;
    out = (struct avd_dec_out *)calloc(1, outsz);
    if (!blob || !out)
        return 2;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    ok = DeviceIoControl(h, IOCTL_AVD_DECODE, blob, len, out, (DWORD)outsz, &got, NULL);
    QueryPerformanceCounter(&t1);
    if (!ok || got < sizeof(*out)) {
        printf("== decode: DeviceIoControl failed, GetLastError %lu, bytes %lu (input %u bytes, output buffer %zu bytes)\n", GetLastError(), got, len, outsz);
        return 1;
    }
    Dump("decode", &out->res, 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart);
    printf("   dart levels %u, page-table pages %u, M3 ctl 0x%x ready 0x%x inbox0 0x%08x outbox 0x%08x, DART exception word 0x%08x, outbox messages %u\n", out->dart_levels,
           out->tables, out->m3_ctl, out->m3_ready, out->inbox0, out->outbox, out->dart_exc, out->nmsg);
    printf("   command sent:");
    for (i = 0; i < 24; i++)
        printf("%s%08x", (i % 8) ? " " : "\n     ", out->cmd[i]);
    printf("\n   buffers (id: DVA / PA):");
    for (i = 0; i < AVD_BUF_COUNT; i++)
        if (out->dva[i])
            printf("%s%2u: 0x%011llx / 0x%011llx", (i % 2) ? "   " : "\n     ", i, out->dva[i], out->pa[i]);
    printf("\n");
    if (out->reply_valid) {
        printf("   frame-done record at 0x%x: type %u ack %u client %u codec %u, errStatus(word 6) 0x%x\n     ", out->reply_off, out->reply[0] & 0x1f, (out->reply[0] >> 5) & 0xf,
               out->reply[0] >> 22, (out->reply[0] >> 10) & 0xf, out->reply[6]);
        for (i = 0; i < AVD_REPLY_WORDS; i++)
            printf("%s%08x", (i && i % 8 == 0) ? "\n     " : (i ? " " : ""), out->reply[i]);
        printf("\n");
    }
    PrintTrace(out->m3_log, out->m3_log_idx);
    if (out->nv12_bytes >= job.out_bytes && job.out_bytes) {
        const unsigned char *nv = (const unsigned char *)(out + 1);
        unsigned nz = 0;
        FILE *fo;
        for (i = 0; i < job.out_bytes; i++)
            nz += nv[i] != 0;
        fo = fopen(outpath, "wb");
        if (fo) {
            fwrite(nv, 1, job.out_bytes, fo);
            fclose(fo);
        }
        printf("   output surface: %u bytes written to %s (%u non-zero)\n", job.out_bytes, outpath, nz);
        crop = Crop(&job, nv, &cropn);
        if (crop && Md5Hex(crop, cropn, md5) == 0) {
            printf("   md5 of the cropped %ux%u NV12: %s\n", job.w, job.h, md5);
            if (job.md5[0])
                printf("   reference md5:                  %s\n   RESULT: %s\n", job.md5, strcmp(md5, job.md5) == 0 ? "MD5 MATCH" : "MD5 MISMATCH");
            if (o->ref && (ref = ReadAll(o->ref, &refn)) != NULL && refn == cropn) {
                size_t k, first = (size_t)-1, bad = 0;
                for (k = 0; k < cropn; k++)
                    if (crop[k] != ref[k]) {
                        if (first == (size_t)-1)
                            first = k;
                        bad++;
                    }
                if (bad) {
                    size_t lumab = (size_t)job.w * job.h;
                    printf("   vs ref: %zu of %zu bytes differ, first at byte %zu (%s row %zu col %zu)\n", bad, cropn, first, first < lumab ? "luma" : "chroma",
                           first < lumab ? first / job.w : (first - lumab) / job.w, first < lumab ? first % job.w : (first - lumab) % job.w);
                } else {
                    printf("   vs ref: identical\n");
                }
            }
            if (md5[0] && job.md5[0])
                rc = strcmp(md5, job.md5) == 0 && out->res.status == AVD_ST_OK ? 0 : 1;
            else
                rc = out->res.status == AVD_ST_OK ? 0 : 1;
        }
        free(crop);
    } else {
        rc = 1;
    }
    if (out->res.status != AVD_ST_OK)
        rc = 1;
    return rc;
}

/* ---- A4a decode-seq ---- */

static unsigned char *CropDims(unsigned w, unsigned h, unsigned sy, unsigned sc, const unsigned char *nv, size_t *n)
{
    unsigned y;
    unsigned char *c = (unsigned char *)malloc((size_t)w * h * 3 / 2);
    if (!c)
        return NULL;
    for (y = 0; y < h; y++)
        memcpy(c + (size_t)y * w, nv + (size_t)y * sy, w);
    for (y = 0; y < h / 2; y++)
        memcpy(c + (size_t)w * h + (size_t)y * w, nv + (size_t)sy * h + (size_t)y * sc, w);
    *n = (size_t)w * h * 3 / 2;
    return c;
}

/* T2 open item 1: does the reference store hold the decoded picture uncompressed? Look for a luma stride (64-byte multiples) at which every
 * luma row of the store equals the cropped output, and check the chroma plane at the job's chroma offset (fp 0x114 addend) with the same stride. */
static void RefStoreVerdict(const struct avd_seq_file *q, const unsigned char *crop, const unsigned char *st, unsigned stn, unsigned chroma_off)
{
    unsigned s, y, ok;
    for (s = (q->w + 63) & ~63u; s <= 4 * q->w; s += 64) {
        if ((size_t)s * q->h > stn)
            break;
        for (ok = 1, y = 0; y < q->h && ok; y++)
            ok = !memcmp(st + (size_t)y * s, crop + (size_t)y * q->w, q->w);
        if (ok) {
            unsigned cok = (size_t)chroma_off + (size_t)s * (q->h / 2) <= stn;
            for (y = 0; y < q->h / 2 && cok; y++)
                cok = !memcmp(st + chroma_off + (size_t)y * s, crop + (size_t)q->w * q->h + (size_t)y * q->w, q->w);
            printf("     reference store: luma UNCOMPRESSED, stride %u; chroma at +0x%x %s\n", s, chroma_off, cok ? "UNCOMPRESSED (same stride)" : "does NOT match the output");
            return;
        }
    }
    {
        unsigned nz = 0, i;
        for (i = 0; i < stn; i++)
            nz += st[i] != 0;
        printf("     reference store: luma does NOT equal the output at any 64-byte stride (%u of %u bytes non-zero): compressed or another layout\n", nz, stn);
    }
}

static int DecodeSeq(HANDLE h, const char *jobdir, const char *outdir, const struct dec_opts *o)
{
    static struct avd_seq_file q;
    static struct avd_seq_frame_data fd[AVD_SEQ_FRAMES_MAX];
    char err[200], path[600], md5[33];
    unsigned char *t, *blob, *res;
    struct avd_seq_out *out;
    unsigned n, i, k, len = 0, tn = 0, match = 0, chroma_off = 0;
    size_t outsz;
    DWORD got = 0;
    LARGE_INTEGER t0, t1, f;
    BOOL ok;
    const char *refdir = o->ref ? o->ref : jobdir;

    snprintf(path, sizeof(path), "%s/seq.txt", jobdir);
    if (!(t = avd_job_slurp(path, &tn)) || avd_seq_parse((const char *)t, &q, err, sizeof(err)) != 0) {
        printf("%s: %s\n", path, t ? err : "cannot read");
        return 2;
    }
    free(t);
    n = o->frames && o->frames < q.nframes ? o->frames : q.nframes;
    for (i = 0; i < n; i++)
        if (avd_seq_load_frame(jobdir, &q.fr[i], &fd[i], err, sizeof(err)) != 0) {
            printf("frame %u (%s): %s\n", i, q.fr[i].dir, err);
            return 2;
        }
    for (i = 0; i < fd[0].pj.npatch; i++)
        if (fd[0].pj.patches[i].fp_off == 0x114)
            chroma_off = (unsigned)fd[0].pj.patches[i].addend;
    blob = (unsigned char *)avd_seq_blob(&q, fd, n, o->flags, o->dva_base, o->timeout_ms, &len);
    outsz = sizeof(*out) + (size_t)n * (q.out_bytes + ((o->flags & AVD_SEQ_F_DUMP_REF) ? q.ref_dump : 0));
    out = (struct avd_seq_out *)calloc(1, outsz);
    if (!blob || !out)
        return 2;
    printf("== decode-seq: %s, %u of %u frames, %ux%u, %u DPB slots, input %u bytes, flags 0x%x\n", jobdir, n, q.nframes, q.w, q.h, q.nslots, len, o->flags);
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    ok = DeviceIoControl(h, IOCTL_AVD_DECODE_SEQ, blob, len, out, (DWORD)outsz, &got, NULL);
    QueryPerformanceCounter(&t1);
    if (!ok || got < sizeof(*out)) {
        printf("== decode-seq: DeviceIoControl failed, GetLastError %lu, bytes %lu (input %u bytes, output buffer %zu bytes)\n", GetLastError(), got, len, outsz);
        return 1;
    }
    Dump("decode-seq", &out->res, 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart);
    printf("   frames done %u, first failed frame %d, dart levels %u, page-table pages %u, M3 ctl 0x%x ready 0x%x inbox0 0x%08x outbox 0x%08x, DART exception word 0x%08x\n",
           out->nframes_done, (int)out->failed_frame, out->dart_levels, out->tables, out->m3_ctl, out->m3_ready, out->inbox0, out->outbox, out->dart_exc);
    printf("   command of frame 0:");
    for (i = 0; i < 24; i++)
        printf("%s%08x", (i % 8) ? " " : "\n     ", out->cmd0[i]);
    printf("\n   buffers (id: DVA / PA):");
    for (i = 0, k = 0; i < AVD_SEQ_BUF_COUNT; i++)
        if (out->dva[i])
            printf("%s%2u: 0x%011llx / 0x%011llx", (k++ % 2) ? "   " : "\n     ", i, out->dva[i], out->pa[i]);
    printf("\n");
    PrintTrace(out->m3_log, out->m3_log_idx);
    CreateDirectoryA(outdir, NULL);
    res = (unsigned char *)(out + 1);
    for (k = 0; k < n; k++) {
        const struct avd_seq_fres *r = &out->fr[k];
        const struct avd_seq_frame_file *ff = &q.fr[k];
        unsigned char *crop, *ref;
        size_t cropn = 0;
        unsigned refn = 0, j;
        FILE *fo;
        printf("   frame %2u %s %-2s poc %3u slot %u refs", k, ff->dir, ff->types, ff->poc, ff->cur_slot);
        for (j = 0; j < ff->nref; j++)
            printf("%s%u", j ? "," : " ", ff->ref_slot[j]);
        if (!ff->nref)
            printf(" -");
        if (k >= out->nframes_done) {
            printf(": not decoded (status %u)\n", r->status);
            continue;
        }
        printf(": ack %u errStatus 0x%x seq %u ring %u wait %u us", r->ack, r->reply[6], r->seq, r->ring, r->poll_us);
        snprintf(path, sizeof(path), "%s/%s.nv12", outdir, ff->dir);
        if ((fo = fopen(path, "wb")) != NULL) {
            fwrite(res + (size_t)k * out->bytes_per_frame, 1, q.out_bytes, fo);
            fclose(fo);
        }
        crop = CropDims(q.w, q.h, q.stride_y, q.stride_c, res + (size_t)k * out->bytes_per_frame, &cropn);
        if (!crop || Md5Hex(crop, cropn, md5) != 0) {
            printf(" (md5 failed)\n");
            free(crop);
            continue;
        }
        printf(" md5 %s %s\n", md5, ff->md5[0] ? (strcmp(md5, ff->md5) ? "MISMATCH" : "MATCH") : "(no reference md5)");
        if (ff->md5[0] && !strcmp(md5, ff->md5) && r->ack < 2)
            match++;
        if (r->ack >= 2 || r->reply[6]) {
            printf("     reply:");
            for (j = 0; j < AVD_REPLY_WORDS; j++)
                printf(" %08x", r->reply[j]);
            printf("\n");
        }
        snprintf(path, sizeof(path), "%s/%s/ref.nv12", refdir, ff->dir);
        if ((ref = avd_job_slurp(path, &refn)) != NULL && refn == cropn && strcmp(md5, ff->md5)) {
            size_t b, first = (size_t)-1, bad = 0, lumab = (size_t)q.w * q.h;
            for (b = 0; b < cropn; b++)
                if (crop[b] != ref[b]) {
                    if (first == (size_t)-1)
                        first = b;
                    bad++;
                }
            printf("     vs %s: %zu of %zu bytes differ (luma %s), first at %s row %zu col %zu\n", path, bad, cropn, bad && first < lumab ? "yes" : "no",
                   first < lumab ? "luma" : "chroma", first < lumab ? first / q.w : (first - lumab) / q.w, first < lumab ? first % q.w : (first - lumab) % q.w);
        }
        free(ref);
        if (o->flags & AVD_SEQ_F_DUMP_REF) {
            const unsigned char *st = res + (size_t)k * out->bytes_per_frame + q.out_bytes;
            snprintf(path, sizeof(path), "%s/%s.refstore.bin", outdir, ff->dir);
            if ((fo = fopen(path, "wb")) != NULL) {
                fwrite(st, 1, q.ref_dump, fo);
                fclose(fo);
            }
            RefStoreVerdict(&q, crop, st, q.ref_dump, chroma_off);
        }
        free(crop);
    }
    printf("   SEQ RESULT: %u of %u frames MD5 MATCH%s\n", match, n, match == n && out->res.status == AVD_ST_OK ? " (all)" : "");
    return match == n && out->res.status == AVD_ST_OK ? 0 : 1;
}

/* ---- VP9 decode-vp9 ---- */

static int Vp9Entry(const char *what, unsigned idx, const char *md5want, const unsigned char *nv, const struct v9_seq_file *q, const char *refpath, unsigned *match)
{
    unsigned char *crop, *ref = NULL;
    size_t cropn = 0;
    unsigned refn = 0;
    char md5[33];
    crop = CropDims(q->w, q->h, q->stride_y, q->stride_c, nv, &cropn);
    if (!crop || Md5Hex(crop, cropn, md5) != 0) {
        printf(" (md5 failed)\n");
        free(crop);
        return 1;
    }
    printf(" md5 %s %s\n", md5, md5want[0] ? (strcmp(md5, md5want) ? "MISMATCH" : "MATCH") : "(hidden frame, no reference md5)");
    if (md5want[0] && !strcmp(md5, md5want))
        (*match)++;
    if (md5want[0] && strcmp(md5, md5want) && refpath && (ref = avd_job_slurp(refpath, &refn)) != NULL && refn == cropn) {
        size_t b, first = (size_t)-1, bad = 0, lumab = (size_t)q->w * q->h;
        for (b = 0; b < cropn; b++)
            if (crop[b] != ref[b]) {
                if (first == (size_t)-1)
                    first = b;
                bad++;
            }
        printf("     vs %s: %zu of %zu bytes differ, first at %s row %zu col %zu\n", refpath, bad, cropn, first < lumab ? "luma" : "chroma",
               first < lumab ? first / q->w : (first - lumab) / q->w, first < lumab ? first % q->w : (first - lumab) % q->w);
    }
    (void)what; (void)idx;
    free(ref);
    free(crop);
    return 0;
}

static int DecodeVp9(HANDLE h, const char *jobdir, const char *outdir, const struct dec_opts *o)
{
    static struct v9_seq_file q;
    static struct v9_frame_data fd[AVD_V9_FRAMES_MAX];
    char err[200], path[600];
    unsigned char *t, *blob, *res;
    struct avd_seq_out *out;
    unsigned n, i, k, len = 0, tn = 0, match = 0, want = 0, cdump = (o->flags & AVD_V9_F_DUMP_COUNTS) ? AVD_V9_COUNTS_BYTES : 0;
    size_t outsz;
    DWORD got = 0;
    LARGE_INTEGER t0, t1, f;
    BOOL ok;
    const char *refdir = o->ref ? o->ref : jobdir;

    snprintf(path, sizeof(path), "%s/seq.txt", jobdir);
    if (!(t = avd_job_slurp(path, &tn)) || v9_seq_parse((const char *)t, &q, err, sizeof(err)) != 0) {
        printf("%s: %s\n", path, t ? err : "cannot read");
        return 2;
    }
    free(t);
    n = o->frames && o->frames < q.nframes ? o->frames : q.nframes;
    for (i = 0; i < n; i++)
        if (v9_load_frame(jobdir, &q.fr[i], &fd[i], err, sizeof(err)) != 0) {
            printf("frame %u (%s): %s\n", i, q.fr[i].dir, err);
            return 2;
        }
    blob = (unsigned char *)v9_blob(&q, fd, n, o->flags, o->dva_base, o->timeout_ms, o->npoke, o->poke, &len);
    outsz = sizeof(*out) + (size_t)n * (q.out_bytes + cdump);
    out = (struct avd_seq_out *)calloc(1, outsz);
    if (!blob || !out)
        return 2;
    printf("== decode-vp9: %s, %u of %u frames, %ux%u, %u picture slots, input %u bytes, flags 0x%x, %u poke(s)\n", jobdir, n, q.nframes, q.w, q.h, q.nslots, len, o->flags, o->npoke);
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    ok = DeviceIoControl(h, IOCTL_AVD_DECODE_VP9, blob, len, out, (DWORD)outsz, &got, NULL);
    QueryPerformanceCounter(&t1);
    if (!ok || got < sizeof(*out)) {
        printf("== decode-vp9: DeviceIoControl failed, GetLastError %lu, bytes %lu (input %u bytes, output buffer %zu bytes)\n", GetLastError(), got, len, outsz);
        return 1;
    }
    Dump("decode-vp9", &out->res, 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart);
    printf("   frames done %u, first failed frame %d, dart levels %u, page-table pages %u, M3 ctl 0x%x ready 0x%x inbox0 0x%08x outbox 0x%08x, DART exception word 0x%08x\n",
           out->nframes_done, (int)out->failed_frame, out->dart_levels, out->tables, out->m3_ctl, out->m3_ready, out->inbox0, out->outbox, out->dart_exc);
    printf("   command of frame 0:");
    for (i = 0; i < 24; i++)
        printf("%s%08x", (i % 8) ? " " : "\n     ", out->cmd0[i]);
    printf("\n   buffers (id: DVA / PA):");
    for (i = 0, k = 0; i < AVD_SEQ_BUF_COUNT; i++)
        if (out->dva[i])
            printf("%s%2u: 0x%011llx / 0x%011llx", (k++ % 2) ? "   " : "\n     ", i, out->dva[i], out->pa[i]);
    printf("\n");
    PrintTrace(out->m3_log, out->m3_log_idx);
    CreateDirectoryA(outdir, NULL);
    res = (unsigned char *)(out + 1);
    for (k = 0; k < n; k++) {
        const struct avd_seq_fres *r = &out->fr[k];
        const struct v9_frame_file *ff = &q.fr[k];
        unsigned j;
        FILE *fo;
        printf("   frame %2u %s %-5s show %u adapt %u slot %u refs", k, ff->dir, ff->type, ff->show, ff->adapt, ff->cur_slot);
        for (j = 0; j < ff->nref; j++)
            printf("%s%u", j ? "," : " ", ff->ref_slot[j]);
        if (!ff->nref)
            printf(" -");
        if (k >= out->nframes_done) {
            printf(": not decoded (status %u)\n", r->status);
            continue;
        }
        printf(": ack %u errStatus 0x%x seq %u ring %u wait %u us", r->ack, r->reply[6], r->seq, r->ring, r->poll_us);
        snprintf(path, sizeof(path), "%s/%s.nv12", outdir, ff->dir);
        if ((fo = fopen(path, "wb")) != NULL) {
            fwrite(res + (size_t)k * out->bytes_per_frame, 1, q.out_bytes, fo);
            fclose(fo);
        }
        if (ff->md5[0])
            want++;
        snprintf(path, sizeof(path), "%s/%s/ref.nv12", refdir, ff->dir);
        Vp9Entry("frame", k, ff->md5, res + (size_t)k * out->bytes_per_frame, &q, path, &match);
        if (r->ack >= 2 || r->reply[6]) {
            printf("     reply:");
            for (j = 0; j < AVD_REPLY_WORDS; j++)
                printf(" %08x", r->reply[j]);
            printf("\n");
        }
        if (cdump) {
            const unsigned char *cb = res + (size_t)k * out->bytes_per_frame + q.out_bytes;
            char sum[400];
            snprintf(path, sizeof(path), "%s/%s.counts", outdir, ff->dir);
            if ((fo = fopen(path, "wb")) != NULL) {
                fwrite(cb, 1, cdump, fo);
                fclose(fo);
            }
            v9_counts_summary(cb, q.w, q.h, sum, sizeof(sum));
            printf("     counts: %s\n", sum);
        }
    }
    for (k = 0; k < q.nshow; k++) {
        const struct v9_show_file *s = &q.show[k];
        printf("   show_existing_frame %u: frame %u re-presented", s->idx, s->from);
        if (s->from >= out->nframes_done) {
            printf(": that frame was not decoded\n");
            if (s->md5[0])
                want++;
            continue;
        }
        if (s->md5[0])
            want++;
        Vp9Entry("show", s->idx, s->md5, res + (size_t)s->from * out->bytes_per_frame, &q, NULL, &match);
    }
    printf("   VP9 RESULT: %u of %u shown frames MD5 MATCH%s\n", match, want, match == want && out->res.status == AVD_ST_OK ? " (all)" : "");
    return match == want && out->res.status == AVD_ST_OK ? 0 : 1;
}

/* ---- AV1 decode-av1 ---- */

static int Av1Entry(unsigned idx, const char *md5want, const unsigned char *nv, const struct a1_seq_file *q, const char *refpath, unsigned *match)
{
    unsigned char *crop, *ref = NULL;
    size_t cropn = 0;
    unsigned refn = 0;
    char md5[33];
    crop = CropDims(q->w, q->h, q->stride, q->stride, nv, &cropn);
    if (!crop || Md5Hex(crop, cropn, md5) != 0) {
        printf(" (md5 failed)\n");
        free(crop);
        return 1;
    }
    printf(" md5 %s %s\n", md5, md5want[0] ? (strcmp(md5, md5want) ? "MISMATCH" : "MATCH") : "(hidden frame, no reference md5)");
    if (md5want[0] && !strcmp(md5, md5want))
        (*match)++;
    if (md5want[0] && strcmp(md5, md5want) && refpath && (ref = avd_job_slurp(refpath, &refn)) != NULL && refn == cropn) {
        size_t b, first = (size_t)-1, bad = 0, lumab = (size_t)q->w * q->h;
        for (b = 0; b < cropn; b++)
            if (crop[b] != ref[b]) {
                if (first == (size_t)-1)
                    first = b;
                bad++;
            }
        printf("     vs %s: %zu of %zu bytes differ, first at %s row %zu col %zu\n", refpath, bad, cropn, first < lumab ? "luma" : "chroma",
               first < lumab ? first / q->w : (first - lumab) / q->w, first < lumab ? first % q->w : (first - lumab) % q->w);
    }
    (void)idx;
    free(ref);
    free(crop);
    return 0;
}

static int DecodeAv1(HANDLE h, const char *jobdir, const char *outdir, const struct dec_opts *o)
{
    static struct a1_seq_file q;
    static struct a1_frame_data fd[AVD_A1_FRAMES_MAX];
    char err[200], path[600];
    unsigned char *t, *blob, *res, *cdfs;
    struct avd_seq_out *out;
    unsigned n, i, k, len = 0, tn = 0, match = 0, want = 0, cdump = (o->flags & AVD_A1_F_DUMP_CDF) ? AVD_A1_CDF : 0;
    size_t outsz;
    DWORD got = 0;
    LARGE_INTEGER t0, t1, f;
    BOOL ok;
    const char *refdir = o->ref ? o->ref : jobdir;

    snprintf(path, sizeof(path), "%s/seq.txt", jobdir);
    if (!(t = avd_job_slurp(path, &tn)) || a1_seq_parse((const char *)t, &q, err, sizeof(err)) != 0) {
        printf("%s: %s\n", path, t ? err : "cannot read");
        return 2;
    }
    free(t);
    if (!(cdfs = a1_load_cdfs(jobdir, err, sizeof(err)))) {
        printf("%s\n", err);
        return 2;
    }
    n = o->frames && o->frames < q.nframes ? o->frames : q.nframes;
    for (i = 0; i < n; i++)
        if (a1_load_frame(jobdir, &q.fr[i], &fd[i], err, sizeof(err)) != 0) {
            printf("frame %u (%s): %s\n", i, q.fr[i].dir, err);
            return 2;
        }
    blob = (unsigned char *)a1_blob(&q, fd, cdfs, n, o->flags, o->dva_base, o->timeout_ms, o->npoke, o->poke, &len);
    outsz = sizeof(*out) + (size_t)n * (q.out_bytes + cdump);
    out = (struct avd_seq_out *)calloc(1, outsz);
    if (!blob || !out)
        return 2;
    printf("== decode-av1: %s, %u of %u frames, %ux%u, %u pool slots, sb128 %u, input %u bytes, flags 0x%x, %u poke(s)\n", jobdir, n, q.nframes, q.w, q.h, q.npool, q.sb128, len,
           o->flags, o->npoke);
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    ok = DeviceIoControl(h, IOCTL_AVD_DECODE_AV1, blob, len, out, (DWORD)outsz, &got, NULL);
    QueryPerformanceCounter(&t1);
    if (!ok || got < sizeof(*out)) {
        printf("== decode-av1: DeviceIoControl failed, GetLastError %lu, bytes %lu (input %u bytes, output buffer %zu bytes)\n", GetLastError(), got, len, outsz);
        return 1;
    }
    Dump("decode-av1", &out->res, 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart);
    printf("   frames done %u, first failed frame %d, dart levels %u, page-table pages %u, M3 ctl 0x%x ready 0x%x inbox0 0x%08x outbox 0x%08x, DART exception word 0x%08x\n",
           out->nframes_done, (int)out->failed_frame, out->dart_levels, out->tables, out->m3_ctl, out->m3_ready, out->inbox0, out->outbox, out->dart_exc);
    printf("   command of frame 0:");
    for (i = 0; i < 24; i++)
        printf("%s%08x", (i % 8) ? " " : "\n     ", out->cmd0[i]);
    printf("\n   buffers (id: DVA / PA):");
    for (i = 0, k = 0; i < AVD_SEQ_BUF_COUNT; i++)
        if (out->dva[i])
            printf("%s%2u: 0x%011llx / 0x%011llx", (k++ % 2) ? "   " : "\n     ", i, out->dva[i], out->pa[i]);
    printf("\n");
    PrintTrace(out->m3_log, out->m3_log_idx);
    CreateDirectoryA(outdir, NULL);
    res = (unsigned char *)(out + 1);
    for (k = 0; k < n; k++) {
        const struct avd_seq_fres *r = &out->fr[k];
        const struct a1_frame_file *ff = &q.fr[k];
        unsigned j;
        FILE *fo;
        printf("   frame %2u %s %-6s show %u cdf-update %u pool %u", k, ff->dir, ff->type, ff->show, ff->cdf_update, ff->pool);
        if (k >= out->nframes_done) {
            printf(": not decoded (status %u)\n", r->status);
            continue;
        }
        printf(": ack %u errStatus 0x%x seq %u ring %u wait %u us", r->ack, r->reply[6], r->seq, r->ring, r->poll_us);
        snprintf(path, sizeof(path), "%s/%s.nv12", outdir, ff->dir);
        if ((fo = fopen(path, "wb")) != NULL) {
            fwrite(res + (size_t)k * out->bytes_per_frame, 1, q.out_bytes, fo);
            fclose(fo);
        }
        if (ff->md5[0])
            want++;
        snprintf(path, sizeof(path), "%s/%s/ref.nv12", refdir, ff->dir);
        Av1Entry(k, ff->md5, res + (size_t)k * out->bytes_per_frame, &q, path, &match);
        if (r->ack >= 2 || r->reply[6]) {
            printf("     reply:");
            for (j = 0; j < AVD_REPLY_WORDS; j++)
                printf(" %08x", r->reply[j]);
            printf("\n");
        }
        if (cdump) {
            const unsigned char *cb = res + (size_t)k * out->bytes_per_frame + q.out_bytes;
            unsigned nz = 0, bi = 0, bc = 0xffffffffu;
            snprintf(path, sizeof(path), "%s/%s.cdf", outdir, ff->dir);
            if ((fo = fopen(path, "wb")) != NULL) {
                fwrite(cb, 1, cdump, fo);
                fclose(fo);
            }
            for (j = 0; j < AVD_A1_CDF; j++)
                nz += cb[j] != 0;
            for (j = 0; j < 4; j++) {
                unsigned c = a1_cdf_changed(cb, cdfs + (size_t)j * AVD_A1_CDF);
                if (c < bc) { bc = c; bi = j; }
            }
            printf("     cdf: %u of %u bytes non-zero%s; closest default image q%u differs in %u of %u words (the hardware adapts the CDFs it loaded: 0 = copied unchanged, all words zero = nothing written, frame-end update %s)\n",
                   nz, AVD_A1_CDF, nz ? "" : " (the hardware wrote nothing there)", bi, bc, AVD_A1_CDF / 2, ff->cdf_update ? "on" : "off");
        }
    }
    for (k = 0; k < q.nshow; k++) {
        const struct a1_show_file *s = &q.show[k];
        printf("   show_existing_frame %u: frame %u re-presented", s->idx, s->from);
        if (s->md5[0])
            want++;
        if (s->from >= out->nframes_done) {
            printf(": that frame was not decoded\n");
            continue;
        }
        Av1Entry(s->idx, s->md5, res + (size_t)s->from * out->bytes_per_frame, &q, NULL, &match);
    }
    printf("   AV1 RESULT: %u of %u shown frames MD5 MATCH%s\n", match, want, match == want && out->res.status == AVD_ST_OK ? " (all)" : "");
    return match == want && out->res.status == AVD_ST_OK ? 0 : 1;
}

static int ParseOpts(int argc, char **argv, int from, struct dec_opts *o)
{
    int i;
    memset(o, 0, sizeof(*o));
    o->fw = DEFAULT_FW;
    for (i = from; i < argc; i++) {
        if (!strcmp(argv[i], "--fw") && i + 1 < argc) o->fw = argv[++i];
        else if (!strcmp(argv[i], "--ref") && i + 1 < argc) o->ref = argv[++i];
        else if (!strcmp(argv[i], "--levels") && i + 1 < argc) { int lv = atoi(argv[++i]); o->flags |= lv == 3 ? AVD_DEC_F_LEVELS3 : AVD_DEC_F_LEVELS2; }
        else if (!strcmp(argv[i], "--dva-base") && i + 1 < argc) o->dva_base = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--timeout-ms") && i + 1 < argc) o->timeout_ms = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--no-dart-tunables")) o->flags |= AVD_DEC_F_NO_TUNABLES;
        else if (!strcmp(argv[i], "--dart-diag")) o->flags |= AVD_DEC_F_DART_DIAG;
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) o->frames = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--dump-ref")) o->flags |= AVD_SEQ_F_DUMP_REF;
        else if (!strcmp(argv[i], "--zero-slot")) o->flags |= AVD_SEQ_F_ZERO_SLOT;
        else if (!strcmp(argv[i], "--keep-going")) o->flags |= AVD_SEQ_F_KEEP_GOING;
        else if (!strcmp(argv[i], "--dump-counts")) o->flags |= AVD_V9_F_DUMP_COUNTS;
        else if (!strcmp(argv[i], "--big-hdr")) o->flags |= AVD_V9_F_BIG_HDR;
        else if (!strcmp(argv[i], "--dump-cdf")) o->flags |= AVD_A1_F_DUMP_CDF;
        else if (!strcmp(argv[i], "--big-work")) o->flags |= AVD_A1_F_BIG_WORK;
        else if (!strcmp(argv[i], "--poke") && i + 1 < argc) {
            char *e, *a = argv[++i];
            unsigned long long off = strtoull(a, &e, 0), val, mask = 0xffffffffull;
            if (*e != '=' || o->npoke >= AVD_V9_POKES) { printf("bad --poke %s (off=val[/mask], at most %u)\n", a, AVD_V9_POKES); return -1; }
            val = strtoull(e + 1, &e, 0);
            if (*e == '/') mask = strtoull(e + 1, &e, 0);
            if (*e || off >= AVD_A1_HEAD || (off & 3)) { printf("bad --poke %s\n", a); return -1; }
            o->poke[3 * o->npoke] = (unsigned)off; o->poke[3 * o->npoke + 1] = (unsigned)mask; o->poke[3 * o->npoke + 2] = (unsigned)val; o->npoke++;
        }
        else { printf("unknown option %s\n", argv[i]); return -1; }
    }
    return 0;
}

static struct avd_result R;

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    const char *fw = argc > 2 ? argv[2] : DEFAULT_FW;
    HANDLE h;
    int rc = 0;

    if (!*cmd || !strcmp(cmd, "help") || !strcmp(cmd, "-h")) {
        printf("usage: avdctl power-read | power-on | identity | init | fw-load [path] | mcpu-start | start-cmd | restore | all [fw path]\n"
               "       avdctl decode <fp.bin> <patches.tsv> <bitstream.bin> <out.nv12> [--ref ref.nv12] [--levels 2|3, default 2] [--dva-base hex] [--timeout-ms n] [--no-dart-tunables] [--dart-diag]\n"
               "       avdctl all-decode <fp.bin> <patches.tsv> <bitstream.bin> <out.nv12> [--fw path] [same options]   (A2 path, decode, restore)\n"
               "       avdctl decode-seq <jobdir> <outdir> [--ref refdir] [--frames N] [--dump-ref] [--zero-slot] [--keep-going] [same options]   (A4a sequence)\n"
               "       avdctl all-decode-seq <jobdir> <outdir> [--fw path] [same options]   (A2 path, decode-seq, restore)\n"
               "       avdctl decode-vp9 <jobdir> <outdir> [--ref refdir] [--frames N] [--dump-counts] [--poke off=val[/mask]] [--big-hdr] [--keep-going] [same options]   (VP9 sequence)\n"
               "       avdctl all-decode-vp9 <jobdir> <outdir> [--fw path] [same options]   (A2 path, decode-vp9, restore)\n"
               "       avdctl decode-av1 <jobdir> <outdir> [--ref refdir] [--frames N] [--dump-cdf] [--big-work] [--poke off=val[/mask]] [--keep-going] [same options]   (AV1 sequence)\n"
               "       avdctl all-decode-av1 <jobdir> <outdir> [--fw path] [same options]   (A2 path, decode-av1, restore)\n"
               "       default firmware path %s; `all` stops at the first failing step (the driver has then restored the power words).\n", DEFAULT_FW);
        return 2;
    }
    if (!strcmp(cmd, "decode-vp9") || !strcmp(cmd, "all-decode-vp9")) {
        struct dec_opts o;
        if (argc < 4 || ParseOpts(argc, argv, 4, &o) != 0) {
            printf("usage: avdctl %s <jobdir> <outdir> [options]\n", cmd);
            return 2;
        }
        h = CreateFileA(AVD_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            printf("cannot open %s, GetLastError %lu (driver not installed, not started, or not run as administrator)\n", AVD_DEVICE_PATH, GetLastError());
            return 2;
        }
        if (!strcmp(cmd, "decode-vp9")) {
            rc = DecodeVp9(h, argv[2], argv[3], &o);
        } else {
            (rc = Call(h, "power-read", IOCTL_AVD_POWER_READ, NULL, 0, &R)) ||
            (rc = Call(h, "power-on", IOCTL_AVD_POWER_ON, NULL, 0, &R)) ||
            (rc = Call(h, "identity", IOCTL_AVD_IDENTITY, NULL, 0, &R)) ||
            (rc = Call(h, "init", IOCTL_AVD_INIT, NULL, 0, &R)) ||
            (rc = FwLoad(h, o.fw, &R)) ||
            (rc = Call(h, "mcpu-start", IOCTL_AVD_MCPU_START, NULL, 0, &R)) ||
            (rc = Call(h, "start-cmd", IOCTL_AVD_START_CMD, NULL, 0, &R));
            if (rc) {
                printf("ALL-DECODE-VP9: STOPPED before the decode (status %u %s); the driver restored the power words\n", R.status, StatusName(R.status));
            } else {
                rc = DecodeVp9(h, argv[2], argv[3], &o);
                Call(h, "restore", IOCTL_AVD_POWER_RESTORE, NULL, 0, &R);
                printf(rc ? "ALL-DECODE-VP9: not every frame matched (see above); power restored\n" : "ALL-DECODE-VP9: PASS (every frame md5 match); power restored\n");
            }
        }
        CloseHandle(h);
        return rc;
    }
    if (!strcmp(cmd, "decode-av1") || !strcmp(cmd, "all-decode-av1")) {
        struct dec_opts o;
        if (argc < 4 || ParseOpts(argc, argv, 4, &o) != 0) {
            printf("usage: avdctl %s <jobdir> <outdir> [options]\n", cmd);
            return 2;
        }
        h = CreateFileA(AVD_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            printf("cannot open %s, GetLastError %lu (driver not installed, not started, or not run as administrator)\n", AVD_DEVICE_PATH, GetLastError());
            return 2;
        }
        if (!strcmp(cmd, "decode-av1")) {
            rc = DecodeAv1(h, argv[2], argv[3], &o);
        } else {
            (rc = Call(h, "power-read", IOCTL_AVD_POWER_READ, NULL, 0, &R)) ||
            (rc = Call(h, "power-on", IOCTL_AVD_POWER_ON, NULL, 0, &R)) ||
            (rc = Call(h, "identity", IOCTL_AVD_IDENTITY, NULL, 0, &R)) ||
            (rc = Call(h, "init", IOCTL_AVD_INIT, NULL, 0, &R)) ||
            (rc = FwLoad(h, o.fw, &R)) ||
            (rc = Call(h, "mcpu-start", IOCTL_AVD_MCPU_START, NULL, 0, &R)) ||
            (rc = Call(h, "start-cmd", IOCTL_AVD_START_CMD, NULL, 0, &R));
            if (rc) {
                printf("ALL-DECODE-AV1: STOPPED before the decode (status %u %s); the driver restored the power words\n", R.status, StatusName(R.status));
            } else {
                rc = DecodeAv1(h, argv[2], argv[3], &o);
                Call(h, "restore", IOCTL_AVD_POWER_RESTORE, NULL, 0, &R);
                printf(rc ? "ALL-DECODE-AV1: not every frame matched (see above); power restored\n" : "ALL-DECODE-AV1: PASS (every frame md5 match); power restored\n");
            }
        }
        CloseHandle(h);
        return rc;
    }
    if (!strcmp(cmd, "decode-seq") || !strcmp(cmd, "all-decode-seq")) {
        struct dec_opts o;
        if (argc < 4 || ParseOpts(argc, argv, 4, &o) != 0) {
            printf("usage: avdctl %s <jobdir> <outdir> [options]\n", cmd);
            return 2;
        }
        h = CreateFileA(AVD_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            printf("cannot open %s, GetLastError %lu (driver not installed, not started, or not run as administrator)\n", AVD_DEVICE_PATH, GetLastError());
            return 2;
        }
        if (!strcmp(cmd, "decode-seq")) {
            rc = DecodeSeq(h, argv[2], argv[3], &o);
        } else {
            (rc = Call(h, "power-read", IOCTL_AVD_POWER_READ, NULL, 0, &R)) ||
            (rc = Call(h, "power-on", IOCTL_AVD_POWER_ON, NULL, 0, &R)) ||
            (rc = Call(h, "identity", IOCTL_AVD_IDENTITY, NULL, 0, &R)) ||
            (rc = Call(h, "init", IOCTL_AVD_INIT, NULL, 0, &R)) ||
            (rc = FwLoad(h, o.fw, &R)) ||
            (rc = Call(h, "mcpu-start", IOCTL_AVD_MCPU_START, NULL, 0, &R)) ||
            (rc = Call(h, "start-cmd", IOCTL_AVD_START_CMD, NULL, 0, &R));
            if (rc) {
                printf("ALL-DECODE-SEQ: STOPPED before the decode (status %u %s); the driver restored the power words\n", R.status, StatusName(R.status));
            } else {
                rc = DecodeSeq(h, argv[2], argv[3], &o);
                Call(h, "restore", IOCTL_AVD_POWER_RESTORE, NULL, 0, &R);
                printf(rc ? "ALL-DECODE-SEQ: not every frame matched (see above); power restored\n" : "ALL-DECODE-SEQ: PASS (every frame md5 match); power restored\n");
            }
        }
        CloseHandle(h);
        return rc;
    }
    if (!strcmp(cmd, "decode") || !strcmp(cmd, "all-decode")) {
        struct dec_opts o;
        if (argc < 6 || ParseOpts(argc, argv, 6, &o) != 0) {
            printf("usage: avdctl %s <fp.bin> <patches.tsv> <bitstream.bin> <out.nv12> [options]\n", cmd);
            return 2;
        }
        h = CreateFileA(AVD_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            printf("cannot open %s, GetLastError %lu (driver not installed, not started, or not run as administrator)\n", AVD_DEVICE_PATH, GetLastError());
            return 2;
        }
        if (!strcmp(cmd, "decode")) {
            rc = DecodeOnce(h, argv[2], argv[3], argv[4], argv[5], &o);
        } else {
            (rc = Call(h, "power-read", IOCTL_AVD_POWER_READ, NULL, 0, &R)) ||
            (rc = Call(h, "power-on", IOCTL_AVD_POWER_ON, NULL, 0, &R)) ||
            (rc = Call(h, "identity", IOCTL_AVD_IDENTITY, NULL, 0, &R)) ||
            (rc = Call(h, "init", IOCTL_AVD_INIT, NULL, 0, &R)) ||
            (rc = FwLoad(h, o.fw, &R)) ||
            (rc = Call(h, "mcpu-start", IOCTL_AVD_MCPU_START, NULL, 0, &R)) ||
            (rc = Call(h, "start-cmd", IOCTL_AVD_START_CMD, NULL, 0, &R));
            if (rc) {
                printf("ALL-DECODE: STOPPED before the decode (status %u %s); the driver restored the power words\n", R.status, StatusName(R.status));
            } else {
                rc = DecodeOnce(h, argv[2], argv[3], argv[4], argv[5], &o);
                Call(h, "restore", IOCTL_AVD_POWER_RESTORE, NULL, 0, &R);
                printf(rc ? "ALL-DECODE: decode did not pass (see above); power restored\n" : "ALL-DECODE: PASS (md5 match when the job carries one); power restored\n");
            }
        }
        CloseHandle(h);
        return rc;
    }
    h = CreateFileA(AVD_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("cannot open %s, GetLastError %lu (driver not installed, not started, or not run as administrator)\n", AVD_DEVICE_PATH, GetLastError());
        return 2;
    }
    if (!strcmp(cmd, "power-read")) rc = Call(h, cmd, IOCTL_AVD_POWER_READ, NULL, 0, &R);
    else if (!strcmp(cmd, "power-on")) rc = Call(h, cmd, IOCTL_AVD_POWER_ON, NULL, 0, &R);
    else if (!strcmp(cmd, "identity")) rc = Call(h, cmd, IOCTL_AVD_IDENTITY, NULL, 0, &R);
    else if (!strcmp(cmd, "init")) rc = Call(h, cmd, IOCTL_AVD_INIT, NULL, 0, &R);
    else if (!strcmp(cmd, "fw-load")) rc = FwLoad(h, fw, &R);
    else if (!strcmp(cmd, "mcpu-start")) rc = Call(h, cmd, IOCTL_AVD_MCPU_START, NULL, 0, &R);
    else if (!strcmp(cmd, "start-cmd")) rc = Call(h, cmd, IOCTL_AVD_START_CMD, NULL, 0, &R);
    else if (!strcmp(cmd, "restore")) rc = Call(h, cmd, IOCTL_AVD_POWER_RESTORE, NULL, 0, &R);
    else if (!strcmp(cmd, "all")) {
        (rc = Call(h, "power-read", IOCTL_AVD_POWER_READ, NULL, 0, &R)) ||
        (rc = Call(h, "power-on", IOCTL_AVD_POWER_ON, NULL, 0, &R)) ||
        (rc = Call(h, "identity", IOCTL_AVD_IDENTITY, NULL, 0, &R)) ||
        (rc = Call(h, "init", IOCTL_AVD_INIT, NULL, 0, &R)) ||
        (rc = FwLoad(h, fw, &R)) ||
        (rc = Call(h, "mcpu-start", IOCTL_AVD_MCPU_START, NULL, 0, &R)) ||
        (rc = Call(h, "start-cmd", IOCTL_AVD_START_CMD, NULL, 0, &R));
        printf(rc ? "ALL: STOPPED at the failing step above (status %u %s); the power words were restored by the driver\n"
                  : "ALL: A2 GATE PASSED (M3 ready and start-command round trip); run `avdctl restore` when done\n", R.status, StatusName(R.status));
    } else {
        printf("unknown command %s\n", cmd);
        rc = 2;
    }
    CloseHandle(h);
    return rc;
}
