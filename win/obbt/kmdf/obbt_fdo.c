/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt: KMDF bus driver for the Apple N1 Bluetooth function PCI\VEN_106B&DEV_1903, as EL2 hands it over with WLAN_BOOT=1
 * v1, v1.0.1 adds diagnostics (log below), v1.0.2 a fixed gap between the two
 * main-stage control steps and microsecond timestamps around both, v1.0.3 writes the window and context-address registers
 * before control 1 as well as after it (bt7 menu1: the chip's DMA abort fell in the poll of status 1, before the registers were written). v1.0.5: the cause
 * of those aborts was the buffer's device address (the module drops bit 32, ObbtDevOk), so the buffer is allocated where bit 32 is clear and the start is
 * v1's again (no gap, no early register write):
 *   PrepareHardware  BAR0 (64 KiB), _DSD apple,dma-offset and apple,bd-address, one contiguous buffer (context info, index
 *                    arrays, message rings, the six v1 rings), device address = physical address - dma-offset, range checks (design 7).
 *   D0Entry          exec_stage 2 / ipc_status 0, main-stage start (5.2), ring opens (5.5), receive rings queued empty, vendor init
 *                    0xfc06 / 0xff0b / 0xfe44 (6), a self-test (HCI_Reset, Read_Local_Version, Read_BD_ADDR: answered before the PDO's
 *                    paths open; bthport repeats its own Reset), then the 1 ms polling timer starts and the BthX paths open.
 *   Timer            polls the transfer tails the module writes into host memory (8): completes writes, fills pended reads, requeues
 *                    receive elements, every 100 ms reads exec_stage and ipc_status (the only BAR0 reads besides the start).
 *   Failure          exec_stage 3 or ipc_status leaving 2, or a module index out of range: all requests fail, WdfDeviceSetFailed (9).
 *   D3 / restart     (v1.1.1) The module's main stage cannot be started twice without a function reset. D0 exit parks the transport (the host's ring indices
 *                    into a record in the buffer's last page, obbt_core.h struct obbt_keep), the buffer is never freed, and the next D0 entry, of this
 *                    instance after a D3 or of a new one after a device restart (disable / enable, a driver update), takes the rings over (ObbtResume).
 * Logging: every line goes to DbgPrintEx and to REG_SZ values A<attempt>L<line> (A00L000 ..) under the device's hardware key (Device Parameters),
 * which a WinPE command file reads with `reg query`; there is no debugger on the M5. Each line starts with "[ms]", KeQueryInterruptTime in
 * milliseconds (the time since the guest booted). pci.sys starts a failed device again with a new FDO: the REG_DWORD Attempt counts those instances,
 * so the first attempt's lines are not overwritten by the retries (bt4: the maintainer saw only the last retry's "exec_stage 3, not 2"). Reference
 * implementation on hardware: wlan_up.c. */
#include "obbt.h"

#include <acpiioct.h>
#include <bcrypt.h>
#include <ntstrsafe.h>
#include <stdarg.h>

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ObbtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ObbtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ObbtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ObbtD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED ObbtD0PostIrq;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED ObbtD0PreIrqOff;
EVT_WDF_INTERRUPT_ISR ObbtIsr;
EVT_WDF_INTERRUPT_DPC ObbtDpc;
EVT_WDF_DEVICE_D0_EXIT ObbtD0Exit;
EVT_WDF_TIMER ObbtTimer;
EVT_WDF_WORKITEM ObbtWork;

#define OBBT_DONE_MAX 48u

typedef struct _OBBT_DONE {
    WDFREQUEST req;
    NTSTATUS st;
    ULONG_PTR info;
} OBBT_DONE;

/* ---- log ------------------------------------------------------------------------------------------------------------------------ */

static ULONGLONG ObbtNowMs(VOID)
{
    return KeQueryInterruptTime() / 10000;
}

/* the performance counter in microseconds: the interrupt time above advances once per clock tick (15.6 ms), too coarse to place the chip's abort */
ULONGLONG ObbtNowUs(VOID)
{
    LARGE_INTEGER fq, c = KeQueryPerformanceCounter(&fq);
    ULONGLONG n = (ULONGLONG)c.QuadPart, hz = (ULONGLONG)fq.QuadPart;

    return n / hz * 1000000ull + n % hz * 1000000ull / hz;
}

#define OBBT_MS_FMT "%llu.%03llu ms" /* microseconds as milliseconds: OBBT_MS_ARG(us) */
#define OBBT_MS_ARG(us) ((us) / 1000), ((us) % 1000) /* the argument is evaluated twice: a variable or a pure expression */

VOID ObbtLog(POBBT_FDO f, const char *fmt, ...)
{
    CHAR line[OBBT_LOG_LEN];
    PSTR end = line;
    size_t rem = sizeof line;
    va_list ap;

    (void)RtlStringCbPrintfExA(line, sizeof line, &end, &rem, 0, "[%llu] ", ObbtNowMs());
    va_start(ap, fmt);
    (void)RtlStringCbVPrintfA(end, rem, fmt, ap);
    va_end(ap);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "obbt: %s\n", line);
    WdfSpinLockAcquire(f->logLock);
    if (f->logN < OBBT_LOG_LINES)
        RtlCopyMemory(f->log[f->logN++], line, sizeof line);
    WdfSpinLockRelease(f->logLock);
}

/* an S-line (bt12): "#<number> [<ms>.<tenth>] text", the time from the performance counter. The newest OBBT_SLOG_LINES are kept. */
static VOID ObbtSlog(POBBT_FDO f, const char *fmt, ...)
{
    CHAR line[OBBT_SLOG_LEN];
    PSTR end = line;
    size_t rem = sizeof line;
    ULONGLONG us = ObbtNowUs();
    va_list ap;

    WdfSpinLockAcquire(f->logLock);
    (void)RtlStringCbPrintfExA(line, sizeof line, &end, &rem, 0, "#%lu [%llu.%llu] ", f->slogN, us / 1000, us % 1000 / 100);
    va_start(ap, fmt);
    (void)RtlStringCbVPrintfA(end, rem, fmt, ap);
    va_end(ap);
    RtlCopyMemory(f->slog[f->slogN % OBBT_SLOG_LINES], line, sizeof line);
    f->slogN++;
    WdfSpinLockRelease(f->logLock);
}

static VOID ObbtHistText(PWSTR text, size_t cb, const struct obbt_hist *h)
{
    (void)RtlStringCbPrintfW(text, cb, L"<1ms %lu <2 %lu <4 %lu <8 %lu <16 %lu <32 %lu <64 %lu more %lu max %lu us", h->b[0], h->b[1], h->b[2], h->b[3], h->b[4],
                             h->b[5], h->b[6], h->b[7], h->max);
}

/* PASSIVE_LEVEL: the new lines and the counters into the device's hardware key */
static VOID ObbtFlushLog(POBBT_FDO f)
{
    WDFKEY key;
    WCHAR name[24], text[OBBT_SLOG_LEN + 24];
    UNICODE_STRING un, ut;
    ULONG n, i;

    static const PCWSTR hn[4] = {L"TimingTick", L"TimingArriveToRing", L"TimingRingToDone", L"TimingRingToAir"};
    struct obbt_hist hs[4];
    CHAR sl[OBBT_SLOG_LEN];
    ULONG sn, tune = OBBT_TUNE_DEFAULT;
    DECLARE_CONST_UNICODE_STRING(tuneName, L"Tune");

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(f->device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE | KEY_QUERY_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    if (!NT_SUCCESS(WdfRegistryQueryULong(key, &tuneName, &tune)))
        tune = OBBT_TUNE_DEFAULT;
    if ((LONG)tune != InterlockedExchange(&f->tune, (LONG)tune))
        ObbtLog(f, "Tune 0x%lx: writes %s, audio links %s", tune, tune & OBBT_TUNE_PUMP ? "run the rings at once" : "wait for the tick",
                tune & OBBT_TUNE_NOSNIFF ? (tune & OBBT_TUNE_REFUSE ? "kept active (sniff refused)" : "sniff at 25 ms") : "as the host sets them");
    WdfSpinLockAcquire(f->logLock);
    n = f->logN;
    sn = f->slogN;
    WdfSpinLockRelease(f->logLock);
    if (sn - f->slogFlushed > OBBT_SLOG_LINES)
        f->slogFlushed = sn - OBBT_SLOG_LINES;
    for (i = f->slogFlushed; i != sn; i++) {
        WdfSpinLockAcquire(f->logLock);
        RtlCopyMemory(sl, f->slog[i % OBBT_SLOG_LINES], sizeof sl);
        WdfSpinLockRelease(f->logLock);
        (void)RtlStringCbPrintfW(name, sizeof name, L"S%02u", i % OBBT_SLOG_LINES);
        (void)RtlStringCbPrintfW(text, sizeof text, L"%S", sl);
        RtlInitUnicodeString(&un, name);
        RtlInitUnicodeString(&ut, text);
        (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    }
    f->slogFlushed = sn;
    WdfSpinLockAcquire(f->lock);
    hs[0] = f->hTick;
    hs[1] = f->hA2w;
    hs[2] = f->hW2d;
    hs[3] = f->hAir;
    WdfSpinLockRelease(f->lock);
    for (i = 0; i < 4; i++) {
        ObbtHistText(text, sizeof text, &hs[i]);
        RtlInitUnicodeString(&un, hn[i]);
        RtlInitUnicodeString(&ut, text);
        (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    }
    for (i = f->logFlushed; i < n; i++) {
        (void)RtlStringCbPrintfW(name, sizeof name, L"A%02uL%03u", f->attempt % OBBT_LOG_ATTEMPTS, i);
        (void)RtlStringCbPrintfW(text, sizeof text, L"%S", f->log[i]);
        RtlInitUnicodeString(&un, name);
        RtlInitUnicodeString(&ut, text);
        (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    }
    f->logFlushed = n;
    (void)RtlStringCbPrintfW(text, sizeof text, L"v" OBBT_VERSION " attempt %lu ready %ld failed %ld ticks %lu cmd %lu evt %lu acl-out %lu acl-in %lu drop %lu mode-wait %u tune 0x%lx s-lines %lu streams %lu policy-rewrites %lu",
                             f->attempt, f->ready, f->failed, f->ticks, f->nCmd, f->nEvt, f->nAclOut, f->nAclIn, f->nDrop, f->modeWait, (ULONG)f->tune, sn, f->st.id, f->nRewrite);
    RtlInitUnicodeString(&un, L"Counters");
    RtlInitUnicodeString(&ut, text);
    (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    (void)RtlStringCbPrintfW(text, sizeof text, L"interrupt %s isr %ld dpc %ld; start waits by irq %lu by timeout %lu; timer %lu ms, found unannounced work %lu times, back to 1 ms %lu times",
                             f->intr ? L"msi" : L"none", f->nIsr, f->nDpc, f->nWaitIrq, f->nWaitTimeout, f->periodMs, f->nMissed, f->nFallback);
    RtlInitUnicodeString(&un, L"Interrupts");
    RtlInitUnicodeString(&ut, text);
    (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    {
        OBBT_SCO_STATS ss;
        struct obbt_sco_state sco;
        struct { ULONG len; UCHAR hdr[3]; } first[16];
        ULONG firstN, fi;
        WCHAR *e = text;
        size_t rem = sizeof text;

        WdfSpinLockAcquire(f->lock);
        ss = f->scoStats;
        sco = f->sco;
        firstN = f->scoFirstN;
        RtlCopyMemory(first, f->scoFirst, sizeof first);
        WdfSpinLockRelease(f->lock);
        (void)RtlStringCbPrintfW(text, sizeof text,
                                 L"rx %lu tx %lu bad-len %lu bad-handle %lu rx-overrun %lu tx-busy %lu rx-empty %lu acipc %lu/%lu start %lu not-ready %lu bad-codec %lu stop %lu handle 0x%03x%s",
                                 ss.RxPackets, ss.TxPackets, ss.RxBadLength, ss.RxBadHandle, ss.RxOverrun, ss.TxOverrun, ss.RxEmpty,
                                 ss.RxAcipc, ss.TxAcipc, ss.StartCalls, ss.StartNotReady, ss.StartBadCodec, ss.StopCalls, sco.handle,
                                 sco.active ? L" live" : L" none");
        RtlInitUnicodeString(&un, L"ScoCounters");
        RtlInitUnicodeString(&ut, text);
        (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
        text[0] = 0; /* the first 16 packet headers + lengths, RX then TX: what the framing really is, never audio */
        for (fi = 0; fi < firstN && fi < 16; fi++)
            (void)RtlStringCbPrintfExW(e, rem, &e, &rem, 0, L"%s%u:%02x %02x %02x", fi ? L"; " : L"", first[fi].len, first[fi].hdr[0],
                                       first[fi].hdr[1], first[fi].hdr[2]);
        RtlInitUnicodeString(&un, L"ScoFirst");
        RtlInitUnicodeString(&ut, text);
        (void)WdfRegistryAssignUnicodeString(key, &un, &ut);
    }
    WdfRegistryClose(key);
}

/* ---- device access -------------------------------------------------------------------------------------------------------------- */

static ULONG ObbtRd(POBBT_FDO f, ULONG off)
{
    return READ_REGISTER_ULONG((PULONG)((PUCHAR)f->bar + off));
}

static VOID ObbtWr(POBBT_FDO f, ULONG off, ULONG v)
{
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)f->bar + off), v);
}

static volatile u16 *ObbtIdx(POBBT_FDO f, ULONG array, ULONG slot)
{
    return (volatile u16 *)(f->va + array + 2 * slot);
}

/* the new host head of ring r: index array, then the doorbell (descriptor writes ordered before both) */
static VOID ObbtRing(POBBT_FDO f, OBBT_RING *r)
{
    KeMemoryBarrier();
    *ObbtIdx(f, OBBT_IDX_TR_HEAD, r->def->id) = r->head;
    KeMemoryBarrier();
    ObbtWr(f, OBBT_R_DOORBELL(r->def->id), r->head);
}

static VOID ObbtSleep1(VOID)
{
    LARGE_INTEGER t;

    t.QuadPart = -10000; /* 1 ms (the timer resolution may make it longer: every bound below is measured, not counted) */
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

/* one wait of a synchronous step of the start: with interrupts on the DPC ends it (2 ms bound: a start without working interrupts is as fast as before) */
static VOID ObbtWait(POBBT_FDO f)
{
    LARGE_INTEGER t;

    if (!f->irqOn) {
        ObbtSleep1();
        return;
    }
    t.QuadPart = -20000;
    if (KeWaitForSingleObject(&f->irqEvt, Executive, KernelMode, FALSE, &t) == STATUS_SUCCESS)
        f->nWaitIrq++;
    else
        f->nWaitTimeout++;
}

/* waits for ipc_status == want; logs every change of ipc_status and of exec_stage with the time since the wait began, and both values on the timeout
 * (the chip aborts with exec_stage 3, which the ipc_status alone never shows) */
static BOOLEAN ObbtWaitStatus(POBBT_FDO f, const char *step, ULONG want, ULONG ms, ULONG *got)
{
    ULONGLONG t0 = ObbtNowMs(), u0 = ObbtNowUs();
    ULONG lastIpc = 0xffffffff, lastEx = 0xffffffff, ex;

    for (;;) {
        ULONGLONG u;

        *got = ObbtRd(f, OBBT_R_IPC_STATUS);
        ex = ObbtRd(f, OBBT_R_EXEC_STAGE);
        u = ObbtNowUs() - u0;
        if (*got != lastIpc) {
            ObbtLog(f, "%s: ipc_status %lu (exec_stage %lu) after " OBBT_MS_FMT, step, *got, ex, OBBT_MS_ARG(u));
            lastIpc = *got;
            lastEx = ex;
        } else if (ex != lastEx) {
            ObbtLog(f, "%s: exec_stage %lu -> %lu (ipc_status %lu) after " OBBT_MS_FMT, step, lastEx, ex, *got, OBBT_MS_ARG(u));
            lastEx = ex;
        }
        if (*got == want)
            return TRUE;
        if (ObbtNowMs() - t0 > ms) {
            ObbtLog(f, "%s: no ipc_status %lu in " OBBT_MS_FMT ": ipc_status %lu exec_stage %lu", step, want, OBBT_MS_ARG(u), *got, ex);
            return FALSE;
        }
        ObbtSleep1();
    }
}

/* one ACIPC control write, logged before it is made and after, with the performance-counter time of the write (returned, the base of the later waits).
 * `since` is the counter time of the previous control write (0: none). */
static ULONGLONG ObbtControl(POBBT_FDO f, ULONG v, ULONGLONG since)
{
    ULONGLONG u0, u1;

    ObbtLog(f, "ipc_control <- %lu (exec_stage %lu ipc_status %lu)", v, ObbtRd(f, OBBT_R_EXEC_STAGE), ObbtRd(f, OBBT_R_IPC_STATUS));
    u0 = ObbtNowUs();
    ObbtWr(f, OBBT_R_IPC_CONTROL, v);
    u1 = ObbtNowUs();
    ObbtLog(f, "ipc_control <- %lu written at pc " OBBT_MS_FMT " (the write took %llu us); exec_stage %lu ipc_status %lu", v, OBBT_MS_ARG(u0), u1 - u0,
            ObbtRd(f, OBBT_R_EXEC_STAGE), ObbtRd(f, OBBT_R_IPC_STATUS));
    if (since)
        ObbtLog(f, "ipc_control <- %lu: " OBBT_MS_FMT " after the previous control write", v, OBBT_MS_ARG(u0 - since));
    return u0;
}

/* The window and the context-info address registers (window base 0, size 0xffffffff, context info at the buffer's device address), written once control 1 is
 * acknowledged */
static VOID ObbtProgramRegs(POBBT_FDO f)
{
    ObbtWr(f, OBBT_R_WIN_LO, 0);
    ObbtWr(f, OBBT_R_WIN_HI, 0);
    ObbtWr(f, OBBT_R_WIN_SIZE, 0xffffffff);
    ObbtWr(f, OBBT_R_CTX_LO, (ULONG)f->dev);
    ObbtWr(f, OBBT_R_CTX_HI, (ULONG)(f->dev >> 32));
    ObbtLog(f, "regs written: window lo 0 hi 0 size 0xffffffff, context lo 0x%08x hi 0x%08x", (ULONG)f->dev, (ULONG)(f->dev >> 32));
}

/* bytes as hex, 16 per line: "<what> +<offset>: xx xx .." */
static VOID ObbtDump(POBBT_FDO f, const char *what, const u8 *p, u32 len)
{
    char hex[3 * 16 + 1];
    u32 i, j, n;

    for (i = 0; i < len; i += 16) {
        n = len - i < 16 ? len - i : 16;
        for (j = 0; j < n; j++)
            (void)RtlStringCbPrintfA(hex + 3 * j, sizeof hex - 3 * j, "%02x ", p[i + j]);
        ObbtLog(f, "%s +%02x: %s", what, i, hex);
    }
}

static VOID ObbtFail(POBBT_FDO f, const char *why, ULONG a, ULONG b)
{
    if (InterlockedExchange(&f->failed, 1) == 0) {
        ObbtLog(f, "FAIL %s (0x%x 0x%x)", why, a, b);
        WdfWorkItemEnqueue(f->work);
    }
}

/* ---- message ring (PASSIVE_LEVEL, D0Entry only) ---------------------------------------------------------------------------------- */

static NTSTATUS ObbtMsg(POBBT_FDO f, const char *what, const u8 *msg, u32 len)
{
    u16 i = f->mtrHead, h;
    PUCHAR buf = f->va + OBBT_MSG_OFF + i * OBBT_MSG_BUF;
    ULONGLONG t0;
    struct obbt_cd cd;

    RtlZeroMemory(buf, OBBT_MSG_BUF);
    RtlCopyMemory(buf, msg, len);
    obbt_td(f->va + OBBT_MTR_OFF + i * 16u, OBBT_TD_OOL, len, f->dev + OBBT_MSG_OFF + i * OBBT_MSG_BUF, i);
    f->mtrHead = obbt_next(i, OBBT_MSG_N);
    KeMemoryBarrier();
    *ObbtIdx(f, OBBT_IDX_TR_HEAD, 0) = f->mtrHead;
    KeMemoryBarrier();
    ObbtWr(f, OBBT_R_DOORBELL(0), f->mtrHead);
    t0 = ObbtNowMs();
    for (;;) {
        h = *ObbtIdx(f, OBBT_IDX_CR_HEAD, 0);
        if (h != f->mcrTail)
            break;
        if (ObbtNowMs() - t0 > 1000) {
            ObbtLog(f, "%s: no completion in 1 s; ipc_status %u exec_stage %u mtr tail %u", what, ObbtRd(f, OBBT_R_IPC_STATUS),
                    ObbtRd(f, OBBT_R_EXEC_STAGE), *ObbtIdx(f, OBBT_IDX_TR_TAIL, 0));
            return STATUS_IO_TIMEOUT;
        }
        ObbtWait(f);
    }
    if (h >= OBBT_MSG_N)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    KeMemoryBarrier();
    obbt_cd_decode(f->va + OBBT_MCR_OFF + f->mcrTail * OBBT_MCR_ESZ, &cd);
    ObbtLog(f, "%s: completion after %llu ms: flags %02x status %02x ring %u tag %u len %u", what, ObbtNowMs() - t0, cd.flags, cd.status,
            cd.ring, cd.tag, cd.len);
    f->mcrTail = obbt_next(f->mcrTail, OBBT_MSG_N);
    *ObbtIdx(f, OBBT_IDX_CR_TAIL, 0) = f->mcrTail;
    KeMemoryBarrier();
    return obbt_status_ok(cd.status) && cd.ring == 0 && cd.tag == i ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

/* ---- receive element bookkeeping ------------------------------------------------------------------------------------------------ */

/* the element at the host tail is taken; the free element at the host head is queued empty again (EnqueueRxByFooterMem).
 * Non-static: the SCO receive branch (obbt_scoif.c) requeues the same way and must not wait for a consumer. */
VOID ObbtRxRequeue(POBBT_FDO f, OBBT_RING *r)
{
    obbt_td(r->va + r->head * obbt_esz(r->def), 0, 0, OBBT_NO_ADDR, r->head);
    r->tail = obbt_next(r->tail, r->def->n);
    r->head = obbt_next(r->head, r->def->n);
    ObbtRing(f, r);
}

BOOLEAN ObbtTailOk(POBBT_FDO f, OBBT_RING *r, u16 *t)
{
    *t = *ObbtIdx(f, OBBT_IDX_TR_TAIL, r->def->id);
    if (obbt_index_ok(*t, r->tail, r->head, r->def->n))
        return TRUE;
    ObbtFail(f, "module tail out of range", r->def->id, *t);
    return FALSE;
}

static VOID ObbtHex(char *out, size_t cap, const u8 *p, u32 len)
{
    u32 i;

    out[0] = 0;
    for (i = 0; i < len && i < 20; i++)
        (void)RtlStringCbPrintfA(out + 3 * i, cap - 3 * i, "%02x ", p[i]);
}

/* ---- synchronous HCI command before the BthX paths open (PASSIVE_LEVEL) -------------------------------------------------------- */

static NTSTATUS ObbtCmdSync(POBBT_FDO f, u16 opcode, const u8 *params, u8 plen, u8 *rsp, u32 rspCap, u32 *rspLen, u8 *hciStatus)
{
    OBBT_RING *tx = &f->ring[OBBT_HCI_TX], *rx = &f->ring[OBBT_HCI_RX];
    ULONGLONG t0;
    u16 tt, rt;
    char hex[64];

    *hciStatus = 0xff;
    if (!obbt_room(tx->head, tx->tail, tx->def->n))
        return STATUS_DEVICE_BUSY;
    if (!obbt_cmd_elem(tx->va + tx->head * obbt_esz(tx->def), tx->def->footer, tx->head, opcode, params, plen))
        return STATUS_INVALID_PARAMETER;
    tx->head = obbt_next(tx->head, tx->def->n);
    ObbtRing(f, tx);
    t0 = ObbtNowMs();
    while (ObbtNowMs() - t0 <= 2000) {
        if (!ObbtTailOk(f, tx, &tt) || !ObbtTailOk(f, rx, &rt))
            return STATUS_DEVICE_PROTOCOL_ERROR;
        tx->tail = tt;
        while (rx->tail != rt) {
            const u8 *d = NULL;
            u32 len = 0;
            u8 st, s = 0;
            int done;

            KeMemoryBarrier();
            if (obbt_elem_payload(rx->va + rx->tail * obbt_esz(rx->def), rx->def->footer, &d, &len, &st) != 0) {
                ObbtLog(f, "cmd 0x%04x: hci-rx element %u bad (status %02x)", opcode, rx->tail, st);
                ObbtRxRequeue(f, rx);
                continue;
            }
            ObbtHex(hex, sizeof hex, d, len);
            ObbtLog(f, "cmd 0x%04x: rx %llu ms len %u: %s", opcode, ObbtNowMs() - t0, len, hex);
            done = obbt_cmd_done(d, len, opcode, &s);
            if (done == 1 && rsp) {
                *rspLen = len < rspCap ? len : rspCap;
                RtlCopyMemory(rsp, d, *rspLen);
            }
            ObbtRxRequeue(f, rx);
            if (done == 1 || (done == 2 && s != 0)) {
                *hciStatus = s;
                return s == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
            }
        }
        ObbtWait(f);
    }
    ObbtLog(f, "cmd 0x%04x: no Command Complete in 2 s; ipc_status %u exec_stage %u", opcode, ObbtRd(f, OBBT_R_IPC_STATUS),
            ObbtRd(f, OBBT_R_EXEC_STAGE));
    return STATUS_IO_TIMEOUT;
}

/* ---- the polled data path (<= DISPATCH_LEVEL, f->lock held) ----------------------------------------------------------------------- */

/* ---- audio links and timing (bt12; f->lock held) ---------------------------------------------------------------------------------- */

#define OBBT_TENTH(us) ((us) / 1000), ((us) % 1000 / 100) /* microseconds as "%lu.%lu" ms */

/* the media stream is over (a gap, or a new one begins): its S-line. An SBC frame of the bt11 configuration is 128 samples at 44.1 kHz = 2.9 ms. */
static VOID ObbtStreamEnd(POBBT_FDO f)
{
    OBBT_STREAM *s = &f->st;
    CHAR first[80];
    PSTR e = first;
    size_t rem = sizeof first;
    ULONG i;

    if (!s->open)
        return;
    s->open = FALSE;
    first[0] = 0;
    for (i = 0; i < s->n && i < OBBT_FIRST; i++)
        (void)RtlStringCbPrintfExA(e, rem, &e, &rem, 0, " +%lu:%lu", s->first[i].at / 1000, s->first[i].air / 1000);
    ObbtSlog(f, "stream %lu: %lu pkts in %llu ms, %lu frames, loud %lu (frames %lu..%lu); max ms: gap %lu.%lu to-ring %lu.%lu done %lu.%lu air %lu.%lu (mean %lu.%lu); first at:air%s",
             s->id, s->n, (s->last - s->t0) / 1000, s->frames, s->loud, s->firstLoud, s->lastLoud, OBBT_TENTH(s->gapMax), OBBT_TENTH(s->a2wMax),
             OBBT_TENTH(s->w2dMax), OBBT_TENTH(s->airMax), OBBT_TENTH(s->airN ? (ULONG)(s->airSum / s->airN) : 0), first);
}

/* an ACL packet to the module, in its element (e = the packet): marks, S-lines, the media stream's times. arr = when the request came, now = queued. */
static VOID ObbtAclOut(POBBT_FDO f, OBBT_RING *r, const u8 *e, u32 len, ULONGLONG arr, ULONGLONG now)
{
    OBBT_STREAM *s = &f->st;
    u16 h = obbt_acl_handle(e, len);
    u32 fr = 0, loud = 0, fl = 0, ll = 0;
    int sig;

    f->air[f->airHead % OBBT_AIR_FIFO].put = now;
    f->air[f->airHead % OBBT_AIR_FIFO].sid = 0;
    f->air[f->airHead % OBBT_AIR_FIFO].media = 0;
    if (obbt_acl_avdtp_conn(e, len)) {
        obbt_handle_set(f->audio, h, 1);
        ObbtSlog(f, "handle 0x%03x: AVDTP channel asked by the host: an audio link", h);
    } else if (obbt_handle_get(f->audio, h)) {
        sig = obbt_acl_avdtp_sig(e, len);
        if (sig)
            ObbtSlog(f, "handle 0x%03x: host sends AVDTP %s%s", h, (sig & 0xff) == 7 ? "START" : "SUSPEND", sig & 0x100 ? " accept" : sig & 0x200 ? " reject" : "");
        else if (obbt_acl_sbc(e, len, &fr, &loud, &fl, &ll) == 0) {
            if (s->open && arr - s->last > 150000)
                ObbtStreamEnd(f);
            if (!s->open) {
                ULONG id = s->id + 1;

                RtlZeroMemory(s, sizeof *s);
                s->open = TRUE;
                s->id = id;
                s->t0 = s->last = arr;
                ObbtSlog(f, "stream %lu: first media packet (%lu bytes, %lu frames)", id, len, fr);
            }
            if (arr - s->last > s->gapMax)
                s->gapMax = (ULONG)(arr - s->last);
            s->last = arr;
            if (now - arr > s->a2wMax)
                s->a2wMax = (ULONG)(now - arr);
            if (loud) {
                if (!s->loud)
                    s->firstLoud = s->frames + fl;
                s->lastLoud = s->frames + ll;
                s->loud += loud;
            }
            s->frames += fr;
            if (s->n < OBBT_FIRST)
                s->first[s->n].at = (ULONG)(arr - s->t0);
            s->n++;
            r->media[r->head] = s->n;
            f->air[f->airHead % OBBT_AIR_FIFO].sid = s->id;
            f->air[f->airHead % OBBT_AIR_FIFO].media = s->n;
        }
    }
    f->airHead++;
    if (f->airHead - f->airTail > OBBT_AIR_FIFO) /* completions were not counted for this many packets (another link's order): start again */
        f->airTail = f->airHead - 1;
}

/* an event the module sent, before it is passed up: Number_Of_Completed_Packets gives each acl-tx packet its time on the way to the headset (the packets of all
 * BR/EDR links are taken in the order sent: exact with one link), mode changes and what ends a link get their S-line; the sync connection events are watched
 * for the SCO data path (obbt_scoif.c), every event still goes up */
static VOID ObbtEvtSeen(POBBT_FDO f, const u8 *d, u32 len)
{
    ULONGLONG now;
    u32 i, c;

    if (!obbt_evt_ok(d, len))
        return;
    ObbtScoEvent(f, d, len);
    if (d[0] == 0x13 && len >= 3 && len >= 3u + 4u * d[2]) {
        now = ObbtNowUs();
        for (i = 0; i < d[2]; i++) {
            if (obbt_router_acl(&f->router, d + 3 + 4 * i, 2) != OBBT_ACL_TX)
                continue;
            for (c = d[5 + 4 * i] | d[6 + 4 * i] << 8; c && f->airTail != f->airHead; c--, f->airTail++) {
                ULONGLONG air = now - f->air[f->airTail % OBBT_AIR_FIFO].put;
                ULONG m = f->air[f->airTail % OBBT_AIR_FIFO].media;

                obbt_hist_add(&f->hAir, air);
                if (m && f->st.open && f->air[f->airTail % OBBT_AIR_FIFO].sid == f->st.id) {
                    if (air > f->st.airMax)
                        f->st.airMax = (ULONG)air;
                    f->st.airSum += air;
                    f->st.airN++;
                    if (m <= OBBT_FIRST)
                        f->st.first[m - 1].air = (ULONG)air;
                }
            }
        }
    } else if (d[0] == 0x14 && len >= 8) /* Mode Change: status, handle, mode (0 active, 2 sniff), interval in slots */
        ObbtSlog(f, "handle 0x%03x: Mode Change status 0x%02x mode %u interval %u slots (%u ms)", d[3] | d[4] << 8, d[2], d[5], d[6] | d[7] << 8,
                 (d[6] | d[7] << 8) * 5u / 8u);
    else if (d[0] == 0x05 && len >= 6) {
        obbt_handle_set(f->audio, (u16)(d[3] | d[4] << 8), 0);
        ObbtSlog(f, "handle 0x%03x: Disconnection Complete status 0x%02x reason 0x%02x", d[3] | d[4] << 8, d[2], d[5]);
    } else if (d[0] == 0x11 || d[0] == 0x1a || d[0] == 0x10)
        ObbtSlog(f, "event 0x%02x (0x11 Flush Occurred, 0x1a Data Buffer Overflow, 0x10 Hardware Error): %02x %02x %02x", d[0], d[2], len > 3 ? d[3] : 0,
                 len > 4 ? d[4] : 0);
    else if (d[0] == 0x0f && len >= 6 && d[5] == 0x08 && d[2] != 0) /* Command Status of a link policy command that failed (HCI_Sniff_Mode on a link kept active) */
        ObbtSlog(f, "command 0x%04x: Command Status 0x%02x", d[4] | d[5] << 8, d[2]);
}

/* an ACL packet the module delivered (before a read takes it; seen once per element by the caller's mark) */
static VOID ObbtAclIn(POBBT_FDO f, const u8 *d, u32 len)
{
    u16 h = obbt_acl_handle(d, len);
    int sig;

    if (obbt_acl_avdtp_conn(d, len)) {
        obbt_handle_set(f->audio, h, 1);
        ObbtSlog(f, "handle 0x%03x: AVDTP channel asked by the device: an audio link", h);
    } else if (obbt_handle_get(f->audio, h) && (sig = obbt_acl_avdtp_sig(d, len)) != 0)
        ObbtSlog(f, "handle 0x%03x: device sends AVDTP %s%s", h, (sig & 0xff) == 7 ? "START" : "SUSPEND", sig & 0x100 ? " accept" : sig & 0x200 ? " reject" : "");
}

/* a validated WRITE_HCI into the next element of transmit ring k; FALSE when the request does not fit (it is then failed) */
static BOOLEAN ObbtTxPut(POBBT_FDO f, ULONG k, WDFREQUEST req)
{
    OBBT_RING *r = &f->ring[k];
    WDFMEMORY mi, mo;
    PVOID in, out;
    size_t ni, no;
    u8 type;
    const u8 *data;
    u32 len;
    ULONGLONG now, arr;

    if (!NT_SUCCESS(WdfRequestRetrieveInputMemory(req, &mi)) || !NT_SUCCESS(WdfRequestRetrieveOutputMemory(req, &mo)))
        return FALSE;
    in = WdfMemoryGetBuffer(mi, &ni);
    out = WdfMemoryGetBuffer(mo, &no);
    if (obbt_bthx_write(in, (u32)ni, (u32)no, OBBT_MAX_ACL_IN, &type, &data, &len) != 0)
        return FALSE;
    if (!obbt_pkt_elem(r->va + r->head * obbt_esz(r->def), r->def->footer, r->head, data, len))
        return FALSE;
    *(ULONG UNALIGNED *)out = len; /* the sample's WRITE_HCI output: the DataLen written */
    now = ObbtNowUs();
    arr = ObbtGetReq(req)->arr;
    obbt_hist_add(&f->hA2w, now - arr);
    r->put[r->head] = now;
    r->media[r->head] = 0;
    if (type == OBBT_PKT_CMD) {
        u16 op = obbt_cmd_opcode(data, len);
        u8 *e = r->va + r->head * obbt_esz(r->def) + 16; /* the command as the module gets it */

        if (op >> 10 == 2 && len >= 5) { /* link policy commands: few, and they are the timeline of an audio start */
            if ((f->tune & OBBT_TUNE_NOSNIFF) && obbt_cmd_nosniff(e, len, f->audio)) {
                f->nRewrite++;
                ObbtSlog(f, "handle 0x%03x: host writes link policy 0x%02x, sent as 0x%02x (audio link: no sniff)", data[3] | data[4] << 8, data[5], e[5]);
            } else if ((f->tune & OBBT_TUNE_NOSNIFF) && obbt_cmd_sniff_short(e, len, f->audio, f->tune & OBBT_TUNE_REFUSE)) {
                f->nRewrite++;
                ObbtSlog(f, "handle 0x%03x: host asks sniff with %u..%u slots, sent as %u..%u attempt %u timeout %u (audio link)", data[3] | data[4] << 8,
                         data[7] | data[8] << 8, data[5] | data[6] << 8, e[7] | e[8] << 8, e[5] | e[6] << 8, e[9] | e[10] << 8, e[11] | e[12] << 8);
            } else
                ObbtSlog(f, "handle 0x%03x: host command 0x%04x (0x0803 Sniff_Mode, 0x0804 Exit_Sniff_Mode, 0x080d policy) %02x %02x", data[3] | data[4] << 8, op,
                         len > 5 ? data[5] : 0, len > 6 ? data[6] : 0);
        }

        /* link control commands but the inquiry pair are few and tell what a connection attempt did; parameters are never logged (keys) */
        if (f->nCmd++ < OBBT_TRACE_MAX || (op >> 10 == 1 && op != 0x0401 && op != 0x0402 && f->nNote++ < OBBT_NOTE_MAX))
            ObbtLog(f, "bthx cmd 0x%04x plen %u", op, data[2]);
    } else {
        if (k == OBBT_ACL_TX)
            ObbtAclOut(f, r, r->va + r->head * obbt_esz(r->def) + 16, len, arr, now);
        if (f->nAclOut++ < 8)
            ObbtLog(f, "bthx acl out ring %u len %u: %02x %02x %02x %02x", r->def->id, len, data[0], data[1], data[2], data[3]);
    }
    r->req[r->head] = req;
    r->head = obbt_next(r->head, r->def->n);
    return TRUE;
}

static VOID ObbtPumpLocked(POBBT_FDO f, OBBT_DONE *d, ULONG *nd)
{
    ULONG k;
    u16 t;
    WDFREQUEST req;
    char hex[64];

    for (k = OBBT_HCI_TX; k < OBBT_SCO_TX; k++) { /* the v1 rings; sco-tx is served from the software FIFO below */
        OBBT_RING *r = &f->ring[k];
        BOOLEAN put = FALSE;

        if (!ObbtTailOk(f, r, &t))
            return;
        KeMemoryBarrier();
        while (r->tail != t && *nd < OBBT_DONE_MAX) {
            u8 st = r->va[r->tail * obbt_esz(r->def) + 15];

            req = r->req[r->tail];
            r->req[r->tail] = NULL;
            if (req) { /* a host write (not this driver's 0xff77): queued to taken by the module */
                ULONGLONG w2d = ObbtNowUs() - r->put[r->tail];

                obbt_hist_add(&f->hW2d, w2d);
                if (r->media[r->tail] && f->st.open && w2d > f->st.w2dMax)
                    f->st.w2dMax = (ULONG)w2d;
            }
            f->progress++;
            if (!obbt_status_ok(st))
                ObbtLog(f, "ring %u element %u completed with status %02x", r->def->id, r->tail, st);
            if (req) {
                d[*nd].req = req;
                d[*nd].st = obbt_status_ok(st) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
                d[*nd].info = sizeof(ULONG);
                (*nd)++;
            }
            r->tail = obbt_next(r->tail, r->def->n);
        }
        while (obbt_room(r->head, r->tail, r->def->n) && *nd < OBBT_DONE_MAX) {
            if (k == OBBT_HCI_TX && f->modeDue) {
                /* before the host's next command: after an HCI_Reset has completed (it turned the module's own connection mode on again; the module finishes a
                 * reset some 10 ms after it took the command, so 0xff77 right behind the reset command is undone: run bt11-obbt106) and ahead of every
                 * HCI_Create_Connection (ObbtRouteWrite) */
                static const u8 off = 0;

                (void)obbt_cmd_elem(r->va + r->head * obbt_esz(r->def), r->def->footer, r->head, OBBT_OP_CONN_MODE, &off, 1);
                r->req[r->head] = NULL;
                r->head = obbt_next(r->head, r->def->n);
                f->modeDue = 0;
                f->modeWait++;
                put = TRUE;
                continue;
            }
            if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(f->pend[k], &req)))
                break;
            if (ObbtTxPut(f, k, req)) {
                put = TRUE;
            } else {
                d[*nd].req = req;
                d[*nd].st = STATUS_INVALID_PARAMETER;
                d[*nd].info = 0;
                (*nd)++;
            }
        }
        if (put)
            ObbtRing(f, r);
    }
    /* sco-tx (v1.1.0): a completion only releases the element (no BthX request is ever attached); queued
     * obbtaud packets move from the software FIFO into free elements and the doorbell goes out once per pass */
    {
        OBBT_RING *r = &f->ring[OBBT_SCO_TX];
        u16 h0;

        if (!ObbtTailOk(f, r, &t))
            return;
        KeMemoryBarrier();
        while (r->tail != t) {
            u8 st = r->va[r->tail * obbt_esz(r->def) + 15];

            if (!obbt_status_ok(st) && f->scoStats.TxAcipc < 4)
                ObbtLog(f, "sco-tx element %u completed with status %02x", r->tail, st);
            r->tail = obbt_next(r->tail, r->def->n);
            f->scoStats.TxAcipc++;
            f->progress++;
        }
        h0 = r->head;
        ObbtScoTxPumpLocked(f, r);
        if (r->head != h0)
            ObbtRing(f, r);
    }
    for (k = OBBT_HCI_RX; k < OBBT_SCO_RX; k++) { /* the v1 receive rings; sco-rx never waits for a read */
        OBBT_RING *r = &f->ring[k];
        WDFQUEUE q = k == OBBT_HCI_RX ? f->readEvt : f->readAcl;
        u8 type = k == OBBT_HCI_RX ? OBBT_PKT_EVT : OBBT_PKT_ACL;

        if (!ObbtTailOk(f, r, &t))
            return;
        while (r->tail != t && *nd < OBBT_DONE_MAX) {
            const u8 *data = NULL;
            u32 len = 0, w = 0;
            u8 st;
            WDFMEMORY mo;
            PVOID out;
            size_t no;

            KeMemoryBarrier();
            if (obbt_elem_payload(r->va + r->tail * obbt_esz(r->def), r->def->footer, &data, &len, &st) != 0 ||
                !(type == OBBT_PKT_EVT ? obbt_evt_ok(data, len) : obbt_acl_ok(data, len))) {
                if (f->nDrop++ < OBBT_TRACE_MAX) {
                    const u8 *raw = r->va + r->tail * obbt_esz(r->def);

                    ObbtLog(f, "ring %u element %u dropped: status %02x len %u: td %02x %02x %02x %02x data %02x %02x %02x %02x %02x %02x", r->def->id, r->tail, st, len,
                            raw[0], raw[1], raw[2], raw[3], raw[16], raw[17], raw[18], raw[19], raw[20], raw[21]);
                }
                ObbtRxRequeue(f, r);
                continue;
            }
            if (r->seen != r->tail + 1u) { /* once per element: it may wait here for a read */
                r->seen = r->tail + 1u;
                f->progress++;
                if (type == OBBT_PKT_EVT)
                    ObbtEvtSeen(f, data, len);
                else if (k == OBBT_ACL_RX)
                    ObbtAclIn(f, data, len);
            }
            if (type == OBBT_PKT_EVT && f->modeWait) {
                u8 ms = 0xff;

                if (obbt_cmd_done(data, len, OBBT_OP_CONN_MODE, &ms)) { /* this driver's own command: its answer is not the host's */
                    f->modeWait--;
                    if (ms != 0 || f->nNote++ < OBBT_NOTE_MAX)
                        ObbtLog(f, "0xff77 00 (after the host's HCI_Reset / before its HCI_Create_Connection): status 0x%02x", ms);
                    ObbtRxRequeue(f, r);
                    continue;
                }
            }
            if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(q, &req)))
                break; /* no read pended: the element waits in the ring (the ring is the flow control) */
            if (!NT_SUCCESS(WdfRequestRetrieveOutputMemory(req, &mo)) || (out = WdfMemoryGetBuffer(mo, &no),
                                                                          obbt_bthx_fill(out, (u32)no, type, data, len, &w) != 0)) {
                f->nDrop++;
                ObbtLog(f, "ring %u: read buffer too small for %u bytes", r->def->id, len);
                d[*nd].req = req;
                d[*nd].st = STATUS_BUFFER_TOO_SMALL;
                d[*nd].info = 0;
                (*nd)++;
                ObbtRxRequeue(f, r);
                continue;
            }
            if (type == OBBT_PKT_EVT) {
                u32 show = len;

                u8 rs = 0xff;

                obbt_router_event(&f->router, data, len);
                if (obbt_cmd_done(data, len, OBBT_OP_RESET, &rs) == 1)
                    f->modeDue = 1; /* the reset is through: 0xff77 00 goes out in the next pass, ahead of the host's next command */
                if (f->nEvt++ < OBBT_TRACE_MAX || (obbt_evt_notable(data, len, &show) && f->nNote++ < OBBT_NOTE_MAX)) {
                    (void)obbt_evt_notable(data, len, &show);
                    ObbtHex(hex, sizeof hex, data, show < len ? show : len);
                    ObbtLog(f, "bthx evt len %u: %s", len, hex);
                }
            } else if (f->nAclIn++ < 8)
                ObbtLog(f, "bthx acl in ring %u len %u: %02x %02x %02x %02x", r->def->id, len, data[0], data[1], data[2], data[3]);
            d[*nd].req = req;
            d[*nd].st = STATUS_SUCCESS;
            d[*nd].info = w;
            (*nd)++;
            ObbtRxRequeue(f, r);
        }
    }
    ObbtScoRxLocked(f); /* copy out, requeue: streaming data never waits in the ring for a consumer */
}

VOID ObbtPump(POBBT_FDO f)
{
    OBBT_DONE d[OBBT_DONE_MAX];
    ULONG nd = 0, i;

    if (!f->ready || f->failed)
        return;
    WdfSpinLockAcquire(f->lock);
    ObbtPumpLocked(f, d, &nd);
    WdfSpinLockRelease(f->lock);
    for (i = 0; i < nd; i++) /* outside the lock: a completion routine may send the next request at once */
        WdfRequestCompleteWithInformation(d[i].req, d[i].st, d[i].info);
}

enum obbt_ring_ix ObbtRouteWrite(POBBT_FDO f, UCHAR type, const UCHAR *data, ULONG len)
{
    enum obbt_ring_ix k;

    if (type == OBBT_PKT_CMD) {
        if (obbt_cmd_opcode(data, len) == OBBT_OP_CREATE_CONN) { /* 0xff77 00 first: whatever turned the module's connection mode on again, this command is taken */
            WdfSpinLockAcquire(f->lock);
            f->modeDue = 1;
            WdfSpinLockRelease(f->lock);
        }
        return OBBT_HCI_TX;
    }
    WdfSpinLockAcquire(f->lock);
    k = obbt_router_acl(&f->router, data, len);
    WdfSpinLockRelease(f->lock);
    return k;
}

/* every write the rings hold, failed (D0Exit, failure) */
static VOID ObbtFailInflight(POBBT_FDO f)
{
    WDFREQUEST r[3 * OBBT_RING_MAX];
    ULONG n = 0, k, i;

    WdfSpinLockAcquire(f->lock);
    for (k = OBBT_HCI_TX; k < OBBT_NRINGS; k++) /* the sco rings carry no requests; the loop is over all of them anyway */
        for (i = 0; i < OBBT_RING_MAX; i++)
            if (f->ring[k].req[i]) {
                r[n++] = f->ring[k].req[i];
                f->ring[k].req[i] = NULL;
            }
    WdfSpinLockRelease(f->lock);
    for (i = 0; i < n; i++)
        WdfRequestComplete(r[i], STATUS_DEVICE_NOT_CONNECTED);
}

VOID ObbtTimer(WDFTIMER timer)
{
    POBBT_FDO f = ObbtGetFdo(WdfTimerGetParentObject(timer));
    ULONG ex, ipc;
    ULONGLONG now, ms;
    LONG p0, isr;

    if (!f->ready || f->failed)
        return;
    now = ObbtNowUs();
    WdfSpinLockAcquire(f->lock);
    if (f->lastTick)
        obbt_hist_add(&f->hTick, now - f->lastTick);
    f->lastTick = now;
    if (f->st.open && now - f->st.last > 400000)
        ObbtStreamEnd(f);
    WdfSpinLockRelease(f->lock);
    p0 = f->progress;
    ObbtPump(f); /* polled: the data path; with interrupts: the watchdog (the DPC and the request paths have done the work) */
    f->ticks++;
    /* the period follows what the interrupt is seen to do: slow once interrupts arrive, fast again when the timer keeps finding work nobody announced */
    isr = f->nIsr;
    if (f->intr && f->irqOn) {
        if (f->periodMs == 1) {
            if (isr >= OBBT_IRQ_PROVEN && !f->nFallback) {
                f->periodMs = OBBT_IRQ_PERIOD_MS;
                f->missed = 0;
                ObbtLog(f, "interrupts arrive (isr %ld dpc %ld): timer every %lu ms", isr, f->nDpc, f->periodMs);
            }
        } else if (f->progress != p0 && isr == f->isrAtTimer) {
            f->nMissed++;
            if (++f->missed >= OBBT_IRQ_MISSED) {
                f->periodMs = 1;
                f->nFallback++;
                ObbtLog(f, "the timer found work %lu times in a row with no interrupt (isr %ld): polling every 1 ms again", f->missed, isr);
            }
        } else if (isr != f->isrAtTimer)
            f->missed = 0;
    }
    f->isrAtTimer = isr;
    ms = now / 1000;
    if (ms - f->lastWatch >= 100) {
        f->lastWatch = ms;
        ex = ObbtRd(f, OBBT_R_EXEC_STAGE);
        ipc = ObbtRd(f, OBBT_R_IPC_STATUS);
        if (ex != OBBT_EXEC_OS || ipc != 2)
            ObbtFail(f, "exec_stage / ipc_status", ex, ipc);
    }
    if (ms - f->lastFlush >= 1000) {
        f->lastFlush = ms;
        WdfWorkItemEnqueue(f->work); /* log flush */
    }
    if (f->ready)
        WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(f->periodMs)); /* one-shot, re-armed: the period depends on the interrupt */
}

BOOLEAN ObbtIsr(WDFINTERRUPT intr, ULONG messageId)
{
    POBBT_FDO f = ObbtGetFdo(WdfInterruptGetDevice(intr));

    UNREFERENCED_PARAMETER(messageId);
    InterlockedIncrement(&f->nIsr);
    WdfInterruptQueueDpcForIsr(intr);
    return TRUE; /* a message interrupt is never shared */
}

VOID ObbtDpc(WDFINTERRUPT intr, WDFOBJECT device)
{
    POBBT_FDO f = ObbtGetFdo((WDFDEVICE)device);

    UNREFERENCED_PARAMETER(intr);
    InterlockedIncrement(&f->nDpc);
    KeSetEvent(&f->irqEvt, IO_NO_INCREMENT, FALSE);
    ObbtPump(f);
}

VOID ObbtWork(WDFWORKITEM work)
{
    POBBT_FDO f = ObbtGetFdo(WdfWorkItemGetParentObject(work));

    if (f->failed && f->ready) {
        InterlockedExchange(&f->ready, 0);
        WdfTimerStop(f->timer, TRUE);
        WdfTimerStop(f->timer, TRUE); /* a callback that ran past the first stop re-armed once */
        ObbtFailInflight(f);
        WdfSpinLockAcquire(f->lock);
        ObbtScoPoisonLocked(f);
        WdfSpinLockRelease(f->lock);
        WdfDeviceSetDeviceInterfaceState(f->device, &GUID_DEVINTERFACE_OBBT_SCO, NULL, FALSE);
        WdfIoQueuePurge(f->readEvt, NULL, NULL);
        WdfIoQueuePurge(f->readAcl, NULL, NULL);
        WdfIoQueuePurge(f->pend[OBBT_HCI_TX], NULL, NULL);
        WdfIoQueuePurge(f->pend[OBBT_ACL_TX], NULL, NULL);
        WdfIoQueuePurge(f->pend[OBBT_LE_TX], NULL, NULL);
        ObbtLog(f, "failed: exec_stage %u ipc_status %u; device set failed (a chip reset needs EL2)", ObbtRd(f, OBBT_R_EXEC_STAGE),
                ObbtRd(f, OBBT_R_IPC_STATUS));
        ObbtFlushLog(f);
        WdfDeviceSetFailed(f->device, WdfDeviceFailedNoRestart);
        return;
    }
    ObbtFlushLog(f);
}

/* ---- power-up ------------------------------------------------------------------------------------------------------------------- */

/* warm: the transport was taken over from a D3 or from an earlier device instance. The controller has its address, its InitDone and its seed since the
 * main-stage start, so only the self-test runs: its HCI_Reset ends whatever the last host left (links, scans, filters). */
static NTSTATUS ObbtVendorInit(POBBT_FDO f, BOOLEAN warm)
{
    u8 p[24], rsp[32], s;
    u32 n = 0;
    NTSTATUS st;
    ULONGLONG t0;

    if (!warm) {
        if (f->bdOk) {
            t0 = ObbtNowMs();
            st = ObbtCmdSync(f, 0xfc06, f->bd, 6, NULL, 0, &n, &s);
            ObbtLog(f, "0xfc06 Write_BD_ADDR: status 0x%02x (0x%08x) %llu ms", s, st, ObbtNowMs() - t0);
            if (!NT_SUCCESS(st))
                return st;
        } else
            ObbtLog(f, "0xfc06 skipped: no apple,bd-address");
        RtlFillMemory(p, 16, 0xff);
        t0 = ObbtNowMs();
        st = ObbtCmdSync(f, 0xff0b, p, 16, NULL, 0, &n, &s);
        ObbtLog(f, "0xff0b InitDone: status 0x%02x (0x%08x) %llu ms", s, st, ObbtNowMs() - t0);
        if (!NT_SUCCESS(st))
            return st;
        st = BCryptGenRandom(NULL, p, sizeof p, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (!NT_SUCCESS(st)) {
            ObbtLog(f, "BCryptGenRandom 0x%08x", st);
            return st;
        }
        t0 = ObbtNowMs();
        st = ObbtCmdSync(f, 0xfe44, p, 24, NULL, 0, &n, &s);
        RtlSecureZeroMemory(p, sizeof p);
        ObbtLog(f, "0xfe44 SetRandomSeed: status 0x%02x (0x%08x) %llu ms", s, st, ObbtNowMs() - t0);
        if (!NT_SUCCESS(st))
            return st;

    } else
        ObbtLog(f, "0xfc06 / 0xff0b / 0xfe44 not sent again: the controller was initialised at the main-stage start");
    /* self-test, before bthport's own: the controller answers through this driver's rings */
    st = ObbtCmdSync(f, 0x0c03, NULL, 0, NULL, 0, &n, &s);
    ObbtLog(f, "selftest HCI_Reset: status 0x%02x (0x%08x)", s, st);
    if (!NT_SUCCESS(st))
        return st;
    /* what follows every completed HCI_Reset of the host and precedes its HCI_Create_Connection (ObbtPumpLocked): here it shows in the log whether the module takes it. Not fatal: discovery works without. */
    p[0] = 0;
    st = ObbtCmdSync(f, OBBT_OP_CONN_MODE, p, 1, NULL, 0, &n, &s);
    ObbtLog(f, "0xff77 00 (standard HCI_Create_Connection allowed): status 0x%02x (0x%08x)", s, st);
    n = 0;
    st = ObbtCmdSync(f, 0x1001, NULL, 0, rsp, sizeof rsp, &n, &s);
    if (NT_SUCCESS(st) && n >= 14)
        ObbtLog(f, "selftest Read_Local_Version: hci_ver %u hci_rev 0x%04x lmp_ver %u manufacturer 0x%04x lmp_subver 0x%04x", rsp[6],
                rsp[7] | rsp[8] << 8, rsp[9], rsp[10] | rsp[11] << 8, rsp[12] | rsp[13] << 8);
    else
        ObbtLog(f, "selftest Read_Local_Version: status 0x%02x (0x%08x) len %u", s, st, n);
    n = 0;
    st = ObbtCmdSync(f, 0x1009, NULL, 0, rsp, sizeof rsp, &n, &s);
    if (NT_SUCCESS(st) && n >= 12)
        ObbtLog(f, "selftest Read_BD_ADDR: %02X:%02X:%02X:%02X:%02X:%02X", rsp[11], rsp[10], rsp[9], rsp[8], rsp[7], rsp[6]);
    else
        ObbtLog(f, "selftest Read_BD_ADDR: status 0x%02x (0x%08x)", s, st);
    return STATUS_SUCCESS;
}

/* ---- the transport outside a device instance and across D3 (obbt_core.h, struct obbt_keep) -------------------------------------- */

static struct obbt_keep *ObbtKeep(POBBT_FDO f)
{
    return (struct obbt_keep *)(f->va + f->size - OBBT_KEEP_SZ);
}

static NTSTATUS ObbtBringUp(POBBT_FDO f, BOOLEAN warm);

/* D0 exit (the timer is stopped, interrupts are off, the in-flight writes are failed): the host's ring indices go into the buffer's record. Nothing is said
 * to the module and no ring is closed. Not parked when the function left its os stage or the driver saw a broken index: then only a reset helps. */
static VOID ObbtPark(POBBT_FDO f)
{
    struct obbt_keep *k;
    ULONG ex, ipc, i;

    if (!f->va || !f->bar || !f->attached)
        return;
    f->attached = FALSE;
    k = ObbtKeep(f);
    ex = ObbtRd(f, OBBT_R_EXEC_STAGE);
    ipc = ObbtRd(f, OBBT_R_IPC_STATUS);
    if (ex != OBBT_EXEC_OS || ipc != 2 || f->failed) {
        ObbtLog(f, "the transport is not parked: exec_stage %lu ipc_status %lu failed %ld (the function needs a reset)", ex, ipc, f->failed);
        return;
    }
    WdfSpinLockAcquire(f->lock);
    k->mtrHead = f->mtrHead;
    k->mcrTail = f->mcrTail;
    for (i = 0; i < OBBT_NRINGS; i++) {
        k->head[i] = f->ring[i].head;
        k->tail[i] = f->ring[i].tail;
    }
    k->parks++;
    KeMemoryBarrier();
    k->state = OBBT_KEEP_PARKED;
    WdfSpinLockRelease(f->lock);
    ObbtLog(f, "transport parked (%u): mtr %u mcr %u; hci-rx %u/%u acl-rx %u/%u hci-tx %u/%u acl-tx %u/%u (host head/tail)", k->parks, k->mtrHead, k->mcrTail,
            k->head[OBBT_HCI_RX], k->tail[OBBT_HCI_RX], k->head[OBBT_ACL_RX], k->tail[OBBT_ACL_RX], k->head[OBBT_HCI_TX], k->tail[OBBT_HCI_TX],
            k->head[OBBT_ACL_TX], k->tail[OBBT_ACL_TX]);
}

/* A parked transport is taken over (obbt_keep_check passed): after a D3 of this device instance, or by a new instance after a device restart. The rings go on
 * from the record; what the module completed or delivered while nobody ran them is dropped (a transmit element's request was failed at D0 exit, a receive
 * element is queued empty again), then the controller is initialised as after a main-stage start: its HCI_Reset ends whatever the last host left. */
static NTSTATUS ObbtResume(POBBT_FDO f)
{
    struct obbt_keep *keep = ObbtKeep(f);
    ULONG k, i, nRx = 0, nTx = 0, nMcr = 0;
    u16 t;

    keep->state = OBBT_KEEP_LIVE;
    KeMemoryBarrier();
    for (k = 0; k < OBBT_NRINGS; k++) {
        OBBT_RING *r = &f->ring[k];

        r->def = &obbt_rings[k];
        r->va = f->va + f->off[k];
        r->head = keep->head[k];
        r->tail = keep->tail[k];
        r->seen = 0;
        for (i = 0; i < OBBT_RING_MAX; i++)
            r->req[i] = NULL;
    }
    f->mtrHead = keep->mtrHead;
    f->mcrTail = keep->mcrTail;
    f->modeDue = f->modeWait = 0;
    RtlZeroMemory(&f->router, sizeof f->router);
    RtlZeroMemory(f->audio, sizeof f->audio);
    RtlZeroMemory(&f->st, sizeof f->st);
    ObbtScoInit(f);
    f->airHead = f->airTail = 0;
    f->lastTick = 0;
    t = *ObbtIdx(f, OBBT_IDX_CR_HEAD, 0);
    while (t < OBBT_MSG_N && f->mcrTail != t) { /* module events on the MCR: no message of this start is in flight */
        f->mcrTail = obbt_next(f->mcrTail, OBBT_MSG_N);
        nMcr++;
    }
    *ObbtIdx(f, OBBT_IDX_CR_TAIL, 0) = f->mcrTail;
    f->attached = TRUE;
    for (k = 0; k < OBBT_NRINGS; k++) {
        OBBT_RING *r = &f->ring[k];

        if (!ObbtTailOk(f, r, &t))
            return STATUS_DEVICE_PROTOCOL_ERROR;
        KeMemoryBarrier();
        while (r->tail != t) {
            if (r->def->rx) {
                ObbtRxRequeue(f, r);
                nRx++;
            } else {
                r->tail = obbt_next(r->tail, r->def->n);
                nTx++;
            }
        }
    }
    ObbtLog(f, "the running transport is taken over (parked %u time(s)): mtr %u mcr %u; dropped: %lu received elements, %lu transmit completions, %lu on the MCR",
            keep->parks, f->mtrHead, f->mcrTail, nRx, nTx, nMcr);
    return ObbtBringUp(f, TRUE);
}

static NTSTATUS ObbtStart(POBBT_FDO f)
{
    ULONG ex, ipc, k, i, chk, mode;
    ULONGLONG c1;
    u8 m[OBBT_OPEN_LEN], ctx0[OBBT_CTX_SIZE];
    NTSTATUS st;
    struct obbt_keep *keep = ObbtKeep(f);
    static const char *names[OBBT_NRINGS] = {"hci-rx", "acl-rx", "le-rx", "sco-rx", "hci-tx", "acl-tx", "le-tx", "sco-tx"};

    ex = ObbtRd(f, OBBT_R_EXEC_STAGE);
    ipc = ObbtRd(f, OBBT_R_IPC_STATUS);
    chk = obbt_keep_check(keep, f->va, f->size);
    mode = obbt_start_mode(ex, ipc, chk);
    ObbtLog(f, "start: exec_stage %lu ipc_status %lu; the buffer's record: state %u, check %lu: %s", ex, ipc, keep->state, chk,
            mode == OBBT_START_COLD ? "main-stage start" : mode == OBBT_START_WARM ? "the running transport is taken over" : "no start");
    if (ex != OBBT_EXEC_OS) {
        ObbtLog(f, "exec_stage %u, not 2 (os): no start", ex);
        return STATUS_DEVICE_NOT_READY;
    }
    if (mode == OBBT_START_NONE) {
        ObbtLog(f, "ipc_status %u and no parked transport to take over: the function needs a reset (reboot)", ipc);
        return STATUS_DEVICE_NOT_READY;
    }
    if (mode == OBBT_START_WARM)
        return ObbtResume(f);
    keep->state = OBBT_KEEP_IDLE;
    RtlZeroMemory(f->va, f->size - OBBT_KEEP_SZ);
    obbt_ctx_build(f->va, f->dev);
    for (k = 0; k < OBBT_NRINGS; k++) {
        f->ring[k].def = &obbt_rings[k];
        f->ring[k].va = f->va + f->off[k];
        f->ring[k].head = f->ring[k].tail = 0;
        for (i = 0; i < OBBT_RING_MAX; i++)
            f->ring[k].req[i] = NULL;
    }
    f->mtrHead = f->mcrTail = 0;
    f->modeDue = f->modeWait = 0;
    RtlZeroMemory(&f->router, sizeof f->router);
    RtlZeroMemory(f->audio, sizeof f->audio);
    RtlZeroMemory(&f->st, sizeof f->st);
    ObbtScoInit(f);
    f->airHead = f->airTail = 0;
    f->lastTick = 0;
    for (k = 0; k < OBBT_NRINGS; k++)
        f->ring[k].seen = 0;
    KeMemoryBarrier();

    RtlCopyMemory(ctx0, f->va, sizeof ctx0);
    ObbtLog(f, "context info at device 0x%llx (pa 0x%llx, dma-offset 0x%llx), %u bytes:", f->dev, f->pa, f->dmaOffset, OBBT_CTX_SIZE);
    ObbtDump(f, "ctx", ctx0, sizeof ctx0);
    ObbtFlushLog(f); /* the lines above survive a hang in what follows */

    /* v1.0.5: the order of v1 and of the EL2 probe again (control 1, status 1, registers, control 2, nothing in between): the gap and the early register
     * write of 1.0.2 .. 1.0.4 were diagnostics for a fault that was the buffer's address */
    keep->state = OBBT_KEEP_LIVE; /* from here the module has the buffer */
    KeMemoryBarrier();
    c1 = ObbtControl(f, 1, 0);
    if (!ObbtWaitStatus(f, "control 1", 1, 2000, &ipc)) {
        ObbtLog(f, "ipc_status %u 2 s after control 1", ipc);
        return STATUS_IO_TIMEOUT;
    }
    ObbtProgramRegs(f);
    if (RtlCompareMemory(ctx0, f->va, sizeof ctx0) != sizeof ctx0) { /* what the module fetches next is what was dumped */
        ObbtLog(f, "context info CHANGED since the dump:");
        ObbtDump(f, "ctx now", f->va, OBBT_CTX_SIZE);
    }
    ObbtControl(f, 2, c1);
    if (!ObbtWaitStatus(f, "control 2", 2, 2000, &ipc)) {
        ObbtLog(f, "ipc_status %u 2 s after control 2", ipc);
        return STATUS_IO_TIMEOUT;
    }
    KeMemoryBarrier();
    ObbtLog(f, "main stage up: ipc_status 2 exec_stage %u peripheral info %08x %08x %08x %08x", ObbtRd(f, OBBT_R_EXEC_STAGE),
            *(volatile ULONG *)(f->va + OBBT_PERIPH_OFF), *(volatile ULONG *)(f->va + OBBT_PERIPH_OFF + 4),
            *(volatile ULONG *)(f->va + OBBT_PERIPH_OFF + 8), *(volatile ULONG *)(f->va + OBBT_PERIPH_OFF + 12));

    for (k = 0; k < OBBT_NRINGS; k++) {
        OBBT_RING *r = &f->ring[k];

        obbt_open_msg(m, r->def, f->dev + f->off[k]);
        st = ObbtMsg(f, names[k], m, sizeof m);
        if (!NT_SUCCESS(st)) {
            ObbtLog(f, "%s open failed 0x%08x", names[k], st);
            return st;
        }
        if (r->def->rx) {
            for (i = 0; i + 1u < r->def->n; i++)
                obbt_td(r->va + i * obbt_esz(r->def), 0, 0, OBBT_NO_ADDR, (u16)i);
            r->head = (u16)(r->def->n - 1u);
            ObbtRing(f, r);
        }
        if (k == OBBT_SCO_RX || k == OBBT_SCO_TX) /* the required start line: id, elements, in-place footer (SCO-SPEC 6.1) */
            ObbtLog(f, "%s open ok: id %u, %u elements, %u-byte in-place footer", names[k], r->def->id, r->def->n, r->def->footer);
    }
    ObbtLog(f, "rings open; exec_stage %u ipc_status %u", ObbtRd(f, OBBT_R_EXEC_STAGE), ObbtRd(f, OBBT_R_IPC_STATUS));
    f->attached = TRUE;
    return ObbtBringUp(f, FALSE);
}

/* the controller's init over the rings and the SCO interface: the end of a start and of a take-over alike */
static NTSTATUS ObbtBringUp(POBBT_FDO f, BOOLEAN warm)
{
    NTSTATUS st = ObbtVendorInit(f, warm);

    if (NT_SUCCESS(st)) {
        f->scoIfActive = TRUE; /* the direct interface exists only with the whole data path up (DESIGN 2) */
        WdfDeviceSetDeviceInterfaceState(f->device, &GUID_DEVINTERFACE_OBBT_SCO, NULL, TRUE);
        ObbtLog(f, "sco interface enabled (all rings open, vendor init done)");
    }
    return st;
}

NTSTATUS ObbtD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    POBBT_FDO f = ObbtGetFdo(device);

    UNREFERENCED_PARAMETER(previous);
    if (!f->bar || !f->va) {
        ObbtFlushLog(f);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS; /* the start runs once interrupts are on (ObbtD0PostIrq), so its waits can take the MSI */
}

NTSTATUS ObbtD0PostIrq(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    POBBT_FDO f = ObbtGetFdo(device);
    NTSTATUS st;

    UNREFERENCED_PARAMETER(previous);
    KeClearEvent(&f->irqEvt);
    InterlockedExchange(&f->irqOn, f->intr ? 1 : 0);
    f->periodMs = 1;
    f->missed = f->nMissed = f->nFallback = 0;
    f->isrAtTimer = f->nIsr;
    st = ObbtStart(f);
    ObbtLog(f, "start: interrupt %s, isr %ld dpc %ld during the start, waits ended by irq %lu by timeout %lu", f->intr ? "msi" : "none", f->nIsr, f->nDpc,
            f->nWaitIrq, f->nWaitTimeout);
    if (NT_SUCCESS(st)) {
        f->ticks = 0;
        f->lastWatch = f->lastFlush = ObbtNowUs() / 1000;
        InterlockedExchange(&f->failed, 0);
        InterlockedExchange(&f->ready, 1);
        WdfTimerStart(f->timer, WDF_REL_TIMEOUT_IN_MS(1));
        ObbtLog(f, "radio up: BthX paths open, polling every 1 ms%s", f->intr ? " until interrupts are seen to arrive" : "");
    } else
        ObbtLog(f, "start failed 0x%08x", st);
    ObbtFlushLog(f);
    return st;
}

NTSTATUS ObbtD0PreIrqOff(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    POBBT_FDO f = ObbtGetFdo(device);

    UNREFERENCED_PARAMETER(target);
    InterlockedExchange(&f->irqOn, 0);
    return STATUS_SUCCESS;
}

NTSTATUS ObbtD0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    POBBT_FDO f = ObbtGetFdo(device);

    InterlockedExchange(&f->ready, 0);
    WdfTimerStop(f->timer, TRUE);
    WdfTimerStop(f->timer, TRUE); /* a callback that ran past the first stop re-armed once */
    ObbtFailInflight(f);
    WdfSpinLockAcquire(f->lock);
    ObbtScoPoisonLocked(f); /* an obbtaud stream alive across D0 gets DEVICE_NOT_CONNECTED and re-arms at the next D0 */
    WdfSpinLockRelease(f->lock);
    WdfDeviceSetDeviceInterfaceState(f->device, &GUID_DEVINTERFACE_OBBT_SCO, NULL, FALSE);
    ObbtPark(f); /* the next D0 entry (of this instance after a D3, or of the next one after a device restart) goes on with the rings */
    ObbtLog(f, "D0 exit to D%d: rings left open, timer stopped", (int)target - 1);
    ObbtFlushLog(f);
    return STATUS_SUCCESS;
}

/* ---- PnP ------------------------------------------------------------------------------------------------------------------------ */

/* _DSD by IOCTL_ACPI_EVAL_METHOD_V2 (64-bit integers), else V1 (32-bit: the 2^40 dma-offset and the 48-bit address do not fit, run
 * wlan2-k7). Returns the bytes in out, 0 on failure. */
static ULONG ObbtEvalDsd(POBBT_FDO f, PUCHAR out, ULONG cap, BOOLEAN v2)
{
    ACPI_EVAL_INPUT_BUFFER in1;
    ACPI_EVAL_INPUT_BUFFER_V2 in2;
    WDF_MEMORY_DESCRIPTOR di, dout;
    ULONG_PTR got = 0;
    NTSTATUS st;

    RtlZeroMemory(out, cap);
    if (v2) {
        RtlZeroMemory(&in2, sizeof in2);
        in2.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE_V2;
        RtlCopyMemory(in2.MethodName, "_DSD", 4);
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&di, &in2, sizeof in2);
    } else {
        RtlZeroMemory(&in1, sizeof in1);
        in1.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
        RtlCopyMemory(in1.MethodName, "_DSD", 4);
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&di, &in1, sizeof in1);
    }
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&dout, out, cap);
    st = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(f->device), NULL, v2 ? IOCTL_ACPI_EVAL_METHOD_V2 : IOCTL_ACPI_EVAL_METHOD,
                                           &di, &dout, NULL, &got);
    if (!NT_SUCCESS(st)) {
        ObbtLog(f, "_DSD %s: 0x%08x", v2 ? "V2" : "V1", st);
        return 0;
    }
    return (ULONG)got;
}

/* a 64-bit _DSD integer: whole when ACPI.sys gives 8 bytes, else from its "-lo" and "-hi" halves (WlanPt.c publishes both) */
static BOOLEAN ObbtDsd64(const UCHAR *out, ULONG got, const char *name, u64 *val, u32 *how)
{
    char n[40];
    u64 lo = 0, hi = 0;
    u32 w = 0, w2 = 0;

    if (obbt_dsd_int(out, got, name, val, &w) == 0 && w == 8) {
        *how = 8;
        return TRUE;
    }
    if (!NT_SUCCESS(RtlStringCbPrintfA(n, sizeof n, "%s-lo", name)) || obbt_dsd_int(out, got, n, &lo, &w) != 0 ||
        !NT_SUCCESS(RtlStringCbPrintfA(n, sizeof n, "%s-hi", name)) || obbt_dsd_int(out, got, n, &hi, &w2) != 0) {
        *how = 0;
        return FALSE;
    }
    *val = (lo & 0xffffffffull) | (hi & 0xffffffffull) << 32;
    *how = 4;
    return TRUE;
}

static VOID ObbtReadDsd(POBBT_FDO f)
{
    PUCHAR out;
    u64 v = 0;
    u32 how = 0, i, got;
    BOOLEAN v2 = TRUE;

    f->dmaOffset = OBBT_DMA_OFFSET_DEFAULT;
    f->bdOk = FALSE;
    out = (PUCHAR)ExAllocatePool2(POOL_FLAG_PAGED, 2048, OBBT_TAG);
    if (!out)
        return;
    got = ObbtEvalDsd(f, out, 2048, TRUE);
    if (!got) {
        v2 = FALSE;
        got = ObbtEvalDsd(f, out, 2048, FALSE);
    }
    if (got && ObbtDsd64(out, got, "apple,dma-offset", &v, &how) && v)
        f->dmaOffset = v;
    ObbtLog(f, "_DSD %s %u bytes: apple,dma-offset (%s) 0x%llx -> 0x%llx", v2 ? "V2" : "V1", got,
            how == 8 ? "64-bit" : how == 4 ? "halves" : "absent", v, f->dmaOffset);
    v = 0;
    if (got && ObbtDsd64(out, got, "apple,bd-address", &v, &how) && (v & 0xffffffffffffull)) {
        for (i = 0; i < 6; i++)
            f->bd[i] = (UCHAR)(v >> (8 * i));
        f->bdOk = TRUE;
    }
    ObbtLog(f, "_DSD apple,bd-address: %s, 0xfc06 bytes %02x %02x %02x %02x %02x %02x", f->bdOk ? (how == 8 ? "64-bit" : "halves") : "absent",
            f->bd[0], f->bd[1], f->bd[2], f->bd[3], f->bd[4], f->bd[5]);
    ExFreePoolWithTag(out, OBBT_TAG);
}

/* The module reads a host address with bit 32 cleared (bt10: every start whose context address had bit 32 set failed, a completer abort when the address without
 * the bit was unmapped, a garbage context when it was mapped; every start with the bit clear passed). So the whole buffer lies at device addresses with bit 32
 * clear: nothing the module is given (context info, index arrays, rings, out-of-line messages) is outside it. */
static BOOLEAN ObbtDevOk(u64 dev, u32 size)
{
    return !(dev >> 32 & 1) && !((dev + size - 1) >> 32 & 1);
}

/* Windows has no IOMMU for this device (logical = physical, device = physical - dma-offset), so the buffer is asked for by physical range: the 4 GiB of every
 * 8 GiB of the device address space where bit 32 is clear, from the top of the module's 40 bits down (the guest's RAM is where it is; a range without RAM
 * fails at once). The first 2 GiB of device addresses are EL2's. */
static NTSTATUS ObbtAllocBuffer(POBBT_FDO f)
{
    PHYSICAL_ADDRESS lo, hi, bound;
    LONG k;
    PVOID p;

    bound.QuadPart = 0;
    for (k = 127; k >= 0; k--) {
        u64 d0 = (u64)k << 33, start = d0 < OBBT_EL2_HI ? OBBT_EL2_HI : d0;

        lo.QuadPart = (LONGLONG)(f->dmaOffset + start);
        hi.QuadPart = (LONGLONG)(f->dmaOffset + d0 + 0xffffffffull);
        p = MmAllocateContiguousMemorySpecifyCache(f->size, lo, hi, bound, MmCached);
        if (!p)
            continue;
        f->mem = p;
        f->va = (PUCHAR)p;
        f->pa = (u64)MmGetPhysicalAddress(p).QuadPart;
        return STATUS_SUCCESS;
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

/* a new buffer: its record says that the module does not have it yet */
static VOID ObbtKeepInit(POBBT_FDO f)
{
    struct obbt_keep *k = ObbtKeep(f);

    RtlZeroMemory(k, OBBT_KEEP_SZ);
    k->magic = OBBT_KEEP_MAGIC;
    k->ver = OBBT_KEEP_VER;
    k->size = f->size;
    k->va = (u64)(ULONG_PTR)f->va;
    k->pa = f->pa;
    k->dev = f->pa - f->dmaOffset;
}

/* Where the buffer is, for the next device instance of this boot: REG_BINARY obbt.Buffer of the volatile key HKLM\SYSTEM\CurrentControlSet\Control\OpenBoot
 * (gone with the boot, as the buffer is; outside the device's and the driver's own keys, which an uninstall removes). obwlan keeps its buffer the same way. */
typedef struct _OBBT_KEEP_REC {
    u32 magic, ver;
    u64 va, pa;
    u32 size, pad;
} OBBT_KEEP_REC;

static NTSTATUS ObbtKeepKey(BOOLEAN create, WDFKEY *key)
{
    DECLARE_CONST_UNICODE_STRING(name, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\OpenBoot");

    return create ? WdfRegistryCreateKey(NULL, &name, KEY_READ | KEY_WRITE, REG_OPTION_VOLATILE, NULL, WDF_NO_OBJECT_ATTRIBUTES, key)
                  : WdfRegistryOpenKey(NULL, &name, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, key);
}

static VOID ObbtKeepRecord(POBBT_FDO f)
{
    DECLARE_CONST_UNICODE_STRING(val, L"obbt.Buffer");
    OBBT_KEEP_REC r;
    WDFKEY key;
    NTSTATUS st;

    RtlZeroMemory(&r, sizeof r);
    r.magic = OBBT_KEEP_MAGIC;
    r.ver = OBBT_KEEP_VER;
    r.va = (u64)(ULONG_PTR)f->va;
    r.pa = f->pa;
    r.size = f->size;
    st = ObbtKeepKey(TRUE, &key);
    if (NT_SUCCESS(st)) {
        st = WdfRegistryAssignValue(key, &val, REG_BINARY, sizeof r, &r);
        WdfRegistryClose(key);
    }
    if (!NT_SUCCESS(st))
        ObbtLog(f, "the buffer's address is not kept (0x%08x): a device restart will need a reboot", st);
}

/* the buffer an earlier device instance of this boot left: taken only when the address is mapped kernel memory at the recorded physical address and carries
 * its own record (f->size and f->dmaOffset are set) */
static BOOLEAN ObbtKeepFind(POBBT_FDO f)
{
    DECLARE_CONST_UNICODE_STRING(val, L"obbt.Buffer");
    OBBT_KEEP_REC r;
    WDFKEY key;
    ULONG len = 0, type = 0;
    NTSTATUS st;
    PUCHAR va;
    const struct obbt_keep *k;

    if (!NT_SUCCESS(ObbtKeepKey(FALSE, &key)))
        return FALSE;
    st = WdfRegistryQueryValue(key, &val, sizeof r, &r, &len, &type);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(st) || len != sizeof r || type != REG_BINARY || r.magic != OBBT_KEEP_MAGIC)
        return FALSE;
    va = (PUCHAR)(ULONG_PTR)r.va;
    if (r.ver != OBBT_KEEP_VER || r.size != f->size || (r.va >> 48) != 0xffffu || (r.va & (PAGE_SIZE - 1)) || !MmIsAddressValid(va) ||
        !MmIsAddressValid(va + f->size - OBBT_KEEP_SZ) || (u64)MmGetPhysicalAddress(va).QuadPart != r.pa ||
        (u64)MmGetPhysicalAddress(va + f->size - OBBT_KEEP_SZ).QuadPart != r.pa + f->size - OBBT_KEEP_SZ) {
        ObbtLog(f, "a kept buffer is recorded (version %u, 0x%x bytes) and is not this build's or not there: not used", r.ver, r.size);
        return FALSE;
    }
    k = (const struct obbt_keep *)(va + f->size - OBBT_KEEP_SZ);
    if (k->magic != OBBT_KEEP_MAGIC || k->ver != OBBT_KEEP_VER || k->size != f->size || k->va != r.va || k->pa != r.pa || k->dev != r.pa - f->dmaOffset) {
        ObbtLog(f, "the kept buffer does not carry its record: not used");
        return FALSE;
    }
    f->mem = va;
    f->va = va;
    f->pa = r.pa;
    return TRUE;
}

static VOID ObbtFdoCleanup(WDFOBJECT device)
{
    POBBT_FDO f = ObbtGetFdo((WDFDEVICE)device);

    if (f->scoIfActive) /* a surprise removal with the interface still enabled: the state must not outlive the FDO */
        WdfDeviceSetDeviceInterfaceState(f->device, &GUID_DEVINTERFACE_OBBT_SCO, NULL, FALSE);
    /* The buffer is NOT freed: the module's transport runs on it (context, index arrays, in-place rings) until the function is reset, whatever happens to
     * this device object. The next device instance finds it by the address ObbtKeepRecord left (v1.1.0 and older freed it here: the module then wrote
     * into memory Windows had given to someone else). */
    f->mem = NULL;
    f->va = NULL;
}

NTSTATUS ObbtPrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    POBBT_FDO f = ObbtGetFdo(device);
    ULONG i, n = WdfCmResourceListGetCount(translated);
    NTSTATUS st;

    for (i = 0; i < n && !f->bar; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);

        if (d && d->Type == CmResourceTypeMemory && d->u.Memory.Length >= 0x2000) {
            f->bar = (volatile ULONG *)MmMapIoSpaceEx(d->u.Memory.Start, d->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
            f->barLen = d->u.Memory.Length;
            ObbtLog(f, "BAR0 0x%llx len 0x%x mapped %s", d->u.Memory.Start.QuadPart, d->u.Memory.Length, f->bar ? "ok" : "FAILED");
        }
    }
    for (i = 0; i < n && !f->intr; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);
        WDF_INTERRUPT_CONFIG ic;

        if (!d || d->Type != CmResourceTypeInterrupt)
            continue;
        if (!(d->Flags & CM_RESOURCE_INTERRUPT_MESSAGE)) { /* a line interrupt is not taken: nothing here deasserts one */
            ObbtLog(f, "interrupt: line level %u vector 0x%x: not used", d->u.Interrupt.Level, d->u.Interrupt.Vector);
            continue;
        }
        WDF_INTERRUPT_CONFIG_INIT(&ic, ObbtIsr, ObbtDpc);
        ic.InterruptRaw = WdfCmResourceListGetDescriptor(raw, i);
        ic.InterruptTranslated = d;
        /* no attributes: an interrupt's parent is always the device, and a ParentObject given here is refused (0xc020020f, run wlan2-n4) */
        st = WdfInterruptCreate(device, &ic, WDF_NO_OBJECT_ATTRIBUTES, &f->intr);
        ObbtLog(f, "interrupt: message %u vector 0x%x, count %u: 0x%08x", d->u.MessageInterrupt.Translated.Level, d->u.MessageInterrupt.Translated.Vector,
                d->u.MessageInterrupt.Raw.MessageCount, st);
        if (!NT_SUCCESS(st))
            f->intr = NULL;
    }
    if (!f->intr)
        ObbtLog(f, "no interrupt resource: polled every 1 ms");
    if (!f->bar) {
        ObbtLog(f, "no memory resource");
        ObbtFlushLog(f);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    ObbtReadDsd(f);

    if (!f->mem) {
        f->size = obbt_layout(f->off) + OBBT_KEEP_SZ;
        if (ObbtKeepFind(f))
            ObbtLog(f, "common buffer: the one an earlier device instance of this boot left is taken");
        else {
            st = ObbtAllocBuffer(f);
            if (!NT_SUCCESS(st)) {
                ObbtLog(f, "no contiguous buffer of 0x%x bytes at a device address with bit 32 clear: 0x%08x", f->size, st);
                ObbtFlushLog(f);
                return st;
            }
            ObbtKeepInit(f);
            ObbtKeepRecord(f);
        }
    }
    /* Windows has no IOMMU for this device: logical = physical. The device sees PA - dma-offset (DART stream 3, EL2). */
    if (f->pa < f->dmaOffset || f->pa - f->dmaOffset + f->size > (1ull << 40) ||
        (f->pa - f->dmaOffset < OBBT_EL2_HI && f->pa - f->dmaOffset + f->size > OBBT_EL2_LO) || (f->pa & 0xfff) ||
        (f->pa - f->dmaOffset <= OBBT_MSI_DOORBELL && f->pa - f->dmaOffset + f->size > OBBT_MSI_DOORBELL) || !ObbtDevOk(f->pa - f->dmaOffset, f->size)) {
        ObbtLog(f, "common buffer at 0x%llx is not reachable with dma-offset 0x%llx", f->pa, f->dmaOffset);
        ObbtFlushLog(f);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    f->dev = f->pa - f->dmaOffset;
    ObbtLog(f, "common buffer 0x%x bytes at pa 0x%llx device 0x%llx", f->size, f->pa, f->dev);
    ObbtFlushLog(f);
    return STATUS_SUCCESS;
}

NTSTATUS ObbtReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
    POBBT_FDO f = ObbtGetFdo(device);

    UNREFERENCED_PARAMETER(translated);
    if (f->bar) {
        MmUnmapIoSpace((PVOID)f->bar, f->barLen);
        f->bar = NULL;
    }
    return STATUS_SUCCESS;
}

/* the REG_DWORD Attempt of the device's hardware key: this instance's number (0 on the first), the stored value counted up */
static VOID ObbtAttempt(POBBT_FDO f)
{
    WDFKEY key;
    ULONG n = 0;
    DECLARE_CONST_UNICODE_STRING(name, L"Attempt");

    f->attempt = 0;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(f->device, PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE | KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &n)))
        f->attempt = n;
    (void)WdfRegistryAssignULong(key, &name, f->attempt + 1);
    WdfRegistryClose(key);
}

NTSTATUS ObbtDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_TIMER_CONFIG tc;
    WDF_WORKITEM_CONFIG wc;
    WDF_IO_QUEUE_CONFIG qc;
    WDFDEVICE device;
    POBBT_FDO f;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = ObbtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = ObbtReleaseHardware;
    pnp.EvtDeviceD0Entry = ObbtD0Entry;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled = ObbtD0PostIrq;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled = ObbtD0PreIrqOff;
    pnp.EvtDeviceD0Exit = ObbtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBBT_FDO);
    attr.EvtCleanupCallback = ObbtFdoCleanup;
    st = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(st))
        return st;
    f = ObbtGetFdo(device);
    f->device = device;
    f->tune = OBBT_TUNE_DEFAULT;

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    st = WdfSpinLockCreate(&attr, &f->lock);
    if (NT_SUCCESS(st))
        st = WdfSpinLockCreate(&attr, &f->logLock);
    if (!NT_SUCCESS(st))
        return st;

    KeInitializeEvent(&f->irqEvt, SynchronizationEvent, FALSE);
    f->periodMs = 1;
    /* v1.1.0: the private SCO interface for obbtaud — created here, enabled only once every ring (SCO included)
     * is open (ObbtStart); the queue answers the interface query inline and never pends a request */
    st = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_OBBT_SCO, NULL);
    if (NT_SUCCESS(st)) {
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
        qc.PowerManaged = WdfFalse;
        qc.EvtIoDeviceControl = ObbtScoQueryDispatch;
        st = WdfIoQueueCreate(device, &qc, WDF_NO_OBJECT_ATTRIBUTES, &f->scoQueue);
    }
    if (!NT_SUCCESS(st))
        return st;
    WDF_TIMER_CONFIG_INIT(&tc, ObbtTimer); /* one-shot, re-armed by its callback */
    tc.AutomaticSerialization = FALSE;
    tc.UseHighResolutionTimer = WdfTrue;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    st = WdfTimerCreate(&tc, &attr, &f->timer);
    if (!NT_SUCCESS(st))
        return st;

    WDF_WORKITEM_CONFIG_INIT(&wc, ObbtWork);
    wc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    st = WdfWorkItemCreate(&wc, &attr, &f->work);
    if (!NT_SUCCESS(st))
        return st;

    ObbtAttempt(f);
    ObbtLog(f, "obbt v" OBBT_VERSION " (ACIPC 0x300, MSI + DPC when the interrupt works, polled otherwise) device add, attempt %lu; S-lines S00..S%02u and Timing* values carry the audio timing", f->attempt,
            OBBT_SLOG_LINES - 1);
    return ObbtCreatePdo(device);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, ObbtDeviceAdd);
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
