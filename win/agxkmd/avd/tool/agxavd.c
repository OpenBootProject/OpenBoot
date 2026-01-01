// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxavd: the node-1 self-test tool of agxkmd (AVD-WDDM.md B1). It is avdctl (avdctl.c, unchanged: the same job loaders, blob builders, crop + md5
 * checks, reference-store verdicts and exit codes) with the avdkmd device replaced by agxkmd's 'AVDE' escape (avd/agx_avd_abi.h): every DeviceIoControl
 * becomes "write the input blob to a file, D3DKMTEscape(op IOCTL), read the output file back", so the IOCTL output arrives byte for byte as from avdkmd.
 * The KMD runs the request on node 1's worker (the same thread, power state machine and interrupt-driven reply wait as node-1 jobs).
 *
 *   agxavd status                  node 1 state, power counters, interrupt / poll completion counters, the last dart-avd0 error
 *   agxavd cold                    the cold sequence on the worker (= what the first node-1 job runs; avdctl `all` without the steps one by one)
 *   agxavd power-off               the idle power-off now (B1 gate: two decode runs with a power-off in between)
 *   agxavd <every avdctl command>  e.g. all, decode-seq <jobdir> <outdir>, decode-vp9 <jobdir> <outdir>, restore
 * Scratch files: %TEMP%\agxavd-in.bin / agxavd-out.bin (or AGXAVD_DIR). Run elevated (the KMD refuses non-administrators). */
#define _CRT_SECURE_NO_WARNINGS 1
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <d3dkmthk.h>
#include "../agx_avd_abi.h"
#include "../core/avd_ioctl.h"

static D3DKMT_HANDLE g_adapter;
static struct agx_avd_esc g_esc;
static char g_in[MAX_PATH], g_out[MAX_PATH];

static void to16(uint16_t *d, const char *s)
{
    unsigned i;
    for (i = 0; i + 1 < AGX_AVD_ESC_PATH && s[i]; i++)
        d[i] = (uint16_t)(unsigned char)s[i];
    d[i] = 0;
}

static NTSTATUS escape(D3DKMT_HANDLE ad, struct agx_avd_esc *e)
{
    D3DKMT_ESCAPE x;
    memset(&x, 0, sizeof(x));
    x.hAdapter = ad;
    x.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    x.pPrivateDriverData = e;
    x.PrivateDriverDataSize = (UINT)sizeof(*e);
    return D3DKMTEscape(&x);
}

/* the adapter whose driver answers the 'AVDE' status escape (nt_status overwritten from the sentinel) */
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
    if (!ai || D3DKMTEnumAdapters2(&en) != 0) {
        free(ai);
        return 0;
    }
    for (i = 0; i < en.NumAdapters; i++) {
        memset(&g_esc, 0, sizeof(g_esc));
        g_esc.magic = AGX_AVD_ESC_MAGIC;
        g_esc.version = AGX_AVD_ESC_VERSION;
        g_esc.op = AGX_AVD_ESC_OP_STATUS;
        g_esc.nt_status = 0x7eadbeef;
        if (!g_adapter && escape(ai[i].hAdapter, &g_esc) == 0 && g_esc.magic == AGX_AVD_ESC_MAGIC && g_esc.nt_status != 0x7eadbeef) {
            g_adapter = ai[i].hAdapter;
            continue;
        }
        {
            D3DKMT_CLOSEADAPTER c;
            c.hAdapter = ai[i].hAdapter;
            D3DKMTCloseAdapter(&c);
        }
    }
    free(ai);
    return g_adapter != 0;
}

static void summary(const struct agx_avd_esc *e)
{
    static const char *pw[] = {"off", "on", "FAILED"};
    printf("   agxkmd node 1: %s; power %s (on %u off %u failed %u), core state %u; jobs %u (nop %u refused %u) preempts %u resets %u; fences submitted %u completed %u\n",
           e->node_on ? "reported" : "NOT reported", e->pw_state < 3 ? pw[e->pw_state] : "?", e->pw_on_n, e->pw_off_n, e->pw_fail_n, e->core_state, e->jobs_done, e->jobs_nop,
           e->jobs_refused, e->preempts, e->resets, e->q_submitted, e->q_completed);
    printf("   replies by interrupt %u, by poll %u (wakes %u, 1 ms timeouts %u); isr %u (outbox %u, dart %u, unclaimed %u); dart error 0x%08x at 0x%x_%08x; _CRS vectors %u/%u/%u (%s), %s window\n",
           e->irq_replies, e->poll_replies, e->irq_wakes, e->irq_timeouts, e->isr_calls, e->isr_claimed_outbox, e->isr_claimed_dart, e->isr_unclaimed, e->dart_err, e->dart_err_addr_hi,
           e->dart_err_addr_lo, e->crs_vector[0], e->crs_vector[1], e->crs_vector[2], e->crs_vectors_match ? "= _DSM INTIDs" : "differ from the _DSM INTIDs", e->crs_split ? "split" : "whole");
    if (e->msg[0])
        printf("   kmd: %s\n", e->msg);
}

static int simple(unsigned op)
{
    memset(&g_esc, 0, sizeof(g_esc));
    g_esc.magic = AGX_AVD_ESC_MAGIC;
    g_esc.version = AGX_AVD_ESC_VERSION;
    g_esc.op = op;
    if (escape(g_adapter, &g_esc) != 0) {
        printf("== escape failed\n");
        return 1;
    }
    printf("== %s: nt_status 0x%08x avd_status %u\n", op == AGX_AVD_ESC_OP_STATUS ? "status" : op == AGX_AVD_ESC_OP_POWER_ON ? "cold" : "power-off", (unsigned)g_esc.nt_status,
           g_esc.avd_status);
    summary(&g_esc);
    return g_esc.nt_status == 0 && (op != AGX_AVD_ESC_OP_POWER_ON || g_esc.avd_status == 0) ? 0 : 1;
}

/* DeviceIoControl of avdctl, over the escape */
static BOOL AvdEscIoctl(HANDLE h, DWORD code, LPVOID in, DWORD inLen, LPVOID out, DWORD outLen, LPDWORD got, LPOVERLAPPED ov)
{
    FILE *f;
    long n;
    int decode = code == IOCTL_AVD_DECODE || code == IOCTL_AVD_DECODE_SEQ || code == IOCTL_AVD_DECODE_VP9 || code == IOCTL_AVD_DECODE_AV1;
    (void)h;
    (void)ov;
    *got = 0;
    memset(&g_esc, 0, sizeof(g_esc));
    g_esc.magic = AGX_AVD_ESC_MAGIC;
    g_esc.version = AGX_AVD_ESC_VERSION;
    g_esc.op = AGX_AVD_ESC_OP_IOCTL;
    g_esc.ioctl = code;
    if (decode && in && inLen) {
        f = fopen(g_in, "wb");
        if (!f || fwrite(in, 1, inLen, f) != inLen) {
            printf("   agxavd: cannot write %s\n", g_in);
            if (f)
                fclose(f);
            SetLastError(ERROR_WRITE_FAULT);
            return FALSE;
        }
        fclose(f);
        to16(g_esc.in_path, g_in);
        g_esc.in_bytes = inLen;
    }
    to16(g_esc.out_path, g_out);
    DeleteFileA(g_out);
    if (escape(g_adapter, &g_esc) != 0 || g_esc.nt_status != 0) {
        printf("   agxavd: escape refused: nt_status 0x%08x (%s)\n", (unsigned)g_esc.nt_status, g_esc.msg);
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }
    f = fopen(g_out, "rb");
    if (!f) {
        printf("   agxavd: no output file %s\n", g_out);
        SetLastError(ERROR_FILE_NOT_FOUND);
        return FALSE;
    }
    n = (long)fread(out, 1, outLen, f);
    fclose(f);
    *got = (DWORD)n;
    if (decode) {
        unsigned k;
        printf("   agxkmd: %u frame(s), %u bytes each; raw md5 per frame (before the crop):", g_esc.nframes, g_esc.bytes_per_frame);
        for (k = 0; k < g_esc.nframes && k < 8; k++) {
            unsigned b;
            printf(" ");
            for (b = 0; b < 4; b++)
                printf("%02x", g_esc.md5[k][b]);
        }
        printf("%s\n", g_esc.nframes > 8 ? " ..." : "");
        summary(&g_esc);
    }
    return TRUE;
}

static HANDLE AvdOpen(void) { return (HANDLE)(ULONG_PTR)1; }
static BOOL AvdClose(HANDLE h)
{
    (void)h;
    return TRUE;
}

#define DeviceIoControl AvdEscIoctl
#define CreateFileA(a, b, c, d, e, f, g) AvdOpen()
#define CloseHandle(h) AvdClose(h)
#define main avdctl_main
#include "avdctl.c"
#undef main

int main(int argc, char **argv)
{
    const char *dir = getenv("AGXAVD_DIR");
    char tmp[MAX_PATH];
    if (!dir) {
        DWORD n = GetTempPathA(sizeof(tmp), tmp);
        dir = n ? tmp : ".";
    }
    _snprintf(g_in, sizeof(g_in) - 1, "%s\\agxavd-in.bin", dir);
    _snprintf(g_out, sizeof(g_out) - 1, "%s\\agxavd-out.bin", dir);
    if (!find_adapter()) {
        printf("agxavd: no adapter answers the AVD escape (agxkmd not loaded, or an older agxkmd)\n");
        return 2;
    }
    if (argc > 1 && !strcmp(argv[1], "status"))
        return simple(AGX_AVD_ESC_OP_STATUS);
    if (argc > 1 && !strcmp(argv[1], "cold"))
        return simple(AGX_AVD_ESC_OP_POWER_ON);
    if (argc > 1 && !strcmp(argv[1], "power-off"))
        return simple(AGX_AVD_ESC_OP_POWER_OFF);
    return avdctl_main(argc, argv);
}
