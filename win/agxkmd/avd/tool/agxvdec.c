// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxvdec: one H.264 frame decoded by a USER-MODE node-1 job of agxkmd (AVD-WDDM.md B1 part 2): the path a D3D12 video decode queue takes, without the UMD.
 * It opens agxkmd's adapter, creates a device, a paging queue and a node-1 (VIDEO_DECODE) context, allocates every buffer of the A3 job as an ordinary
 * VidMm allocation (agx_alloc_priv BUFFER, CPU visible), maps each at a VidMm-chosen GPU VA, makes them resident, writes the fp with those GPU VAs (the
 * job's patch list resolved in user mode; the 15 FIFO patches skipped: the KMD owns the FIFOs), sends the job (agx_avd_abi.h 1b) as DMA buffer private
 * data with D3DKMTSubmitCommand, waits on a monitored fence signalled after it, then prints the status record and the md5 of the cropped NV12 output.
 *
 *   agxvdec <a3 job dir>          (fp.bin, patches.tsv, bitstream.bin as a3_prep.py writes them; the reference md5 is in patches.tsv)
 *   agxvdec <a3 job dir> --bad-va (the output field points 4 GiB past the output allocation: the KMD must refuse it, E_VA, nothing reaches the M3)
 * Exit: 0 md5 match (or --bad-va refused as expected), 1 mismatch / refused / timeout, 2 setup failure. No administrator rights needed. */
#define _CRT_SECURE_NO_WARNINGS 1
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <d3dkmthk.h>
#include "../agx_avd_abi.h"
#include "../core/avd_ioctl.h"
#include "avd_job.h"
#include "../../../agxumd/agx_submit_abi.h"

static D3DKMT_HANDLE g_ad, g_dev, g_pq, g_pq_sync, g_ctx;

static int find_adapter(void)
{
    D3DKMT_ENUMADAPTERS2 en;
    D3DKMT_ADAPTERINFO *ai;
    ULONG i;
    memset(&en, 0, sizeof(en));
    if (D3DKMTEnumAdapters2(&en) != 0 || en.NumAdapters == 0)
        return 0;
    ai = (D3DKMT_ADAPTERINFO *)calloc(en.NumAdapters, sizeof(*ai));
    en.pAdapters = ai;
    if (!ai || D3DKMTEnumAdapters2(&en) != 0)
        return 0;
    for (i = 0; i < en.NumAdapters; i++) {
        struct agx_avd_esc e;
        D3DKMT_ESCAPE x;
        memset(&e, 0, sizeof(e));
        e.magic = AGX_AVD_ESC_MAGIC;
        e.version = AGX_AVD_ESC_VERSION;
        e.op = AGX_AVD_ESC_OP_STATUS;
        e.nt_status = 0x7eadbeef;
        memset(&x, 0, sizeof(x));
        x.hAdapter = ai[i].hAdapter;
        x.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
        x.pPrivateDriverData = &e;
        x.PrivateDriverDataSize = (UINT)sizeof(e);
        /* the status escape needs no rights; node_on says node 1 is reported */
        if (!g_ad && D3DKMTEscape(&x) == 0 && e.nt_status != 0x7eadbeef && e.node_on) {
            g_ad = ai[i].hAdapter;
        } else {
            D3DKMT_CLOSEADAPTER c;
            c.hAdapter = ai[i].hAdapter;
            D3DKMTCloseAdapter(&c);
        }
    }
    free(ai);
    return g_ad != 0;
}

/* the KMD's node-1 view (escape STATUS, also after a failure): counters and, since B2 fix 2, "last refusal: fence N why W (...)" in msg */
static void print_kmd_status(const char *when)
{
    struct agx_avd_esc e;
    D3DKMT_ESCAPE x;
    NTSTATUS s;
    memset(&e, 0, sizeof(e));
    e.magic = AGX_AVD_ESC_MAGIC;
    e.version = AGX_AVD_ESC_VERSION;
    e.op = AGX_AVD_ESC_OP_STATUS;
    memset(&x, 0, sizeof(x));
    x.hAdapter = g_ad;
    x.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    x.pPrivateDriverData = &e;
    x.PrivateDriverDataSize = (UINT)sizeof(e);
    s = D3DKMTEscape(&x);
    printf("   kmd status (%s): escape 0x%08lx nt_status 0x%08lx; jobs %u nop %u refused %u preempts %u resets %u; fences submitted %u completed %u; power %u (on %u off %u fail %u)\n",
           when, (unsigned long)s, (unsigned long)e.nt_status, e.jobs_done, e.jobs_nop, e.jobs_refused, e.preempts, e.resets, e.q_submitted, e.q_completed, e.pw_state,
           e.pw_on_n, e.pw_off_n, e.pw_fail_n);
    printf("   kmd msg: %s\n", e.msg[0] ? e.msg : "(none)");
}

/* 0 = reached; otherwise the NTSTATUS of the wait call, or STATUS_TIMEOUT (0x102) after ms */
static NTSTATUS wait_fence_ms(D3DKMT_HANDLE sync, UINT64 value, DWORD ms)
{
    D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w;
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    NTSTATUS st;
    DWORD r;
    memset(&w, 0, sizeof(w));
    w.hDevice = g_dev;
    w.ObjectCount = 1;
    w.ObjectHandleArray = &sync;
    w.FenceValueArray = &value;
    w.hAsyncEvent = ev;
    if (!ev)
        return (NTSTATUS)0xC0000017L;
    st = D3DKMTWaitForSynchronizationObjectFromCpu(&w);
    if (st == 0) {
        r = WaitForSingleObject(ev, ms);
        st = r == WAIT_OBJECT_0 ? 0 : (NTSTATUS)0x102L;
    }
    CloseHandle(ev);
    return st;
}

static int wait_fence(D3DKMT_HANDLE sync, UINT64 value)
{
    NTSTATUS st = wait_fence_ms(sync, value, 10000);
    if (st != 0)
        printf("== paging fence %llu wait: NTSTATUS 0x%08lx\n", (unsigned long long)value, (unsigned long)st);
    return st == 0;
}

static void print_status_record(const struct agx_avd_status *s)
{
    printf("== status: magic %08x fence %u status %u why %u ack %u errStatus 0x%08x decode %u us seq %u cookie 0x%llx\n", s->magic, s->fence, s->status, s->why, s->ack,
           s->err_status, s->decode_us, s->seq, (unsigned long long)s->cookie);
    if (s->magic != AGX_AVD_STATUS_MAGIC)
        printf("   (no status record: the KMD did not write one; 0xeeeeeeee = untouched)\n");
    else if (s->why)
        printf("   refused, why %u (agx_avd_abi.h AGX_AVD_JOB_E_*)\n", s->why);
}

struct buf {
    D3DKMT_HANDLE h;
    UINT64 va, bytes;
};

/* one VidMm allocation of `bytes` (rounded to 64 KiB), mapped at a VidMm-chosen GPU VA and resident */
static int mkbuf(struct buf *b, UINT64 bytes)
{
    agx_alloc_priv pd;
    D3DDDI_ALLOCATIONINFO2 ai;
    D3DKMT_CREATEALLOCATION ca;
    D3DDDI_MAPGPUVIRTUALADDRESS mv;
    D3DDDI_MAKERESIDENT mr;
    NTSTATUS st;
    b->bytes = (bytes + 0xffff) & ~0xffffull;
    memset(&pd, 0, sizeof(pd));
    pd.size_bytes = b->bytes;
    pd.magic = AGX_ALLOC_MAGIC;
    pd.version = AGX_PRIV_VERSION;
    pd.kind = AGX_ALLOC_KIND_BUFFER;
    pd.flags = AGX_ALLOC_FLAG_CPU_VISIBLE;
    pd.layout = AGX_LAYOUT_LINEAR;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData = &pd;
    ai.PrivateDriverDataSize = (UINT)sizeof(pd);
    memset(&ca, 0, sizeof(ca));
    ca.hDevice = g_dev;
    ca.NumAllocations = 1;
    ca.pAllocationInfo2 = &ai;
    if ((st = D3DKMTCreateAllocation2(&ca)) != 0) {
        printf("== CreateAllocation2 (%llu bytes) failed: NTSTATUS 0x%08lx\n", (unsigned long long)b->bytes, (unsigned long)st);
        return 0;
    }
    b->h = ai.hAllocation;
    memset(&mv, 0, sizeof(mv));
    mv.hPagingQueue = g_pq;
    mv.hAllocation = b->h;
    mv.SizeInPages = b->bytes / 4096;
    mv.Protection.Write = 1;
    if ((st = D3DKMTMapGpuVirtualAddress(&mv)) != 0 && mv.VirtualAddress == 0) {
        printf("== MapGpuVirtualAddress failed: NTSTATUS 0x%08lx\n", (unsigned long)st);
        return 0;
    }
    b->va = mv.VirtualAddress;
    if (!wait_fence(g_pq_sync, mv.PagingFenceValue))
        return 0;
    memset(&mr, 0, sizeof(mr));
    mr.hPagingQueue = g_pq;
    mr.NumAllocations = 1;
    mr.AllocationList = &b->h;
    if ((st = D3DKMTMakeResident(&mr)) != 0 && mr.PagingFenceValue == 0) { /* STATUS_PENDING (0x103) with a fence is the normal answer */
        printf("== MakeResident failed: NTSTATUS 0x%08lx\n", (unsigned long)st);
        return 0;
    }
    if (mr.PagingFenceValue && !wait_fence(g_pq_sync, mr.PagingFenceValue))
        return 0;
    return 1;
}

static void *lock(struct buf *b)
{
    D3DKMT_LOCK2 l;
    memset(&l, 0, sizeof(l));
    l.hDevice = g_dev;
    l.hAllocation = b->h;
    {
        NTSTATUS st = D3DKMTLock2(&l);
        if (st != 0) {
            printf("== Lock2 failed: NTSTATUS 0x%08lx\n", (unsigned long)st);
            return NULL;
        }
    }
    return l.pData;
}

static void unlock(struct buf *b)
{
    D3DKMT_UNLOCK2 u;
    u.hDevice = g_dev;
    u.hAllocation = b->h;
    D3DKMTUnlock2(&u);
}

static unsigned char *slurp(const char *dir, const char *name, unsigned *n)
{
    char p[MAX_PATH];
    FILE *f;
    unsigned char *b;
    long len;
    snprintf(p, sizeof(p), "%s\\%s", dir, name);
    f = fopen(p, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (unsigned char *)calloc(1, (size_t)len + 1);
    if (b && fread(b, 1, (size_t)len, f) != (size_t)len) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *n = (unsigned)len;
    return b;
}

static void md5_hex(const unsigned char *d, ULONG n, char out[33])
{
    BCRYPT_ALG_HANDLE a;
    BCRYPT_HASH_HANDLE h;
    UCHAR dg[16];
    int i;
    out[0] = 0;
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_MD5_ALGORITHM, NULL, 0) != 0)
        return;
    if (BCryptCreateHash(a, &h, NULL, 0, NULL, 0, 0) == 0) {
        BCryptHashData(h, (PUCHAR)d, n, 0);
        BCryptFinishHash(h, dg, 16, 0);
        BCryptDestroyHash(h);
        for (i = 0; i < 16; i++)
            sprintf(out + 2 * i, "%02x", dg[i]);
    }
    BCryptCloseAlgorithmProvider(a, 0);
}

static void put32(unsigned char *p, UINT v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24); }
static void put64(unsigned char *p, UINT64 v) { put32(p, (UINT)v); put32(p + 4, (UINT)(v >> 32)); }

int main(int argc, char **argv)
{
    static struct avd_job_file job;
    static struct buf b[AVD_BUF_COUNT];
    struct buf st, dma;
    unsigned fpn, bsn, tsvn, i, ns, nw, len;
    unsigned char *fp, *bs, *tsv, *priv, *cr;
    char err[160], md5[33];
    int bad_va = argc > 2 && strcmp(argv[2], "--bad-va") == 0, rc = 1;
    UINT64 sz[AVD_BUF_COUNT];
    D3DKMT_HANDLE fence;
    NTSTATUS nst;
    if (argc < 2) {
        printf("usage: agxvdec <a3 job dir> [--bad-va]\n");
        return 2;
    }
    fp = slurp(argv[1], "fp.bin", &fpn);
    bs = slurp(argv[1], "bitstream.bin", &bsn);
    tsv = slurp(argv[1], "patches.tsv", &tsvn);
    if (!fp || !bs || !tsv || fpn > AVD_FP_MAX || avd_job_parse((const char *)tsv, &job, err, sizeof(err)) != 0) {
        printf("== job %s unreadable\n", argv[1]);
        return 2;
    }
    if (!find_adapter()) {
        printf("== no adapter with agxkmd node 1\n");
        return 2;
    }
    {
        D3DKMT_CREATEDEVICE cd;
        D3DKMT_CREATEPAGINGQUEUE pq;
        D3DKMT_CREATECONTEXTVIRTUAL cc;
        memset(&cd, 0, sizeof(cd));
        cd.hAdapter = g_ad;
        if ((nst = D3DKMTCreateDevice(&cd)) != 0) {
            printf("== CreateDevice failed: NTSTATUS 0x%08lx\n", (unsigned long)nst);
            return 2;
        }
        g_dev = cd.hDevice;
        memset(&pq, 0, sizeof(pq));
        pq.hDevice = g_dev;
        pq.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
        if ((nst = D3DKMTCreatePagingQueue(&pq)) != 0) {
            printf("== CreatePagingQueue failed: NTSTATUS 0x%08lx\n", (unsigned long)nst);
            return 2;
        }
        g_pq = pq.hPagingQueue;
        g_pq_sync = pq.hSyncObject;
        memset(&cc, 0, sizeof(cc));
        cc.hDevice = g_dev;
        cc.NodeOrdinal = 1; /* AGX_AVD_NODE: VIDEO_DECODE */
        cc.EngineAffinity = 1;
        cc.ClientHint = D3DKMT_CLIENTHINT_DX12;
        if ((nst = D3DKMTCreateContextVirtual(&cc)) != 0) {   /* AVD.md "B2 fix": 0xc000000d with a KMD whose QAI 15 says one node */
            printf("== CreateContextVirtual on node 1 failed: NTSTATUS 0x%08lx\n", (unsigned long)nst);
            return 2;
        }
        g_ctx = cc.hContext;
    }
    print_kmd_status("node-1 context created");
    /* the buffers: bitstream + every A3 buffer except the fp and the FIFOs, a status page, the (unused) DMA buffer */
    for (i = 1; i < AVD_BUF_FIFO0; i++) {
        sz[i] = i == AVD_BUF_BITSTREAM ? (UINT64)bsn + AVD_BS_PAD : job.buf_size[i];
        if (sz[i] && !mkbuf(&b[i], sz[i]))
            return 2;
    }
    if (!mkbuf(&st, 0x10000) || !mkbuf(&dma, 0x10000))
        return 2;
    {
        unsigned char *p = (unsigned char *)lock(&b[AVD_BUF_BITSTREAM]);
        if (!p)
            return 2;
        memset(p, 0, (size_t)b[AVD_BUF_BITSTREAM].bytes);
        memcpy(p, bs, bsn);
        unlock(&b[AVD_BUF_BITSTREAM]);
        if (!(p = (unsigned char *)lock(&b[AVD_BUF_OUT])))
            return 2;
        memset(p, 0, (size_t)b[AVD_BUF_OUT].bytes);
        unlock(&b[AVD_BUF_OUT]);
        if (!(p = (unsigned char *)lock(&st)))
            return 2;
        memset(p, 0xee, 64);
        unlock(&st);
    }
    for (i = 1; i < AVD_BUF_FIFO0; i++)
        if (b[i].va)
            printf("   buffer %2u: va 0x%llx, %llu bytes\n", i, (unsigned long long)b[i].va, (unsigned long long)b[i].bytes);
    /* the fp with the process's GPU VAs */
    {
        unsigned char *f = (unsigned char *)calloc(1, AVD_FP_MAX);
        memcpy(f, fp, fpn);
        for (i = 0; i < job.npatch; i++)
            if (job.patches[i].buf < AVD_BUF_FIFO0) {
                UINT64 va = b[job.patches[i].buf].va + (bad_va && job.patches[i].buf == AVD_BUF_OUT ? 0x100000000ull : 0);
                const struct avd_patch *pt = &job.patches[i];
                UINT64 v = ((va + pt->addend) & pt->mask) >> pt->shift;
                UINT bf = pt->bitfield, sh = 0, field, m;
                while (!((bf >> sh) & 1u))
                    sh++;
                v <<= sh;
                m = pt->size == 4 ? bf : (bf & 0xffffu);
                field = pt->size == 4 ? (UINT)(f[pt->fp_off] | f[pt->fp_off + 1] << 8 | f[pt->fp_off + 2] << 16 | (UINT)f[pt->fp_off + 3] << 24) : (UINT)(f[pt->fp_off] | f[pt->fp_off + 1] << 8);
                field = (field & ~m) | ((UINT)v & m);
                f[pt->fp_off] = (unsigned char)field;
                f[pt->fp_off + 1] = (unsigned char)(field >> 8);
                if (pt->size == 4) {
                    f[pt->fp_off + 2] = (unsigned char)(field >> 16);
                    f[pt->fp_off + 3] = (unsigned char)(field >> 24);
                }
            }
        ns = f[0x1a] | f[0x1b] << 8;
        nw = f[0x1c] | f[0x1d] << 8;
        len = AGX_AVD_H264_BYTES(1, ns, nw);
        priv = (unsigned char *)calloc(1, len);
        put32(priv, AGX_AVD_JOB_MAGIC);
        put32(priv + 4, AGX_AVD_JOB_VERSION);
        put32(priv + 8, len);
        put32(priv + 12, AGX_AVD_CODEC_H264);
        put32(priv + 32, AGX_AVD_H264_HEAD);
        put32(priv + 36, ns);
        put32(priv + 40, nw);
        put32(priv + 44, 1);
        put64(priv + 48, b[AVD_BUF_BITSTREAM].va);
        put32(priv + 56, bsn);
        put64(priv + 64, st.va);
        put64(priv + 72, 0x1234abcdull);
        put64(priv + 96, b[AVD_BUF_OUT].va); /* the CPU reads the output back: invalidate after the frame */
        put32(priv + 104, (UINT)b[AVD_BUF_OUT].bytes);
        put32(priv + 108, AGX_AVD_RANGE_AFTER);
        memcpy(priv + 112, f, AGX_AVD_H264_HEAD + ns * AGX_AVD_H264_SLICE);
        memcpy(priv + 112 + AGX_AVD_H264_HEAD + ns * AGX_AVD_H264_SLICE, f + AGX_AVD_H264_WU_BASE, nw * AGX_AVD_H264_WU);
        free(f);
    }
    {
        D3DKMT_CREATESYNCHRONIZATIONOBJECT2 cs;
        D3DKMT_SUBMITCOMMAND sc;
        D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 sg;
        UINT64 one = 1;
        memset(&cs, 0, sizeof(cs));
        cs.hDevice = g_dev;
        cs.Info.Type = D3DDDI_MONITORED_FENCE;
        if ((nst = D3DKMTCreateSynchronizationObject2(&cs)) != 0) {
            printf("== monitored fence failed: NTSTATUS 0x%08lx\n", (unsigned long)nst);
            return 2;
        }
        fence = cs.hSyncObject;
        memset(&sc, 0, sizeof(sc));
        sc.Commands = dma.va;
        sc.CommandLength = 0x1000;
        sc.BroadcastContextCount = 1;
        sc.BroadcastContext[0] = g_ctx;
        sc.pPrivateDriverData = priv;
        sc.PrivateDriverDataSize = len;
        if ((nst = D3DKMTSubmitCommand(&sc)) != 0) {
            printf("== SubmitCommand on node 1 failed (private data %u bytes): NTSTATUS 0x%08lx\n", len, (unsigned long)nst);
            return 2;
        }
        memset(&sg, 0, sizeof(sg));
        sg.ObjectCount = 1;
        sg.ObjectHandleArray = &fence;
        sg.BroadcastContextCount = 1;
        sg.BroadcastContextArray = &g_ctx;
        sg.FenceValue = one;
        if ((nst = D3DKMTSignalSynchronizationObjectFromGpu2(&sg)) != 0) {
            printf("== SignalSynchronizationObjectFromGpu2 on the node-1 context failed: NTSTATUS 0x%08lx\n", (unsigned long)nst);
            print_kmd_status("after the failed signal");
            return 2;
        }
        /* a cold AVD power-on takes seconds (B2 fix 2: the KMD starts it at context creation); 20 s covers it plus one resubmission */
        if ((nst = wait_fence_ms(fence, 1, 20000)) != 0) {
            const struct agx_avd_status *s = (const struct agx_avd_status *)lock(&st);
            printf("== fence wait failed: NTSTATUS 0x%08lx (0x102 = 20 s timeout)\n", (unsigned long)nst);
            if (s) {
                print_status_record(s);
                unlock(&st);
            } else {
                printf("   status page could not be locked\n");
            }
            print_kmd_status("after the failed wait");
            return 2;
        }
    }
    {
        const struct agx_avd_status *s = (const struct agx_avd_status *)lock(&st);
        unsigned char *out;
        unsigned y, w = job.w, h = job.h, sy = job.stride_y, sc = job.stride_c ? job.stride_c : job.stride_y;
        if (!s)
            return 2;
        print_status_record(s);
        if (s->magic != AGX_AVD_STATUS_MAGIC || s->status > AGX_AVD_ST_OK_INFO)
            print_kmd_status("after the job");
        if (bad_va) {
            rc = (s->magic == AGX_AVD_STATUS_MAGIC && s->status == AGX_AVD_ST_REFUSED && s->why == AGX_AVD_JOB_E_VA) ? 0 : 1;
            printf("== %s: the job with an output VA outside its allocation was %s\n", rc ? "FAIL" : "PASS", rc ? "not refused as E_VA" : "refused (E_VA)");
            unlock(&st);
            return rc;
        }
        rc = s->magic == AGX_AVD_STATUS_MAGIC && s->status <= AGX_AVD_ST_OK_INFO ? 0 : 1;
        unlock(&st);
        out = (unsigned char *)lock(&b[AVD_BUF_OUT]);
        if (!out)
            return 2;
        cr = (unsigned char *)malloc((size_t)w * h * 3 / 2);
        for (y = 0; y < h; y++)
            memcpy(cr + (size_t)y * w, out + (size_t)y * sy, w);
        for (y = 0; y < h / 2; y++)
            memcpy(cr + (size_t)w * h + (size_t)y * w, out + (size_t)sy * h + (size_t)y * sc, w);
        unlock(&b[AVD_BUF_OUT]);
        md5_hex(cr, w * h * 3 / 2, md5);
        printf("== cropped NV12 %ux%u md5 %s, reference %s: %s\n", w, h, md5, job.md5[0] ? job.md5 : "(none)",
               job.md5[0] ? (strcmp(md5, job.md5) == 0 ? "MATCH" : "MISMATCH") : "no reference");
        if (job.md5[0] && strcmp(md5, job.md5) != 0)
            rc = 1;
    }
    printf("== %s\n", rc ? "FAIL" : "PASS: one H.264 frame decoded by a user-mode node-1 job on the dart-avd0 mirror");
    return rc;
}
