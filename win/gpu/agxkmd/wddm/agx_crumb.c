// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_crumb.h. Windows-only (EWDK), never run on the host. */
#include <ntddk.h>
#include <ntstrsafe.h>
#include <stdarg.h>

#include "agx.h"
#include "agx_logbuf.h"
#include "agx_pcr.h"
#include "agx_crumb.h"
#include "agx_wddm_aux.h"

#define AGX_CRUMB_TAG 'brcA'
#define AGX_CRUMB_HIGHEST 0x3ffffffffffull /* below 2^42 like every coherent block of this driver */
#define AGX_CRUMB_RANGE_MAP 0x8000u /* the first 32 KiB of the reserved range: descriptor page + P-LOG page */
#define AGX_CRUMB_RANGE_OFF 0x4000u /* AGX_OS_WDM_LOG_OFF: the P-LOG page of the reserved range, the monitor's fallback log PA */

#define AGX_CRUMB_HEAD 12u /* records kept for good (DriverEntry .. AddDevice) */
#define AGX_CRUMB_DROP 40u /* oldest records dropped when the page is full */

#define AGX_CRUMB_ISR_OFF   0x3c40u /* m1d: the interrupt-level ring in the page tail (after the 80 records, which end at 0x3c18): u32 total, u32 pad, then 14 slots of 64 bytes (u32 seq, u32 pad, 56 bytes text) */
#define AGX_CRUMB_ISR_SLOTS 14u
#define AGX_CRUMB_ISR_SLOT  64u

C_ASSERT(AGX_LOGBUF_DATA <= AGX_CRUMB_ISR_OFF);
C_ASSERT(AGX_CRUMB_ISR_OFF + 8 + AGX_CRUMB_ISR_SLOTS * AGX_CRUMB_ISR_SLOT <= AGX_LOGBUF_PAGE);

static struct agx_logbuf g_lb;
static void *g_isr_page; /* the page of the interrupt ring: set once at init, never cleared or unmapped (an ISR may be writing it at any moment) */
static volatile LONG g_isr_on;
static KSPIN_LOCK g_lock;
static _Bool g_lock_init;
static void *g_page;
static _Bool g_own;
static void *g_hmap;
static UINT64 g_t0;

/* The persistent crumb ring (core/agx_pcr.h): independent of the legacy page above (which stops at StartDevice in the range mode and holds 80 lines), appended to by every agx_crumb and every agx_log line, served by the
 * control device without an adapter (IOCTL_AGXSYS_GET_CRUMBS) and written to \SystemRoot\Temp\agxkmd-crumbs.bin / .txt at StopDevice / RemoveDevice / failed start / Unload; the next DriverEntry reads the .bin back
 * and adopts it (sequence numbers continue). Never freed: a late writer (the wdpoll thread) must not find it gone. */
#define AGX_PCR_FILE_BIN L"\\SystemRoot\\Temp\\agxkmd-crumbs.bin"
#define AGX_PCR_FILE_TXT L"\\SystemRoot\\Temp\\agxkmd-crumbs.txt"
#define AGX_PCR_TXT_BYTES 0x40000u
static struct agx_pcr g_pcr;
static void *g_pcr_copy; /* flush: a private copy of the ring, so the file I/O runs outside the lock */
static KSPIN_LOCK g_pcr_lock;
static LONG g_pcr_tried, g_pcr_busy;
static _Bool g_pcr_from_file;
static NTSTATUS g_pcr_load_st = STATUS_NOT_FOUND, g_pcr_bin_st = STATUS_PENDING, g_pcr_txt_st = STATUS_PENDING;
static ULONG g_pcr_flushes;
static PUCHAR g_wd_dk, g_wd_mm;                             /* tentative definitions: the wdline state is defined further down */
static volatile LONG g_pl_stop, g_pl_started, g_pl_enabled;

static void cache_sync(const void *va, size_t bytes)
{
    KeInvalidateRangeAllCaches((PVOID)va, (ULONG)bytes);
    KeMemoryBarrier();
}


static NTSTATUS pcr_open(PCWSTR name, ACCESS_MASK acc, ULONG disp, HANDLE *h)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;

    RtlInitUnicodeString(&us, name);
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    return ZwCreateFile(h, acc | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, 0, disp, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_WRITE_THROUGH, NULL, 0);
}

static NTSTATUS pcr_write_file(PCWSTR name, const void *data, ULONG len)
{
    HANDLE h = NULL;
    IO_STATUS_BLOCK iosb;
    NTSTATUS st = pcr_open(name, FILE_GENERIC_WRITE, FILE_OVERWRITE_IF, &h);

    if (!NT_SUCCESS(st))
        return st;
    st = ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)data, len, NULL, NULL);
    ZwClose(h);
    return st;
}

/* DriverEntry (PASSIVE_LEVEL): the ring of an earlier instance, from the .bin file; anything but a whole file leaves the buffer zero (agx_pcr_adopt then starts a fresh ring) */
static NTSTATUS pcr_read_file(void *buf)
{
    HANDLE h = NULL;
    IO_STATUS_BLOCK iosb;
    NTSTATUS st;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    st = pcr_open(AGX_PCR_FILE_BIN, FILE_GENERIC_READ, FILE_OPEN, &h);
    if (!NT_SUCCESS(st))
        return st;
    RtlZeroMemory(&iosb, sizeof iosb);
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, AGX_PCR_BYTES, NULL, NULL);
    ZwClose(h);
    if (NT_SUCCESS(st) && iosb.Information != AGX_PCR_BYTES)
        st = STATUS_FILE_CORRUPT_ERROR;
    if (!NT_SUCCESS(st))
        RtlZeroMemory(buf, AGX_PCR_BYTES);
    return st;
}

static void pcr_init(void)
{
    void *buf, *copy;

    if (InterlockedCompareExchange(&g_pcr_tried, 1, 0) != 0)
        return;
    buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, AGX_PCR_BYTES, AGX_CRUMB_TAG);
    copy = ExAllocatePool2(POOL_FLAG_NON_PAGED, AGX_PCR_BYTES, AGX_CRUMB_TAG);
    if (buf == NULL || copy == NULL) {
        if (buf != NULL)
            ExFreePoolWithTag(buf, AGX_CRUMB_TAG);
        if (copy != NULL)
            ExFreePoolWithTag(copy, AGX_CRUMB_TAG);
        return;
    }
    g_pcr_load_st = pcr_read_file(buf);
    g_pcr_copy = copy;
    g_pcr_from_file = agx_pcr_adopt(&g_pcr, buf, AGX_PCR_BYTES) ? 1 : 0;
}

/* any line of the ring: seq / inst / time stamp are the ring's */
static void pcr_put(const char *text, size_t len)
{
    KIRQL irql;

    KeAcquireSpinLock(&g_pcr_lock, &irql);
    if (g_pcr.buf != NULL) /* checked under the lock: agx_crumb_free takes the buffer away under it */
        (void)agx_pcr_append(&g_pcr, text, len, (uint32_t)((KeQueryInterruptTime() - g_t0) / 10000u));
    KeReleaseSpinLock(&g_pcr_lock, irql);
}

/* an agx_log line (the adapter's own log: stop / start / ladder lines), PASSIVE..DISPATCH_LEVEL, "L " in front */
void agx_crumb_logline(const char *text, size_t len)
{
    char buf[AGX_PCR_TEXT];

    if (g_pcr.buf == NULL || KeGetCurrentIrql() > DISPATCH_LEVEL)
        return;
    if (len > sizeof buf - 3)
        len = sizeof buf - 3;
    buf[0] = 'L';
    buf[1] = ' ';
    RtlCopyMemory(buf + 2, text, len);
    pcr_put(buf, len + 2);
}

/* the control device's read: lines with seq >= from, whole lines only, formatted under the ring lock (short: at most cap bytes of text) */
size_t agx_crumb_ring_read(unsigned from, char *out, size_t cap, struct agx_crumb_info *info)
{
    KIRQL irql;
    size_t n = 0;
    uint32_t next = from;

    RtlZeroMemory(info, sizeof *info);
    if (g_pcr.buf == NULL) {
        info->next_from = from;
        return 0;
    }
    KeAcquireSpinLock(&g_pcr_lock, &irql);
    n = agx_pcr_format(g_pcr.buf, g_pcr.bytes, from, out, cap, &next);
    info->next_seq = agx_pcr_next_seq(g_pcr.buf);
    info->oldest_seq = agx_pcr_oldest_seq(g_pcr.buf, g_pcr.bytes);
    info->inst = agx_pcr_inst(g_pcr.buf);
    info->nslots = g_pcr.nslots;
    KeReleaseSpinLock(&g_pcr_lock, irql);
    info->next_from = next;
    agx_crumb_info(info);
    return n;
}

void agx_crumb_info(struct agx_crumb_info *info)
{
    info->armed = g_pcr.buf != NULL;
    info->from_file = g_pcr_from_file;
    info->legacy_page = g_page != NULL;
    info->wdpoll = g_pl_enabled != 0;
    info->wd_modules = g_wd_dk != NULL || g_wd_mm != NULL;
    info->flushes = g_pcr_flushes;
    info->load_status = (long)g_pcr_load_st;
    info->bin_status = (long)g_pcr_bin_st;
    info->txt_status = (long)g_pcr_txt_st;
    if (g_pcr.buf != NULL) {
        info->next_seq = agx_pcr_next_seq(g_pcr.buf);
        info->inst = agx_pcr_inst(g_pcr.buf);
        info->nslots = g_pcr.nslots;
        info->oldest_seq = agx_pcr_oldest_seq(g_pcr.buf, g_pcr.bytes);
    }
}

/* StopDevice / RemoveDevice / a failed start / Unload (PASSIVE_LEVEL): the ring into \SystemRoot\Temp\agxkmd-crumbs.bin (raw, read back by the next DriverEntry and by `agxlog -c` when no driver is loaded) and .txt
 * (readable with `type`). Fail-soft, one flush at a time, the result is a crumb of the next flush and in agxlog -s. */
void agx_crumb_pcr_flush(const char *why)
{
    KIRQL irql;
    char *txt;
    size_t n;
    NTSTATUS bst, tst = STATUS_INSUFFICIENT_RESOURCES;
    uint32_t next;

    if (g_pcr.buf == NULL || g_pcr_copy == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    /* DISPLAY.md 8 (048): the ticker may be writing the .bin right now; a named flush waits for it (200 ms at most) instead of being lost */
    for (int i = 0; InterlockedCompareExchange(&g_pcr_busy, 1, 0) != 0; i++) {
        LARGE_INTEGER ms;

        if (i >= 200)
            return;
        ms.QuadPart = -10 * 1000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &ms);
    }
    agx_crumb("pcr flush (%s): next_seq %lu, last bin 0x%08lx txt 0x%08lx", why, (unsigned long)agx_pcr_next_seq(g_pcr.buf), (unsigned long)g_pcr_bin_st, (unsigned long)g_pcr_txt_st);
    KeAcquireSpinLock(&g_pcr_lock, &irql);
    RtlCopyMemory(g_pcr_copy, g_pcr.buf, AGX_PCR_BYTES);
    KeReleaseSpinLock(&g_pcr_lock, irql);
    bst = pcr_write_file(AGX_PCR_FILE_BIN, g_pcr_copy, AGX_PCR_BYTES);
    txt = ExAllocatePool2(POOL_FLAG_PAGED, AGX_PCR_TXT_BYTES, AGX_CRUMB_TAG);
    if (txt != NULL) {
        n = agx_pcr_format(g_pcr_copy, AGX_PCR_BYTES, 0, txt, AGX_PCR_TXT_BYTES, &next);
        tst = pcr_write_file(AGX_PCR_FILE_TXT, txt, (ULONG)n);
        ExFreePoolWithTag(txt, AGX_CRUMB_TAG);
    }
    g_pcr_bin_st = bst;
    g_pcr_txt_st = tst;
    g_pcr_flushes++;
    InterlockedExchange(&g_pcr_busy, 0);
}

/* 007: the ticker. A hang inside the start leaves no trail because the ring is flushed only at stop / remove / failed start. This thread (PASSIVE, real-time priority 16 since 048) writes the raw ring to the .bin file about once a
 * second whenever new records exist, from StartDevice entry until the stop flag (no 120 s limit since run4). The write is plain ZwWriteFile (write-through); if the file system itself is what hangs, the last flush is the last
 * one that completed. `agxlog -c` reads the file when no device answers; a hang that leaves the machine alive shows the last step. */
static volatile LONG g_tk_stop, g_tk_running;
static PKTHREAD g_tk_thread;

static VOID agx_tick_thread(PVOID ctx)
{
    LARGE_INTEGER d;
    uint32_t last = 0xffffffffu;
    unsigned n;

    UNREFERENCED_PARAMETER(ctx);
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY); /* DISPLAY.md 8 (048): was LOW_PRIORITY (0), which any busy thread starves: 047 hung with no flush of its own. It sleeps 100 ms between polls. */
    d.QuadPart = -10 * 1000 * 100; /* 100 ms polls, flush at most every 300 ms (run4: a hang with no dump left no trail after the first 120 s) */
    for (n = 0; !g_tk_stop; n++) {
        (void)KeDelayExecutionThread(KernelMode, FALSE, &d);
        if ((n % 3) != 2 || g_pcr.buf == NULL || g_pcr_copy == NULL)
            continue;
        if (agx_pcr_next_seq(g_pcr.buf) != last) {
            KIRQL irql;

            if (InterlockedCompareExchange(&g_pcr_busy, 1, 0) != 0)
                continue;
            KeAcquireSpinLock(&g_pcr_lock, &irql);
            RtlCopyMemory(g_pcr_copy, g_pcr.buf, AGX_PCR_BYTES);
            last = agx_pcr_next_seq(g_pcr_copy);
            KeReleaseSpinLock(&g_pcr_lock, irql);
            g_pcr_bin_st = pcr_write_file(AGX_PCR_FILE_BIN, g_pcr_copy, AGX_PCR_BYTES);
            InterlockedExchange(&g_pcr_busy, 0);
        }
    }
    InterlockedExchange(&g_tk_running, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

void agx_crumb_ticker_start(void)
{
    HANDLE h = NULL;
    OBJECT_ATTRIBUTES oa;

    if (g_pcr.buf == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL || InterlockedCompareExchange(&g_tk_running, 1, 0) != 0)
        return;
    g_tk_stop = 0;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, agx_tick_thread, NULL))) {
        if (!NT_SUCCESS(ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode, (PVOID *)&g_tk_thread, NULL)))
            g_tk_thread = NULL;
        ZwClose(h);
    } else {
        InterlockedExchange(&g_tk_running, 0);
    }
}

/* StopDevice / RemoveDevice / Unload (PASSIVE): ask the thread to end and wait for it (the ring buffers stay valid anyway). */
void agx_crumb_ticker_stop(void)
{
    PKTHREAD t = g_tk_thread;

    InterlockedExchange(&g_tk_stop, 1);
    if (t != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER to;

        to.QuadPart = -10 * 1000 * 2000; /* 2 s at most */
        (void)KeWaitForSingleObject(t, Executive, KernelMode, FALSE, &to);
        g_tk_thread = NULL;
        ObDereferenceObject(t);
    }
}

void agx_crumb_init(unsigned long long range_pa)
{
    PHYSICAL_ADDRESS lo, hi, bd;
    UINT64 pa = 0;
    char note[120];

    if (!g_lock_init) {
        KeInitializeSpinLock(&g_lock);
        KeInitializeSpinLock(&g_pcr_lock);
        g_lock_init = 1;
        g_t0 = KeQueryInterruptTime();
    }
    pcr_init(); /* before anything else: the persistent ring holds every line from here on, whatever happens to the legacy page */
    agx_crumb("pcr: DriverEntry, ring %s, inst %lu, next seq %lu, file load 0x%08lx", g_pcr.buf == NULL ? "NOT ARMED" : g_pcr_from_file ? "adopted from the file" : "fresh", (unsigned long)(g_pcr.buf ? agx_pcr_inst(g_pcr.buf) : 0),
              (unsigned long)(g_pcr.buf ? agx_pcr_next_seq(g_pcr.buf) : 0), (unsigned long)g_pcr_load_st);
    if (g_page != NULL)
        return;
    if (range_pa != 0 && (range_pa & 0x3fffu) == 0) {
        PHYSICAL_ADDRESS h;

        h.QuadPart = (LONGLONG)range_pa;
        g_hmap = MmMapIoSpaceEx(h, AGX_CRUMB_RANGE_MAP, PAGE_READWRITE);
        if (g_hmap != NULL) {
            g_page = (PUCHAR)g_hmap + AGX_CRUMB_RANGE_OFF;
            pa = range_pa + AGX_CRUMB_RANGE_OFF;
        }
    }
    if (g_page == NULL) {
        lo.QuadPart = 0;
        hi.QuadPart = AGX_CRUMB_HIGHEST;
        bd.QuadPart = 0;
        g_page = MmAllocateContiguousNodeMemory(AGX_LOGBUF_PAGE, lo, hi, bd, PAGE_READWRITE, MM_ANY_NODE_OK);
        if (g_page == NULL)
            return;
        g_own = 1;
        pa = (UINT64)MmGetPhysicalAddress(g_page).QuadPart;
    }
    if (!g_own) { /* the range page survives the driver: a new instance adopts the records (only the interrupt tail, which is per instance, is cleared) */
        RtlZeroMemory((PUCHAR)g_page + AGX_CRUMB_ISR_OFF, AGX_LOGBUF_PAGE - AGX_CRUMB_ISR_OFF);
        (void)agx_logbuf_adopt(&g_lb, g_page, pa);
    } else {
        RtlZeroMemory(g_page, AGX_LOGBUF_PAGE);
        agx_logbuf_init(&g_lb, g_page, pa);
    }
    g_isr_page = g_page;
    InterlockedExchange(&g_isr_on, 1);
    cache_sync(g_page, AGX_LOGBUF_PAGE);
    RtlStringCbPrintfA(note, sizeof note, "pa 0x%llx in-range %d range 0x%llx", (unsigned long long)pa, g_own ? 0 : 1, range_pa);
    agx_aux_note(L"CrumbInit", note);
    agx_crumb("crumb: page pa 0x%llx in-range %d", (unsigned long long)pa, g_own ? 0 : 1);
}

/* m1e-002: the line-number globals of dxgkrnl / dxgmms2 (WdLogGlobalForLineNumber: dxgkrnl RVA 0xda410, dxgmms2 RVA 0x60130 in the 26100.9444 / 26300 files of DXGKRNL-START.md section 0). Every failing check
 * of the start path stores its source line there before the teardown starts; read at DestroyContext time it names the failed check (0x838 / 0x735 / 0x532b / 0x5336 / 0x5342 / 0x1209 ...). Read only, MmIsAddressValid-guarded,
 * PASSIVE_LEVEL, silent when the module list or a module is not found. Module list through ZwQuerySystemInformation(SystemModuleInformation = 11), looked up by name (not in the WDK headers). */
#define AGX_WD_RVA_DXGKRNL 0xda410ull
#define AGX_WD_RVA_DXGMMS2 0x60130ull
#define AGX_WD_STAMP_DXGKRNL 0x9a3ab8b2ul
#define AGX_WD_SIZE_DXGKRNL 0x4de000ul
#define AGX_WD_STAMP_DXGMMS2 0xf1d9bd9cul
#define AGX_WD_SIZE_DXGMMS2 0x113000ul
/* 009: the installed 10.0.28000.3501 pair (dxgkrnl stamp 0x45886791 size 0x4f0000, dxgmms2 stamp 0xaff5c000 size 0x135000; RVAs from the Microsoft public PDBs) */
#define AGX_WD_RVA_DXGKRNL_28 0xe04b4ull
#define AGX_WD_RVA_DXGMMS2_28 0x6b14cull
#define AGX_WD_STAMP_DXGKRNL_28 0x45886791ul
#define AGX_WD_SIZE_DXGKRNL_28 0x4f0000ul
#define AGX_WD_STAMP_DXGMMS2_28 0xaff5c000ul
#define AGX_WD_SIZE_DXGMMS2_28 0x135000ul
static ULONGLONG g_wd_rva_dk = AGX_WD_RVA_DXGKRNL, g_wd_rva_mm = AGX_WD_RVA_DXGMMS2;
typedef struct { PVOID Section; PVOID MappedBase; PVOID ImageBase; ULONG ImageSize; ULONG Flags; USHORT Load, Init, Count, NameOff; UCHAR Path[256]; } AGX_WD_MOD;
typedef NTSTATUS (NTAPI *AGX_WD_QSI)(ULONG, PVOID, ULONG, PULONG);
static LONG g_wd_tried;

static int wd_ieq(const UCHAR *a, const char *b)
{
    while (*a && *b) {
        UCHAR x = *a, y = (UCHAR)*b;
        if (x >= 'A' && x <= 'Z') x = (UCHAR)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (UCHAR)(y + 32);
        if (x != y) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static ULONG wd_pe_stamp(PUCHAR base, ULONG *size)
{
    ULONG e;
    if (!MmIsAddressValid(base) || base[0] != 'M' || base[1] != 'Z') return 0;
    e = *(ULONG *)(base + 0x3c);
    if (e > 0x1000 || !MmIsAddressValid(base + e + 0x58)) return 0;
    *size = *(ULONG *)(base + e + 0x50);
    return *(ULONG *)(base + e + 8);
}

static ULONG wd_read(PUCHAR base, ULONGLONG rva)
{
    volatile ULONG *p = (volatile ULONG *)(base + rva);
    if (base == NULL || !MmIsAddressValid((PVOID)p)) return 0xdeadbeef;
    return *p;
}

void agx_crumb_wdline(const char *where)
{
    if ((g_page == NULL && g_pcr.buf == NULL) || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    if (InterlockedCompareExchange(&g_wd_tried, 1, 0) == 0) {
        UNICODE_STRING nm;
        AGX_WD_QSI f;
        ULONG need = 0, i, st1 = 0, sz1 = 0;
        PVOID buf;

        RtlInitUnicodeString(&nm, L"ZwQuerySystemInformation");
        f = (AGX_WD_QSI)MmGetSystemRoutineAddress(&nm);
        if (f != NULL) {
            (void)f(11, &need, 0, &need);
            need += 0x4000;
            buf = ExAllocatePool2(POOL_FLAG_PAGED, need, AGX_CRUMB_TAG);
            if (buf != NULL) {
                if (NT_SUCCESS(f(11, buf, need, &need))) {
                    ULONG n = *(ULONG *)buf;
                    AGX_WD_MOD *m = (AGX_WD_MOD *)((PUCHAR)buf + 8);
                    for (i = 0; i < n; i++) {
                        if (wd_ieq(m[i].Path + m[i].NameOff, "dxgkrnl.sys")) g_wd_dk = (PUCHAR)m[i].ImageBase;
                        if (wd_ieq(m[i].Path + m[i].NameOff, "dxgmms2.sys")) g_wd_mm = (PUCHAR)m[i].ImageBase;
                    }
                }
                ExFreePoolWithTag(buf, AGX_CRUMB_TAG);
            }
        }
        st1 = wd_pe_stamp(g_wd_dk, &sz1);
        agx_crumb("wdline modules: dxgkrnl %p stamp 0x%08lx size 0x%lx", (void *)g_wd_dk, (unsigned long)st1, (unsigned long)sz1);
        /* 007: the RVAs are those of the analysed build only. The installed Windows of the M5 runs a NEWER dxgkrnl (stamp 0x45886791, size 0x4f0000): its reads were garbage ("0xa0860", "0x2800746e") and the
         * WdPoll thread then spun on them. A module whose stamp / size differ is not read at all. */
        if (g_wd_dk != NULL && st1 == AGX_WD_STAMP_DXGKRNL_28 && sz1 == AGX_WD_SIZE_DXGKRNL_28)
            g_wd_rva_dk = AGX_WD_RVA_DXGKRNL_28;
        else if (g_wd_dk != NULL && (st1 != AGX_WD_STAMP_DXGKRNL || sz1 != AGX_WD_SIZE_DXGKRNL)) {
            agx_crumb("wdline: dxgkrnl is not the analysed build (want stamp 0x%08lx size 0x%lx): the line global is NOT read", (unsigned long)AGX_WD_STAMP_DXGKRNL, (unsigned long)AGX_WD_SIZE_DXGKRNL);
            g_wd_dk = NULL;
        }
        st1 = wd_pe_stamp(g_wd_mm, &sz1);
        agx_crumb("wdline modules: dxgmms2 %p stamp 0x%08lx size 0x%lx", (void *)g_wd_mm, (unsigned long)st1, (unsigned long)sz1);
        if (g_wd_mm != NULL && st1 == AGX_WD_STAMP_DXGMMS2_28 && sz1 == AGX_WD_SIZE_DXGMMS2_28)
            g_wd_rva_mm = AGX_WD_RVA_DXGMMS2_28;
        else if (g_wd_mm != NULL && (st1 != AGX_WD_STAMP_DXGMMS2 || sz1 != AGX_WD_SIZE_DXGMMS2)) {
            agx_crumb("wdline: dxgmms2 is not the analysed build (want stamp 0x%08lx size 0x%lx): the line global is NOT read", (unsigned long)AGX_WD_STAMP_DXGMMS2, (unsigned long)AGX_WD_SIZE_DXGMMS2);
            g_wd_mm = NULL;
        }
    }
    if (g_wd_dk != NULL || g_wd_mm != NULL)
        agx_crumb_hot("wdline %s: dxgkrnl 0x%lx dxgmms2 0x%lx", where, (unsigned long)wd_read(g_wd_dk, g_wd_rva_dk), (unsigned long)wd_read(g_wd_mm, g_wd_rva_mm));
}

/* m1e-003: the lines are overwritten by the teardown before DestroyContext runs, so a thread started when CreateContext returns spins on both globals and records every change with a microsecond stamp
 * (up to 3 s or until DestroyContext sets the stop flag); the transitions are written as crumbs afterwards (4 per line). One spinning core for ~2 ms in the failing case; test aid only. */
#define AGX_PL_MAX 400u
typedef struct { ULONG dk, mm, us; } AGX_PL_REC;
static AGX_PL_REC g_pl[AGX_PL_MAX];
/* g_pl_enabled: registry WdPoll */

void agx_crumb_wdpoll_enable(int on)
{
    InterlockedExchange(&g_pl_enabled, on ? 1 : 0);
}

static VOID agx_wdpoll_thread(PVOID ctx)
{
    LARGE_INTEGER freq, t0, t;
    ULONG n = 0, i, pd, pm, d, m;
    ULONGLONG us;

    UNREFERENCED_PARAMETER(ctx);
    t0 = KeQueryPerformanceCounter(&freq);
    pd = wd_read(g_wd_dk, g_wd_rva_dk);
    pm = wd_read(g_wd_mm, g_wd_rva_mm);
    g_pl[n].dk = pd; g_pl[n].mm = pm; g_pl[n].us = 0; n++;
    for (;;) {
        d = wd_read(g_wd_dk, g_wd_rva_dk);
        m = wd_read(g_wd_mm, g_wd_rva_mm);
        t = KeQueryPerformanceCounter(NULL);
        us = (ULONGLONG)(t.QuadPart - t0.QuadPart) * 1000000ull / (ULONGLONG)freq.QuadPart;
        if ((d != pd || m != pm) && n < AGX_PL_MAX) {
            g_pl[n].dk = d; g_pl[n].mm = m; g_pl[n].us = (ULONG)us; n++;
            pd = d; pm = m;
        }
        if (g_pl_stop || n >= AGX_PL_MAX || us > 3000000ull) break;
    }
    agx_crumb("wdpoll: %lu transitions, stop %ld, last at %lu us", (unsigned long)n, (long)g_pl_stop, (unsigned long)g_pl[n - 1].us);
    for (i = 0; i < n; i += 4) {
        ULONG k = n - i;
        if (k >= 4)
            agx_crumb("wdpoll %lu: %lx/%lx@%lu %lx/%lx@%lu %lx/%lx@%lu %lx/%lx@%lu", (unsigned long)i,
                      (unsigned long)g_pl[i].dk, (unsigned long)g_pl[i].mm, (unsigned long)g_pl[i].us, (unsigned long)g_pl[i + 1].dk, (unsigned long)g_pl[i + 1].mm, (unsigned long)g_pl[i + 1].us,
                      (unsigned long)g_pl[i + 2].dk, (unsigned long)g_pl[i + 2].mm, (unsigned long)g_pl[i + 2].us, (unsigned long)g_pl[i + 3].dk, (unsigned long)g_pl[i + 3].mm, (unsigned long)g_pl[i + 3].us);
        else
            agx_crumb("wdpoll %lu: %lx/%lx@%lu", (unsigned long)i, (unsigned long)g_pl[i].dk, (unsigned long)g_pl[i].mm, (unsigned long)g_pl[i].us);
    }
    InterlockedExchange(&g_pl_started, 0); /* a later start (the next StartDevice) may run it again */
    PsTerminateSystemThread(STATUS_SUCCESS);
}

void agx_crumb_wdpoll_start(void)
{
    HANDLE h = NULL;
    if (!g_pl_enabled || (g_page == NULL && g_pcr.buf == NULL) || (g_wd_dk == NULL && g_wd_mm == NULL) || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    if (InterlockedCompareExchange(&g_pl_started, 1, 0) != 0) return;
    InterlockedExchange(&g_pl_stop, 0);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, agx_wdpoll_thread, NULL)))
        ZwClose(h);
    else
        InterlockedExchange(&g_pl_started, 0);
}

void agx_crumb_wdpoll_stop(void)
{
    InterlockedExchange(&g_pl_stop, 1);
}

void agx_crumb(const char *fmt, ...)
{
    char text[AGX_LOGBUF_TEXT];
    size_t len = 0, n;
    size_t off;
    va_list ap;
    KIRQL irql;
    UINT64 ms;
    uint32_t before;
    size_t pfx;

    if ((g_page == NULL && g_pcr.buf == NULL) || KeGetCurrentIrql() > DISPATCH_LEVEL)
        return;
    ms = (KeQueryInterruptTime() - g_t0) / 10000u;
    if (!NT_SUCCESS(RtlStringCbPrintfA(text, sizeof text, "ck %llu ", (unsigned long long)ms)))
        return;
    (void)RtlStringCbLengthA(text, sizeof text, &len);
    pfx = len;
    va_start(ap, fmt);
    (void)RtlStringCbVPrintfA(text + len, sizeof text - len, fmt, ap); /* truncation is fine */
    va_end(ap);
    if (!NT_SUCCESS(RtlStringCbLengthA(text, sizeof text, &n)))
        return;
    if (agx_aux_dbg_wanted(text + pfx))
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "agxkmd: %s\n", text);
    pcr_put(text + pfx, n - pfx); /* the ring stamps its own time */
    if (g_page == NULL)
        return;
    KeAcquireSpinLock(&g_lock, &irql);
    if (g_lb.page != NULL && g_lb.count >= AGX_LOGBUF_MAX) { /* ring: keep the first AGX_CRUMB_HEAD records (DriverEntry), drop the oldest AGX_CRUMB_DROP after them */
        UCHAR *base = (UCHAR *)g_page + AGX_LOGBUF_DATA_OFF;
        const uint32_t keep = AGX_LOGBUF_MAX - AGX_CRUMB_HEAD - AGX_CRUMB_DROP;
        uint32_t cnt;

        RtlMoveMemory(base + (size_t)AGX_CRUMB_HEAD * AGX_LOGBUF_REC, base + (size_t)(AGX_CRUMB_HEAD + AGX_CRUMB_DROP) * AGX_LOGBUF_REC, (size_t)keep * AGX_LOGBUF_REC);
        cnt = AGX_CRUMB_HEAD + keep;
        g_lb.count = cnt;
        RtlCopyMemory((UCHAR *)g_page + 0x10, &cnt, 4);
        cache_sync(g_page, AGX_LOGBUF_PAGE);
    }
    before = g_lb.count;
    (void)agx_logbuf_append(&g_lb, text, n);
    if (g_lb.page != NULL && g_lb.count != before) {
        off = AGX_LOGBUF_DATA_OFF + (size_t)before * AGX_LOGBUF_REC;
        cache_sync((const UCHAR *)g_page + off, AGX_LOGBUF_REC);
        cache_sync(g_page, AGX_LOGBUF_DATA_OFF);
    }
    KeReleaseSpinLock(&g_lock, irql);
}

void agx_crumb_dbgf(const char *fmt, ...)
{
    char text[AGX_LOGBUF_TEXT + 64];
    va_list ap;

    va_start(ap, fmt);
    (void)RtlStringCbVPrintfA(text, sizeof text, fmt, ap); /* truncation is fine */
    va_end(ap);
    if (agx_aux_dbg_wanted(text))
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "%s", text);
}

/* stop writing; the bytes stay in RAM for the monitor. m1d: the range mapping is NOT dropped (the interrupt ring may be mid-write on another CPU at DIRQL, where nothing can wait for it); 32 KiB of mapping stay until the system stops */
void agx_crumb_unpublish(void)
{
    KIRQL irql;

    if (!g_lock_init)
        return;
    InterlockedExchange(&g_isr_on, 0); /* the page tail belongs to the ladder's own log from here on */
    KeAcquireSpinLock(&g_lock, &irql);
    g_page = g_own ? g_page : NULL; /* in the range: appends stop at once */
    if (!g_own)
        g_lb.page = NULL; /* agx_logbuf_append is then a no-op */
    KeReleaseSpinLock(&g_lock, irql);
}

/* Any IRQL, lock-free: one short line into the interrupt ring (what + two values). The slot is invalidated, filled, then published with its sequence number, so a reader never takes a half line as good; the ring holds the last 14 and `total` says how many there were. */
void agx_crumb_isr(const char *what, unsigned long a, unsigned long b)
{
    UCHAR *pg = (UCHAR *)g_isr_page;
    volatile LONG *tot;
    volatile ULONG *seq;
    char text[AGX_CRUMB_ISR_SLOT - 8] = {0}; /* the whole array is copied into the ring page: nothing behind the NUL may be stack garbage */
    LONG n;
    UCHAR *slot;
    UINT64 ms;

    if (pg == NULL || InterlockedCompareExchange(&g_isr_on, 1, 1) == 0)
        return;
    tot = (volatile LONG *)(pg + AGX_CRUMB_ISR_OFF);
    n = InterlockedIncrement(tot);
    slot = pg + AGX_CRUMB_ISR_OFF + 8 + (size_t)((ULONG)(n - 1) % AGX_CRUMB_ISR_SLOTS) * AGX_CRUMB_ISR_SLOT;
    seq = (volatile ULONG *)slot;
    ms = (KeQueryInterruptTime() - g_t0) / 10000u;
    *seq = 0;
    KeMemoryBarrier();
    if (!NT_SUCCESS(RtlStringCbPrintfA(text, sizeof text, "%llu %s %lx %lx", (unsigned long long)ms, what, a, b)))
        text[0] = 0;
    RtlCopyMemory(slot + 8, text, sizeof text);
    slot[AGX_CRUMB_ISR_SLOT - 1] = 0;
    KeMemoryBarrier();
    *seq = (ULONG)n;
}

void agx_crumb_note_slot(const char *where)
{
    char note[120];

    RtlStringCbPrintfA(note, sizeof note, "%s: count %lu", where, (unsigned long)g_lb.count);
    agx_aux_note(L"CrumbSlot", note);
}

void agx_crumb_replay(struct agx_logbuf *dst, unsigned max)
{
    KIRQL irql;
    const UCHAR *p = g_page;
    unsigned n = 0;

    if (p == NULL || dst == NULL)
        return;
    KeAcquireSpinLock(&g_lock, &irql);
    for (uint32_t i = 0; i < g_lb.count && n < max; i++, n++) {
        const UCHAR *rec = p + AGX_LOGBUF_DATA_OFF + (size_t)i * AGX_LOGBUF_REC;
        USHORT len;

        RtlCopyMemory(&len, rec + 4, 2);
        if (len < AGX_LOGBUF_TEXT)
            (void)agx_logbuf_append(dst, (const char *)rec + 8, len);
    }
    KeReleaseSpinLock(&g_lock, irql);
}

void agx_crumb_free(void)
{
    void *buf, *copy;
    KIRQL irql;

    agx_crumb_unpublish(); /* an own page is kept (leaked) so the monitor can still read it after Unload */
    /* contexts task, leak per in-place reinstall: the ring (AGX_PCR_BYTES) and its flush copy were never freed, 2 x 192 KiB of non-paged pool per Unload. The ring is flushed to the .bin file at Unload
     * and the next DriverEntry adopts the FILE (pcr_read_file), not this memory, so nothing is lost by freeing it. Taken away under the lock every writer holds (pcr_put re-checks buf under it); the ticker
     * and the poll thread are stopped by now (Unload runs after RemoveDevice and agx_crumb_ticker_stop). Without the flush file the ring starts fresh at the next load, as after a reboot. */
    KeAcquireSpinLock(&g_pcr_lock, &irql);
    buf = g_pcr.buf;
    copy = g_pcr_copy;
    RtlZeroMemory(&g_pcr, sizeof g_pcr);
    g_pcr_copy = NULL;
    KeReleaseSpinLock(&g_pcr_lock, irql);
    if (buf != NULL)
        ExFreePoolWithTag(buf, AGX_CRUMB_TAG);
    if (copy != NULL)
        ExFreePoolWithTag(copy, AGX_CRUMB_TAG);
}
