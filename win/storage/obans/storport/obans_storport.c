/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans: physical Storport miniport for the vANS window (ACPI\OBNV0001, design 6). The only file that includes WDK headers: it maps the one
 * memory range, carves the uncached extension for struct obans_mem, hands the core MMIO and a delay, and moves SRBs to and from the core.
 * Everything the core shares (used, t[], the IO queue, the bounce buffer) is touched under the interrupt lock; HwInterrupt runs under it by
 * itself. Completion: HwInterrupt consumes the CQEs, the DPC completes the SRBs. Dump mode has no interrupt and no lock: HwInterrupt polls. */
#include <ntddk.h>
#include <storport.h>
#include <srbhelper.h>

#include "obans.h"

#define OB_BARRIER() __dmb(_ARM64_BARRIER_SY)
#ifdef OBANS_NATIVE /* StartIo enters the core with no lock, on any processor, and the interrupt routine can come on top of it */
#define OB_INC(p) InterlockedIncrement(p)
#define OB_DEC(p) InterlockedDecrement(p)
#endif
#include "obans_gate.h"


#define OB_PAGE 4096u
#define OB_MAX_SG 258u                      /* NumberOfPhysicalBreaks + 1 */
#define OB_MAX_XFER (1024u * 1024u)         /* MaximumTransferLength, the mediator's MDTS */
#ifdef OBANS_NATIVE
/* native: nine 16 KiB slots (asq, acq, iosq, iocq, ident, then the admin and the IO TCB arrays of two slots each: 256 TCBs of 128 bytes), ANSN_MAX_HW_TAGS (252) PRP pages, the RTKit pool, the bounce buffer; all behind a 16 KiB
 * boundary inside the extension, so one more slot is asked for */
#define OB_SLOT 0x4000u
#define OB_NSLOT_UNITS 9u /* 1 + 1 + 1 + 1 + 1 + 2 + 2 */
#define OB_PRP_OFF (OB_NSLOT_UNITS * OB_SLOT)
#define OB_RTK_OFF ((OB_PRP_OFF + ANSN_MAX_HW_TAGS * OB_PAGE + OB_SLOT - 1u) & ~(OB_SLOT - 1u)) /* the RTKit pool starts on a 16 KiB boundary (ANSN_ALIGN): the PRP pages need not be a multiple of it (252 are, 1.0.0.13 had 253) */
#define OB_RTK_BYTES (4u * 1024u * 1024u) /* three buffers of at most 255 pages each, rounded to 16 KiB */
#define OB_BOUNCE_OFF (OB_RTK_OFF + OB_RTK_BYTES)
#define OB_UNC_BYTES (OB_SLOT + OB_BOUNCE_OFF + OB_MAX_XFER)
C_ASSERT(ANSN_QUEUE_ENTRIES * 64u <= OB_SLOT && ANSN_QUEUE_ENTRIES * ANSN_TCB_BYTES <= 2u * OB_SLOT && ANSN_MAX_HW_TAGS + ANSN_TAG_BASE <= ANSN_QUEUE_ENTRIES);
C_ASSERT((OB_RTK_OFF % ANSN_ALIGN) == 0 && (OB_BOUNCE_OFF % OB_PAGE) == 0 && (OB_PRP_OFF % OB_PAGE) == 0);
#define OB_SERVICE_US 10000u /* the RTKit mailbox is served this often, as EL2's tick did */
#define OB_LIVE_POLL_US 1000u /* native: while a tag is in flight the tick looks at the CQ (driver memory, no exit) every ms: an interrupt that is missed (about 1 in 3000) costs 1 ms, not a Windows tick */
#define OB_DPC_ROUNDS 8u     /* looks of the completion DPC at the CQ before it queues itself again (the interrupt is masked while work is pending) */
#define OB_REAP_MAX 16u      /* CQ entries one submit consumes under the interrupt lock */
/* Running counts, status words ANSN_GSTAT_CNT + index (include/ans_native.h): who found the completions, and where the entry points ran. All are
 * changed under the interrupt lock; the tick writes the changed ones once the adapter has been idle for two ticks. */
enum { OB_C_ISR, OB_C_DPC, OB_C_SUBMIT, OB_C_TICK, OB_C_IRQ, OB_C_IRQ_EMPTY, OB_C_XCPU, OB_C_BUSY, OB_C_WRITES, OB_C_BOUNCE,
       OB_C_HW, /* since 1.0.0.14 (the CNTVCT frequency, a constant, before: the registry still has it as "cntfrq"): high-water marks, commands in flight | WRITEs in flight << 16 */
       OB_C_CAPHIT,  /* loops that ended by their cap: core waits, TCB_STAT polls, DPC rounds that left work (should stay 0) */
       OB_C_TCBFAIL, /* commands failed because TCB_STAT did not go to 0 (core n_inval_bad) */
       /* time sums (CNTVCT ticks >> 3, summed over the processors when written; they overwrite the boot diagnostic slots 22..30 once the adapter runs) */
       OB_C_P_SUBWAIT,   /* StartIo: waiting for the interrupt lock */
       OB_C_P_SUBHOLD,   /* StartIo: holding it (kick + look at the CQ) */
       OB_C_P_SUBTOTAL,  /* StartIo from entry to the end of the core part, lock wait and hold included */
       OB_C_P_DPCWAIT,   /* completion DPC: waiting for the lock */
       OB_C_P_DPCHOLD,   /* completion DPC: holding it (reap, tags, SRB status) */
       OB_C_P_DPCNOTIFY, /* completion DPC: StorPortNotification(RequestComplete) calls */
       OB_C_P_DPCCALLS,  /* completion DPC runs (count) */
       OB_C_P_DPCDONE,   /* SRBs the DPC completed (count) */
       OB_C_P_ISRHOLD,   /* the interrupt routine, entry to exit (it runs under the interrupt lock) */
       OB_C_P_LATRD,     /* READ: doorbell to the moment its completion was collected */
       OB_C_N };
#define OB_C_NPERF (OB_C_N - OB_C_P_SUBWAIT)
C_ASSERT(ANSN_GSTAT_CNT + OB_C_N <= ANSN_GSTAT_SLOTS - 1); /* slot 31 is the DriverEntry stamp */
/* per-processor time sums: written only by the code that runs on that processor at DISPATCH_LEVEL or above (the interrupt routine owns ISRHOLD alone) */
#define OB_MAX_CPUS 64u
struct ob_pc {
    u64 w[16];
};
#define OB_NOW() ((u64)_ReadStatusReg(ARM64_CNTVCT))
#define OB_CPU() (KeGetCurrentProcessorNumberEx(NULL) & (OB_MAX_CPUS - 1u))
static const ULONG ObRegionBytes[4] = {0x40000u, 0x10000u, 0x4000u, 0x1000u}; /* _CRS order: NVMe BAR, ASC, SART, info page */
#define OB_R_INFO 3u
#else
#define OB_PRP_OFF (5u * OB_PAGE)           /* asq, acq, iosq, iocq, ident, then 32 PRP pages, then the bounce buffer */
#define OB_BOUNCE_OFF (OB_PRP_OFF + OBANS_VANS_MAX_TAGS * OB_PAGE)
#define OB_UNC_BYTES (OB_BOUNCE_OFF + OB_MAX_XFER)
#endif
#define OB_CC_SHN_NORMAL (1u << 14)
#define OB_CSTS_SHST_SHIFT 2
#define OB_SHST_COMPLETE 2u
#define OB_STEP_US 100u
#define OB_RESET_WAIT_US 200000u /* every wait of a reset (RDY down, RDY up, three admin commands) is capped at 200 ms, not CAP.TO */
#define OB_STOP_WAIT_US 2000000u /* the shutdown waits at most 2 s */
#define OB_STOP_NATIVE_US 500000u /* native stop: every wait at most 0.5 s */
#define OB_DRAIN_US 100000u      /* a reset waits at most 100 ms for the entry points that are inside the core */

typedef struct _OB_SRB { /* the SRB extension: built in HwBuildIo, outside the lock */
    struct obans_sg sg[OB_MAX_SG];
    u32 n_sg;
    PVOID va; /* the buffer when a bounce copy may need it, else NULL */
} OB_SRB;

typedef struct _OB_DEV {
    struct obans core;
    struct obans_mem mem;
    PUCHAR base;
#ifdef OBANS_NATIVE
    PUCHAR rbase[4]; /* the four windows of _CRS; base is rbase[ANSN_R_NVME] */
    u32 oow_next;         /* the refused out-of-window WRITE count at which status word 7 is written next (1, 2, 4, ...) */
    BOOLEAN in_control;
    struct ansn_info info;
    u32 tune; /* HKLM\SYSTEM\CCS\Services\obansn\Parameters\Tune (DWORD, read in HwFindAdapter): experiment switches that need a reboot, not a new signed build */
    struct ob_pc pc[OB_MAX_CPUS];
    u64 kt[OBANS_MAX_TAGS]; /* CNTVCT at the doorbell of a tag */
    u8 kdir[OBANS_MAX_TAGS]; /* 1: the tag is a READ */
    u8 kcpu[OBANS_MAX_TAGS]; /* the processor of the doorbell */
    u32 hb;                                      /* live ticks: every 16th writes the heartbeat word (OB_C_BUSY slot) */
    u32 cnt[OB_C_N], cnt_sent[OB_C_N], cnt_idle; /* the counts, what EL2 was told last, ticks in a row without a live tag */
    volatile LONG n_busy;                        /* BUSY answers of the core: counted with no lock held */
    WORK_QUEUE_ITEM wi;                          /* publishes pub[] to the registry (PASSIVE_LEVEL), for a reader over ssh: HKLM\SYSTEM\CurrentControlSet\Services\obansn\Parameters\Stats */
    volatile LONG wi_busy;
    u32 pub[OB_C_N], pub_seq;
    volatile LONG n_caphit;                      /* completion DPCs that used all their rounds with work left */
#endif
    PUCHAR unc;
    STOR_PHYSICAL_ADDRESS unc_pa;
    BOOLEAN dump;
    PVOID srb[OBANS_MAX_TAGS]; /* the SRB of a submitted tag, until it completes or a reset completes it (then NULL: the tag outlives the SRB); of an aborted direct READ it stays until the quiet point */
    u64 done[OBANS_MASK_WORDS]; /* tags the ISR consumed and the DPC has not completed */
    STOR_DPC dpc[64], tdpc;    /* completion, one per processor (a DPC runs on the processor it was queued on, and its object is not shared); the poll/quiet-point tick */
    struct ob_gate g;
    struct ob_clock clk;
    volatile LONG n_pause, n_resume; /* StorPortPause/Resume calls, mirrored to VANS_GSTAT_PAUSE/RESUME */
} OB_DEV;

DRIVER_INITIALIZE DriverEntry;

/* ---- the OS shim of the core ---- */

static volatile ULONG *ObReg(OB_DEV *d, u32 off)
{
    return off + sizeof(ULONG) <= VANS_SIZE ? (volatile ULONG *)(d->base + off) : NULL;
}

static u32 ObRd32(void *ctx, u32 off)
{
    volatile ULONG *r = ObReg(ctx, off);
    return r ? StorPortReadRegisterUlong(ctx, (PULONG)r) : 0;
}

static void ObWr32(void *ctx, u32 off, u32 v)
{
    volatile ULONG *r = ObReg(ctx, off);
    if (r)
        StorPortWriteRegisterUlong(ctx, (PULONG)r, v);
}

static u64 ObRd64(void *ctx, u32 off)
{
    return (u64)ObRd32(ctx, off) | (u64)ObRd32(ctx, off + 4) << 32; /* two dword reads: the window is trapped, each is one exit */
}

static void ObWr64(void *ctx, u32 off, u64 v)
{
    ObWr32(ctx, off, (u32)v);
    ObWr32(ctx, off + 4, (u32)(v >> 32));
}

static void ObStall(void *ctx, u32 us)
{
    UNREFERENCED_PARAMETER(ctx);
    while (us) {
        ULONG n = us > 50 ? 50 : us; /* StorPortStallExecution is a busy wait: short slices */
        StorPortStallExecution(n);
        us -= n;
    }
}

static const struct obans_os ObOsTemplate = {NULL, ObRd32, ObWr32, ObRd64, ObWr64, ObStall};

#ifdef OBANS_NATIVE
static PUCHAR ObNReg(OB_DEV *d, u32 region, u32 off, u32 bytes)
{
    return region < 4 && d->rbase[region] && off + bytes <= ObRegionBytes[region] ? d->rbase[region] + off : NULL;
}

static u32 ObNRd32(void *ctx, u32 region, u32 off)
{
    PUCHAR r = ObNReg(ctx, region, off, 4);
    return r ? StorPortReadRegisterUlong(ctx, (PULONG)r) : 0;
}

static void ObNWr32(void *ctx, u32 region, u32 off, u32 v)
{
    PUCHAR r = ObNReg(ctx, region, off, 4);
    if (r)
        StorPortWriteRegisterUlong(ctx, (PULONG)r, v);
}

static u64 ObNRd64(void *ctx, u32 region, u32 off) /* the ASC mailbox words are 64-bit registers: one access each */
{
    PUCHAR r = ObNReg(ctx, region, off, 8);
    return r ? StorPortReadRegisterUlong64(ctx, (PULONG64)r) : 0;
}

static void ObNWr64(void *ctx, u32 region, u32 off, u64 v)
{
    PUCHAR r = ObNReg(ctx, region, off, 8);
    if (r)
        StorPortWriteRegisterUlong64(ctx, (PULONG64)r, v);
}

/* monotonic microseconds from the generic timer: the core's waits end by real time as well as by their step count */
static u64 ObMonoUs(void *ctx)
{
    u64 now = (u64)_ReadStatusReg(ARM64_CNTVCT), frq = (u64)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 0));
    UNREFERENCED_PARAMETER(ctx);
    return frq ? (now / frq) * 1000000ull + (now % frq) * 1000000ull / frq : 0;
}

static const struct ans_io ObIoTemplate = {NULL, ObNRd32, ObNWr32, ObNRd64, ObNWr64, ObStall, NULL, NULL, ObMonoUs};

/* a status word where EL2 logs it (include/ans_native.h ANSN_GSTAT): the only diagnostic channel of a driver in WinPE */
static void ObStat(OB_DEV *d, u32 slot, u32 v)
{
    ObNWr32(d, OB_R_INFO, ANSN_GSTAT + 4u * slot, v);
}
#endif

/* ---- lock and completion ---- */

static void ObLock(OB_DEV *d, PSTOR_LOCK_HANDLE h)
{
    if (!d->dump)
        StorPortAcquireSpinLock(d, InterruptLock, NULL, h);
}

static void ObUnlock(OB_DEV *d, PSTOR_LOCK_HANDLE h)
{
    if (!d->dump)
        StorPortReleaseSpinLock(d, h);
}

static void ObSetStatus(PVOID srb, u8 scsi, u32 sense_n)
{
    if (scsi == OBANS_SC_GOOD) {
        SrbSetScsiStatus(srb, SCSISTAT_GOOD);
        SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
    } else if (scsi == OBANS_SC_CHECK) {
        SrbSetScsiStatus(srb, SCSISTAT_CHECK_CONDITION);
        SrbSetSrbStatus(srb, sense_n ? SRB_STATUS_ERROR | SRB_STATUS_AUTOSENSE_VALID : SRB_STATUS_ERROR);
        if (sense_n)
            SrbSetSenseInfoBufferLength(srb, (UCHAR)sense_n);
    } else { /* BUSY: the class driver retries a few times */
        SrbSetScsiStatus(srb, SCSISTAT_BUSY);
        SrbSetSrbStatus(srb, SRB_STATUS_BUSY);
    }
}

/* the tags of mask, completed in the core; their SRBs get their status and are appended to out[n..] for the notification (the caller holds the lock) */
static void ObMaskOr(u64 *dst, const u64 *src)
{
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        dst[w] |= src[w];
}

static void ObMaskClear(u64 *m)
{
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        m[w] = 0;
}

static u32 ObCollect(OB_DEV *d, const u64 *mask, PVOID out[OBANS_MAX_TAGS], u32 n)
{
#ifdef OBANS_NATIVE
    u64 now = ob_mask_any(mask) ? OB_NOW() : 0;
#endif
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++) {
        PVOID srb;
        u8 st = 0;
        int sn;
        if (!(t & 63u) && !mask[t >> 6]) { /* an empty word of the mask: the next one */
            t += 63u;
            continue;
        }
        if (!OBANS_M_TEST(mask, t))
            continue;
        srb = d->srb[t];
#ifdef OBANS_NATIVE
        if (!d->dump && d->srb[t]) {
            if (d->kcpu[t] != (u8)OB_CPU())
                d->pc[OB_CPU()].w[15]++;
            if (d->kdir[t])
                d->pc[OB_CPU()].w[OB_C_P_LATRD - OB_C_P_SUBWAIT] += now - d->kt[t];
        }
#endif
        d->srb[t] = NULL; /* before the core frees the tag: a StartIo that holds no lock may take the tag at once and store its own SRB here */
        sn = obans_complete(&d->core, t, &st, srb ? SrbGetSenseInfoBuffer(srb) : NULL, srb ? SrbGetSenseInfoBufferLength(srb) : 0);
        if (sn < 0) {
            d->srb[t] = srb; /* not completable: the tag was not freed */
            continue;
        }
        if (!srb)
            continue;
        if (st == OBANS_SC_BUSY) /* only an aborted tag completes BUSY here: its SRB is an aborted direct READ the reset kept */
            SrbSetSrbStatus(srb, SRB_STATUS_BUS_RESET);
        else
            ObSetStatus(srb, st, (u32)sn);
        if (st != OBANS_SC_GOOD)
            SrbSetDataTransferLength(srb, 0);
        out[n++] = srb;
    }
    return n;
}

static void ObNotify(OB_DEV *d, PVOID out[OBANS_MAX_TAGS], u32 n)
{
    for (u32 i = 0; i < n; i++)
        StorPortNotification(RequestComplete, d, out[i]);
}

static void ObIssueDpc(OB_DEV *d)
{
    StorPortIssueDpc(d, &d->dpc[OB_CPU()], NULL, NULL);
}

struct ob_collect_ctx {
    OB_DEV *d;
    PVOID *out;
    u32 n;
};

static void ObCollectCb(void *ctx, const u64 *tags)
{
    struct ob_collect_ctx *c = ctx;
    c->n = ObCollect(c->d, tags, c->out, c->n);
}

/* an SRB a reset aborted: BUS_RESET, nothing transferred; the caller sends the notification. The core never sees this SRB again. */
static void ObBusResetCb(void *ctx, void *srb)
{
    struct ob_collect_ctx *c = ctx;
    SrbSetSrbStatus(srb, SRB_STATUS_BUS_RESET);
    SrbSetDataTransferLength(srb, 0);
    c->out[c->n++] = srb;
}

#ifdef OBANS_NATIVE
/* an SRB the crashed coprocessor will never answer: a hardware error (sense key 4, ASC 0x44, internal target failure) and nothing transferred, so Windows fails the request
 * instead of waiting for a completion that cannot come; the caller sends the notification */
static void ObHwErrorCb(void *ctx, void *srb)
{
    static const u8 sense[18] = {0x70, 0, 4, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x44, 0, 0, 0, 0, 0}; /* fixed format: HARDWARE ERROR, internal target failure */
    struct ob_collect_ctx *c = ctx;
    ULONG cap = SrbGetSenseInfoBufferLength(srb);
    PVOID sb = SrbGetSenseInfoBuffer(srb);
    if (!sb)
        cap = 0;
    if (cap)
        memcpy(sb, sense, cap < sizeof(sense) ? cap : sizeof(sense));
    ObSetStatus(srb, OBANS_SC_CHECK, cap < 18 ? cap : 18);
    SrbSetDataTransferLength(srb, 0);
    c->out[c->n++] = srb;
}

/* the first ANSN_CRASH_DUMP_WORDS words of the crashlog buffer the coprocessor wrote before its crash report (driver memory), for gstat slot ANSN_GSTAT_CRASH_SLOT */
static u32 ObCrashlogCopy(const OB_DEV *d, u32 w[ANSN_CRASH_DUMP_WORDS])
{
    const struct obans_buf *b = &d->core.rtk.buf[0];
    u32 n = b->len / 4u < ANSN_CRASH_DUMP_WORDS ? b->len / 4u : ANSN_CRASH_DUMP_WORDS;
    if (!b->va)
        return 0;
    for (u32 i = 0; i < n; i++)
        w[i] = ((const volatile u32 *)b->va)[i];
    return n;
}
#endif

static u64 ObNowUs(OB_DEV *d)
{
    LARGE_INTEGER freq = {0}, c = {0};
    ULONG st = StorPortQueryPerformanceCounter(d, &freq, &c);
    u64 us = 0;
    bool ok = st == STOR_STATUS_SUCCESS && freq.QuadPart > 0 && c.QuadPart >= 0;
    if (ok)
        us = (u64)(c.QuadPart / freq.QuadPart) * 1000000ull + (u64)(c.QuadPart % freq.QuadPart) * 1000000ull / (u64)freq.QuadPart;
    return ob_clock_us(&d->clk, ok, us, OB_STEP_US);
}

/* count one StorPortPause (reg VANS_GSTAT_PAUSE) or StorPortResume (VANS_GSTAT_RESUME) where the vANS stats page shows it */
static void ObCount(OB_DEV *d, u32 reg, volatile LONG *n)
{
#ifdef OBANS_NATIVE
    UNREFERENCED_PARAMETER(d);
    UNREFERENCED_PARAMETER(reg);
    InterlockedIncrement(n);
#else
    ObWr32(d, reg, (u32)InterlockedIncrement(n));
#endif
}

static u32 ObLiveCount(const OB_DEV *d) /* tags submitted and not yet completed to Windows, not held for the quiet point */
{
    u32 n = 0;
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++)
        if (d->srb[t] && !OBANS_M_TEST(d->g.held, t))
            n++;
    return n;
}

static bool ObLive(const OB_DEV *d)
{
    return ObLiveCount(d) != 0;
}

static VOID ObTimer(PVOID ext);

#ifdef OBANS_NATIVE
static const WCHAR *const ObCntName[OB_C_N] = {L"isr", L"dpc", L"submit", L"tick", L"irq", L"irq_empty", L"xcpu", L"busy", L"writes", L"bounce", L"hw", L"caphit", L"tcbfail",
                                               L"sub_wait", L"sub_hold", L"sub_total", L"dpc_wait", L"dpc_hold", L"dpc_notify", L"dpc_calls", L"dpc_done", L"isr_hold", L"lat_rd"};

/* PASSIVE_LEVEL work item: the counters of the last idle tick as REG_DWORD values under Parameters\Stats (a reader over ssh needs no console) */
static VOID ObStatsWorker(PVOID ctx)
{
    OB_DEV *d = ctx;
    UNICODE_STRING name, val;
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    ULONG disp;
    RtlInitUnicodeString(&name, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\obansn\\Parameters\\Stats");
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateKey(&h, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, &disp))) {
        ULONG v;
        for (u32 i = 0; i < OB_C_N; i++) {
            v = d->pub[i];
            RtlInitUnicodeString(&val, ObCntName[i]);
            ZwSetValueKey(h, &val, 0, REG_DWORD, &v, sizeof(v));
        }
        v = d->pub[OB_C_HW] & 0xFFFFu; /* the two halves of "hw" by name: the most commands, and the most WRITEs, in flight at once */
        RtlInitUnicodeString(&val, L"hw_cmds");
        ZwSetValueKey(h, &val, 0, REG_DWORD, &v, sizeof(v));
        v = d->pub[OB_C_HW] >> 16;
        RtlInitUnicodeString(&val, L"hw_writes");
        ZwSetValueKey(h, &val, 0, REG_DWORD, &v, sizeof(v));
        v = (u32)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 0)); /* CNTFRQ_EL0, once the counter word 18 held it */
        RtlInitUnicodeString(&val, L"cntfrq");
        ZwSetValueKey(h, &val, 0, REG_DWORD, &v, sizeof(v));
        v = d->core.tags;
        RtlInitUnicodeString(&val, L"tags");
        ZwSetValueKey(h, &val, 0, REG_DWORD, &v, sizeof(v));
        v = d->pub_seq;
        RtlInitUnicodeString(&val, L"seq");
        ZwSetValueKey(h, &val, 0, REG_DWORD, &v, sizeof(v));
        ZwClose(h);
    }
    InterlockedExchange(&d->wi_busy, 0);
}
#endif

/* arm the tick: the watchdog period while a tag is live (1 ms once the interrupt proved not to arrive), and to the quiet point; the caller holds the lock. No timer exists in a dump. */
static void ObArm(OB_DEV *d)
{
    u32 us;
    if (d->dump || d->g.armed)
        return;
    us = ob_gate_next_us(&d->g, ObLive(d), ObNowUs(d));
#ifdef OBANS_NATIVE
    if (!us || us > OB_SERVICE_US) /* the coprocessor's mailbox is served from this tick whether or not a request is out */
        us = OB_SERVICE_US;
    if (ObLive(d) && us > OB_LIVE_POLL_US)
        us = OB_LIVE_POLL_US;
#endif
    if (!us)
        return;
    d->g.armed = 1;
    StorPortNotification(RequestTimerCall, d, ObTimer, us);
}

static BOOLEAN ObInterrupt(PVOID ext)
{
    OB_DEV *d = ext;
    u64 done[OBANS_MASK_WORDS] = {0};
    u32 n;
#ifdef OBANS_NATIVE
    u64 t0 = OB_NOW();
#endif
    if (!ob_gate_enter(&d->g)) { /* a reset runs: the core is not ours to read. The line is level: keep it down meanwhile (the bring-up opens it) */
        if (!d->dump)
            obans_irq_mask(&d->core);
        return FALSE;
    }
    n = d->dump ? obans_poll(&d->core, done) : obans_isr(&d->core, done); /* obans_isr wrote the CQ head doorbell before it returned: the level line is down */
#ifdef OBANS_NATIVE
    if (!d->dump) {
        d->cnt[OB_C_ISR] += n;
        d->cnt[n ? OB_C_IRQ : OB_C_IRQ_EMPTY]++;
        if (n)
            obans_irq_mask(&d->core); /* macOS's filter: no more interrupts until the DPC has looked at an empty CQ and unmasks */
    }
#endif
    if (n) {
        ObMaskOr(d->done, done);
        ob_gate_irq(&d->g);
    }
    if (n && d->dump) { /* no DPC in a dump: complete here */
        PVOID out[OBANS_MAX_TAGS];
        u32 c = ObCollect(d, d->done, out, 0);
        ObMaskClear(d->done);
        ob_gate_leave(&d->g);
        ObNotify(d, out, c);
        return TRUE;
    }
    ob_gate_leave(&d->g);
#ifdef OBANS_NATIVE
    d->pc[OB_CPU()].w[OB_C_P_ISRHOLD - OB_C_P_SUBWAIT] += OB_NOW() - t0;
#endif
    if (!n)
        return FALSE;
    ObIssueDpc(d);
    return TRUE;
}

static VOID ObDpc(PSTOR_DPC dpc, PVOID ext, PVOID a1, PVOID a2)
{
    OB_DEV *d = ext;
    STOR_LOCK_HANDLE lh = {0};
    PVOID out[OBANS_MAX_TAGS];
    u32 n = 0;
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(a1);
    UNREFERENCED_PARAMETER(a2);
#ifdef OBANS_NATIVE
    /* The CQ is the driver's own memory and reading it costs nothing, so the DPC looks again after each batch: under load the next completions are there
     * before the line could raise another interrupt (run ans-n5-1: 0.46 interrupts per IO, each one an EL2 forward and the guest's acknowledge). Bounded;
     * whatever is left raises the line. */
    struct ob_pc *pc = &d->pc[OB_CPU()];
    BOOLEAN drained = FALSE;
    pc->w[OB_C_P_DPCCALLS - OB_C_P_SUBWAIT]++;
    for (u32 round = 0; round < OB_DPC_ROUNDS; round++) {
        u64 done[OBANS_MASK_WORDS] = {0};
        u32 found = 0;
        u64 t0, t1, t2, t3;
        /* No lock for a look that would find nothing: the ISR left its tags in d->done, and a CQE that is not there yet raises the line again. Under many
         * threads every DPC took the one lock for an empty CQ (a CPU spinning on it is a CPU not submitting). */
        if (!(d->tune & 8u) && !ob_mask_any(d->done) && !obans_cq_peek(&d->core)) {
            drained = TRUE;
            break;
        }
        t0 = OB_NOW();
        ObLock(d, &lh);
        t1 = OB_NOW();
        if (ob_gate_enter(&d->g)) {
            if (d->core.up)
                found = obans_poll(&d->core, done);
            d->cnt[OB_C_DPC] += found;
            ObMaskOr(d->done, done);
            n = ObCollect(d, d->done, out, 0);
            ObMaskClear(d->done);
            ob_gate_leave(&d->g);
        }
        ObUnlock(d, &lh);
        t2 = OB_NOW();
        ObNotify(d, out, n);
        t3 = OB_NOW();
        pc->w[OB_C_P_DPCWAIT - OB_C_P_SUBWAIT] += t1 - t0;
        pc->w[OB_C_P_DPCHOLD - OB_C_P_SUBWAIT] += t2 - t1;
        pc->w[OB_C_P_DPCNOTIFY - OB_C_P_SUBWAIT] += t3 - t2;
        pc->w[OB_C_P_DPCDONE - OB_C_P_SUBWAIT] += n;
        n = 0;
        if (d->tune & 16u)
            break;
    }
    if (!drained) { /* the rounds ran out with work left: the interrupt is masked, so this DPC runs again (after the other DPCs of the processor) */
        InterlockedIncrement(&d->n_caphit);
        ObIssueDpc(d);
    } else if (d->core.irq_masked) { /* the last look found nothing: open the line (a CQ entry that came since raises it at once) */
        ObLock(d, &lh);
        if (ob_gate_enter(&d->g)) {
            obans_irq_unmask(&d->core);
            ob_gate_leave(&d->g);
        }
        ObUnlock(d, &lh);
    }
#else
    ObLock(d, &lh);
    if (ob_gate_enter(&d->g)) { /* during a reset the tags stay in d->done: the tick after it collects them */
        n = ObCollect(d, d->done, out, 0);
        ObMaskClear(d->done);
        ob_gate_leave(&d->g);
    }
    ObUnlock(d, &lh);
    ObNotify(d, out, n);
#endif
}

/* HW_TIMER: no lock is assumed here, so the work is queued as a DPC, which takes the lock itself */
static VOID ObTimer(PVOID ext)
{
    OB_DEV *d = ext;
    StorPortIssueDpc(d, &d->tdpc, NULL, NULL);
}

/* the tick: the quiet point (release the bounce buffer, complete the tags a reset aborted), and, while a tag is live, one poll of the core
 * (a CSTS read is an EL2 exit: the mediator's completion walk runs and posts into the CQ). With the interrupt working this finds nothing and is only the
 * watchdog; what it does find is counted (VANS_GSTAT_WDOG, `monitor nvme` wdog=). Re-arms itself while there is something to wait for. */
static VOID ObTickDpc(PSTOR_DPC dpc, PVOID ext, PVOID a1, PVOID a2)
{
    OB_DEV *d = ext;
    STOR_LOCK_HANDLE lh = {0};
    PVOID out[OBANS_MAX_TAGS];
    u32 n = 0;
    u64 done[OBANS_MASK_WORDS] = {0};
    BOOLEAN resume = FALSE;
#ifdef OBANS_NATIVE
    u32 snap[OB_C_N] = {0}, changed = 0, hbv = 0, crash_w[ANSN_CRASH_DUMP_WORDS], crash_n = 0;
    BOOLEAN crashed = FALSE;
#endif
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(a1);
    UNREFERENCED_PARAMETER(a2);
    ObLock(d, &lh);
    d->g.armed = 0;
    if (ob_gate_enter(&d->g)) {
        struct ob_collect_ctx cc = {d, out, 0};
        BOOLEAN held = ob_mask_any(d->g.held) ? TRUE : FALSE;
        /* the mediator reports no orphan, or CAP.TO after the reset that aborted them: the hardware has finished or failed every orphaned command. Completes the due tags, then releases the bounce buffer. */
        ob_gate_quiet_point(&d->g, &d->core, held ? obans_orphan_mask(&d->core) : ~0u, ObNowUs(d), ObCollectCb, &cc); /* the register read is an EL2 exit: only while a tag is held */
        n = cc.n;
        resume = held && !ob_mask_any(d->g.held); /* the last quarantined tag is free: the reset's pause ends */
#ifdef OBANS_NATIVE
        if (d->core.tags && !d->core.rtk.crashed && !obans_service(&d->core)) { /* the coprocessor crashed: the core is down, requests fail from here on */
            u64 live[OBANS_MASK_WORDS];
            ObStat(d, 4, 0xC0000000u | d->core.rtk.why);
            /* since 1.0.0.14: nothing will complete again, so Windows is not left waiting (a hang with no message): what the ISR had consumed before the crash completes with its
             * real result, every other SRB still out (not one a reset holds back) with a hardware error */
            cc.n = n;
            cc.n = ObCollect(d, d->done, out, cc.n);
            ObMaskClear(d->done);
            ob_gate_live_srbs(d->srb, d->g.held, live);
            ob_gate_drop_srbs(d->srb, live, ObHwErrorCb, &cc);
            n = cc.n;
            crash_n = ObCrashlogCopy(d, crash_w);
            crashed = TRUE;
        }
        if (d->core.n_oow > d->oow_next) { /* WRITEs the window refused: said at 1, 2, 4, ... so a flood is a few lines */
            ObStat(d, 7, d->core.n_oow);
            d->oow_next = d->oow_next ? d->oow_next * 2 : 1;
        }
#endif
        if (d->core.up)
            obans_irq_unmask(&d->core); /* a mask the DPC never lifted (a DPC that was lost, a reset) must not outlive a tick */
        if (d->core.up && ObLive(d)) {
            u32 found = obans_poll(&d->core, done);
            ObMaskOr(d->done, done);
            ob_gate_tick(&d->g, found != 0);
#ifdef OBANS_NATIVE
            d->cnt[OB_C_TICK] += found;
#endif
#ifndef OBANS_NATIVE
            if (found)
                ObWr32(d, VANS_GSTAT_WDOG, d->g.finds);
#endif
        }
        n = ObCollect(d, d->done, out, n);
        ObMaskClear(d->done);
#ifdef OBANS_NATIVE
        if (ObLive(d) && (++d->hb & 15u) == 0) { /* heartbeat for a freeze: bit 31, bits 17..30 live ticks / 16, bit 16 interrupt masked, 15..8 tags in flight, 7..0 IO CQ head; it stops when the tick does */
            u32 nl = ObLiveCount(d);
            hbv = 0x80000000u | ((d->hb >> 4) & 0x3FFFu) << 17 | (d->core.irq_masked ? 1u << 16 : 0) | (nl & 0xFFu) << 8 | (d->core.iocq_head & 0xFFu);
        }
        d->cnt_idle = ObLive(d) ? 0 : d->cnt_idle + (d->cnt_idle < 2);
        if (d->cnt_idle >= 2) { /* a quiet adapter: the writes below are EL2 exits and console lines, not for the middle of a load */
            {
                u64 x = 0;
                for (u32 c = 0; c < OB_MAX_CPUS; c++)
                    x += d->pc[c].w[15];
                d->cnt[OB_C_XCPU] = (u32)x;
            }
            d->cnt[OB_C_BOUNCE] = d->core.n_bounce;
            d->cnt[OB_C_HW] = (d->core.hw_flight & 0xFFFFu) | (d->core.hw_wr_flight << 16);
            d->cnt[OB_C_CAPHIT] = d->core.n_cap + (u32)d->n_caphit;
            d->cnt[OB_C_TCBFAIL] = d->core.n_inval_bad;
            for (u32 k = 0; k < OB_C_NPERF; k++) {
                u64 sum = 0;
                for (u32 c = 0; c < OB_MAX_CPUS; c++)
                    sum += d->pc[c].w[k];
                d->cnt[OB_C_P_SUBWAIT + k] = k == OB_C_P_DPCCALLS - OB_C_P_SUBWAIT || k == OB_C_P_DPCDONE - OB_C_P_SUBWAIT ? (u32)sum : (u32)(sum >> 3);
            }
            for (u32 i = 0; i < OB_C_N; i++) {
                snap[i] = d->cnt[i];
                if (snap[i] != d->cnt_sent[i])
                    changed |= 1u << i;
                d->cnt_sent[i] = snap[i];
            }
        }
#endif
        ObArm(d);
        ob_gate_leave(&d->g);
    }
    ObUnlock(d, &lh);
#ifdef OBANS_NATIVE
    for (u32 i = 0; i < OB_C_N; i++)
        if (changed & (1u << i))
            ObStat(d, ANSN_GSTAT_CNT + i, snap[i]);
    if (hbv)
        ObStat(d, ANSN_GSTAT_CNT + OB_C_BUSY, hbv);
    if (crashed) { /* the dump of the crashlog buffer: the marker | the word count, then the words in order (ans_native.h, slot 31): EL2 logs one line each */
        ObStat(d, ANSN_GSTAT_CRASH_SLOT, ANSN_GSTAT_CRASH_MARK | crash_n);
        for (u32 i = 0; i < crash_n; i++)
            ObStat(d, ANSN_GSTAT_CRASH_SLOT, crash_w[i]);
    }
    if (changed && !(d->tune & 0x10000u) && InterlockedCompareExchange(&d->wi_busy, 1, 0) == 0) { /* Tune bit 16: no registry publication */ /* the registry copy: written by a work item, the tick is at DISPATCH_LEVEL */
        memcpy(d->pub, snap, sizeof(d->pub));
        d->pub_seq++;
        ExQueueWorkItem(&d->wi, DelayedWorkQueue);
    }
#endif
    if (resume) {
        StorPortResume(d);
        ObCount(d, VANS_GSTAT_RESUME, &d->n_resume);
    }
    ObNotify(d, out, n);
}

/* ---- requests ---- */

static BOOLEAN ObBuildIo(PVOID ext, PSCSI_REQUEST_BLOCK s)
{
    OB_DEV *d = ext;
    PVOID srb = s;
    OB_SRB *x = SrbGetMiniportContext(srb);
    UCHAR path, target, lun;
    UCHAR status = SRB_STATUS_INVALID_REQUEST;

    switch (SrbGetSrbFunction(srb)) {
    case SRB_FUNCTION_EXECUTE_SCSI:
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
        SrbGetPathTargetLun(srb, &path, &target, &lun);
        if (path || target || lun) {
            status = SRB_STATUS_NO_DEVICE;
            break;
        }
        x->n_sg = 0;
        x->va = NULL;
        if (SrbGetDataTransferLength(srb)) {
            PSTOR_SCATTER_GATHER_LIST sg = StorPortGetScatterGatherList(d, s);
            if (sg && sg->NumberOfElements > OB_MAX_SG)
                break;
            for (u32 i = 0; sg && i < sg->NumberOfElements; i++) {
                x->sg[i].pa = (u64)sg->List[i].PhysicalAddress.QuadPart;
                x->sg[i].len = sg->List[i].Length;
            }
            x->n_sg = sg ? sg->NumberOfElements : 0;
            x->va = SrbGetDataBuffer(srb);
            if (!x->va && x->n_sg && !obans_prp_direct_ok(x->sg, x->n_sg, SrbGetDataTransferLength(srb)))
                StorPortGetSystemAddress(d, s, &x->va); /* a READ or WRITE is not mapped for us; only the bounce copy needs the address */
        }
        return TRUE;
    case SRB_FUNCTION_PNP:
        status = SRB_STATUS_SUCCESS;
        break;
    default: /* POWER (no power-down), IO_CONTROL, resets Storport answers itself */
        break;
    }
    SrbSetSrbStatus(srb, status);
    StorPortNotification(RequestComplete, d, srb);
    return FALSE;
}

static BOOLEAN ObStartIo(PVOID ext, PSCSI_REQUEST_BLOCK s)
{
    OB_DEV *d = ext;
    PVOID srb = s;
    OB_SRB *x = SrbGetMiniportContext(srb);
    static const u8 sync_cache10[10] = {0x35};
    struct obans_req r;
    STOR_LOCK_HANDLE lh = {0};
    enum obans_rc rc;
    u32 tag = 0, sense_n = 0;
    u8 st = 0;
    BOOLEAN reaped = FALSE;
#ifdef OBANS_NATIVE
    u64 ts0 = OB_NOW(), ts1, ts2, ts3;
    BOOLEAN hint = FALSE;
#endif

    memset(&r, 0, sizeof(r));
    if (SrbGetSrbFunction(srb) == SRB_FUNCTION_EXECUTE_SCSI) {
        r.cdb = (const u8 *)SrbGetCdb(srb);
        r.cdb_len = SrbGetCdbLength(srb);
    } else { /* FLUSH and SHUTDOWN: SYNCHRONIZE CACHE, an immediate GOOD in a read-only build */
        r.cdb = sync_cache10;
        r.cdb_len = sizeof(sync_cache10);
    }
    r.sg = x->sg;
    r.n_sg = x->n_sg;
    r.bytes = SrbGetDataTransferLength(srb);
    r.data_in = (SrbGetSrbFlags(srb) & SRB_FLAGS_DATA_IN) != 0;
    r.sense = SrbGetSenseInfoBuffer(srb);
    r.sense_cap = SrbGetSenseInfoBufferLength(srb);
    r.buf_va = x->va;

#ifdef OBANS_NATIVE
    /* Two steps (obans.h): the command is built with no lock held, by as many processors as Storport calls StartIo on; the interrupt lock is taken for
     * the doorbell write alone (and for a look at the CQ: what has completed meanwhile is consumed here, the DPC completes the SRBs). The gate counts this
     * call in from before the first step to after the second, so a reset never finds a command built and not sent. */
    if (ob_gate_enter(&d->g)) {
        rc = obans_scsi_prepare(&d->core, &r, &tag, &st);
        if (rc == OBANS_SUBMITTED)
            d->srb[tag] = srb; /* the tag is this call's own; in place before the doorbell, so the completion finds it */
        if (rc == OBANS_SUBMITTED || rc == OBANS_LOCKED) {
            hint = TRUE; /* the look at the CQ under the lock is the submit's reap (a peek before the lock made it stale: one thread at qd32 fell from ~190k to 124k IOPS) */
            ts1 = OB_NOW();
            ObLock(d, &lh);
            ts2 = OB_NOW();
            if (rc == OBANS_LOCKED) { /* a request for the one bounce buffer: the whole submit under the lock */
                rc = obans_scsi(&d->core, &r, &tag, &st);
                if (rc == OBANS_SUBMITTED)
                    d->srb[tag] = srb;
            } else if (d->core.rtk.crashed) {
                /* the coprocessor crashed after this request was built (the tick holds this lock when it fails the SRBs): a doorbell would go to a dead controller. The tick
                 * completed this SRB if it had been stored by then (srb[tag] is NULL: nothing more to do), else it is completed here with an error. */
                if (d->srb[tag] == srb) {
                    d->srb[tag] = NULL;
                    rc = OBANS_ERR;
                }
            } else {
                obans_kick(&d->core, tag);
            }
            if (rc == OBANS_SUBMITTED) {
                d->kt[tag] = ts2;
                d->kdir[tag] = r.data_in;
                d->kcpu[tag] = (u8)OB_CPU();
                ObArm(d);
                if (!d->dump) {
                    u64 done[OBANS_MASK_WORDS] = {0};
                    u32 found = hint ? obans_reap(&d->core, done, OB_REAP_MAX) : 0;
                    if (found) {
                        d->cnt[OB_C_SUBMIT] += found;
                        ObMaskOr(d->done, done);
                        reaped = TRUE;
                    }
                    if (!r.data_in)
                        if (r.bytes)
                            d->cnt[OB_C_WRITES]++;
                }
            }
            ObUnlock(d, &lh);
            ts3 = OB_NOW();
            {
                struct ob_pc *pc = &d->pc[OB_CPU()];
                pc->w[OB_C_P_SUBWAIT - OB_C_P_SUBWAIT] += ts2 - ts1;
                pc->w[OB_C_P_SUBHOLD - OB_C_P_SUBWAIT] += ts3 - ts2;
                pc->w[OB_C_P_SUBTOTAL - OB_C_P_SUBWAIT] += ts3 - ts0;
            }
        }
        if (rc == OBANS_BUSY)
            InterlockedIncrement(&d->n_busy);
        ob_gate_leave(&d->g);
    } else {
        rc = OBANS_BUSY; /* a reset runs */
    }
#else
    ObLock(d, &lh);
    if (ob_gate_enter(&d->g)) {
        rc = obans_scsi(&d->core, &r, &tag, &st);
        if (rc == OBANS_SUBMITTED) {
            d->srb[tag] = srb;
            ObArm(d);
        }
        ob_gate_leave(&d->g);
    } else {
        rc = OBANS_BUSY; /* a reset runs */
    }
    ObUnlock(d, &lh);
#endif
    if (reaped)
        ObIssueDpc(d);

    if (rc == OBANS_SUBMITTED)
        return TRUE;
    if (rc == OBANS_DONE) {
        SrbSetDataTransferLength(srb, st == OBANS_SC_GOOD ? r.bytes : 0);
        if (st == OBANS_SC_CHECK && r.sense && r.sense_cap)
            sense_n = r.sense_cap < 18 ? r.sense_cap : 18;
        ObSetStatus(srb, st, sense_n);
    } else if (rc == OBANS_BUSY) {
        ObSetStatus(srb, OBANS_SC_BUSY, 0);
    } else {
        SrbSetSrbStatus(srb, SRB_STATUS_ERROR);
    }
    StorPortNotification(RequestComplete, d, srb);
    return TRUE;
}

/* ---- start, reset, adapter control ---- */

static BOOLEAN ObBringUp(OB_DEV *d)
{
#ifdef OBANS_NATIVE
    struct ans_io io = ObIoTemplate;
    int rc;
    io.ctx = d;
    /* a dump runs after a bugcheck: the RTKit session of the dead instance is up and cannot be started again, only attached to */
    rc = d->dump ? obans_native_attach(&d->core, &io, &d->mem, &d->info) : obans_native_start(&d->core, &io, &d->mem, &d->info);
    ObStat(d, 0, (u32)rc);
    ObStat(d, 1, d->core.rtk.why | (d->core.rtk.n_rx << 8));
    ObStat(d, 2, d->core.rtk.pool_used);
    ObStat(d, 3, (d->core.n_clamp << 28) | (d->core.qe << 16) | d->core.tags); /* since 1.0.0.12: tags in use, queue depth told to the ANS, bring-ups that cut it to CAP.MQES + 1 (the TCB_STAT count is word 20) */
    if (rc && d->core.admin_fail)
        ObStat(d, 5, d->core.admin_fail); /* since 1.0.0.13: the admin step that failed (1 Create IO CQ, 2 Create IO SQ, 3 Identify, 4 nsze) << 24 | why << 16 | NVMe status; word 5 is the stop rc only once a start has worked */
    return rc == 0;
#else
    struct obans_os os = ObOsTemplate;
    os.ctx = d;
    return obans_start(&d->core, &os, &d->mem) == 0;
#endif
}

static BOOLEAN ObPassiveInit(PVOID ext)
{
    OB_DEV *d = ext;
    BOOLEAN ok;
#ifdef OBANS_NATIVE
    ObStat(d, 24, 1); /* passive init entered */
#endif
    ok = ObBringUp(d);
    if (!ok)
        StorPortDebugPrint(0, "obans: obans_start failed, device not started\n");
#ifdef OBANS_NATIVE
    if (ok)
        StorPortIssueDpc(d, &d->tdpc, NULL, NULL); /* the first tick: it arms the periodic mailbox service */
#endif
    return ok; /* obans_start can wait CAP.TO: PASSIVE_LEVEL */
}

/* vANS reset, bounded (200 ms per wait, about 1.1 s in all) and serialised against the entry points by the glue itself: resetting makes StartIo answer BUSY and
 * the ISR, the DPC and the tick leave the core alone, then it waits for the entry points inside the core to leave. Every SRB accepted by StartIo and not completed
 * is completed here, before the reset returns (Storport does not complete or requeue them; one left over after a successful reset is bugcheck 0xF0): the ones
 * the ISR had consumed with their own status, the ones the reset aborted with SRB_STATUS_BUS_RESET. The aborted TAGS are not freed here: their hardware commands may
 * still write into the buffers (obans.h, bounce quarantine) and may still post a CQE, which the core consumes and ignores. They are held, exactly one release each,
 * until the quiet point (CAP.TO), which the tick DPC reaches; the adapter is paused for CAP.TO meanwhile and resumed there. A dump has no timer: the quiet point is at once.
 * One departure from the contract: the SRB of an aborted READ that targets the SRB's own pages (no bounce) is held to the quiet point as well and completed there with
 * BUS_RESET, because completing it gives those pages back to Windows while the orphan may still write into them. Storport may time such an SRB out and reset again
 * before the quiet point (bugcheck 0xF0 if it then insists); the other choice is silent memory corruption. */
static BOOLEAN ObReset(OB_DEV *d)
{
    PVOID out[OBANS_MAX_TAGS];
    struct ob_collect_ctx cc = {d, out, 0};
    u64 mask[OBANS_MASK_WORDS] = {0}, keep[OBANS_MASK_WORDS], drop[OBANS_MASK_WORDS];
    u32 to = d->core.to_us;
    int rc;
    d->g.resetting = 1;
    __dmb(_ARM64_BARRIER_SY);
    if (!d->dump) /* a dump is one thread and has no clock to read */
        for (u64 end = ObNowUs(d) + OB_DRAIN_US, iters = 0; d->g.in_core && ObNowUs(d) < end && ++iters < ob_wait_max_iters(OB_DRAIN_US, 50);)
            ObStall(d, 50);
    if (d->g.in_core) { /* nothing was reset; a tick or DPC that ran meanwhile skipped the core and did not re-arm */
        StorPortDebugPrint(0, "obans: reset found an entry point inside the core for 100 ms, nothing reset, SRBs left to Storport's timeout\n");
        d->g.resetting = 0;
        if (!d->dump)
            StorPortIssueDpc(d, &d->tdpc, NULL, NULL);
        return FALSE;
    }
    __dmb(_ARM64_BARRIER_SY); /* the loads below (srb[], done) come after the load of in_core that saw 0 */
    d->core.to_us = to < OB_RESET_WAIT_US ? to : OB_RESET_WAIT_US;
    rc = obans_reset(&d->core);
    d->core.to_us = to;
    obans_isr(&d->core, mask); /* the aborted tags, once; needs no controller */
    cc.n = ObCollect(d, d->done, out, 0); /* finished before the reset: their result is real */
    ObMaskClear(d->done);
    ob_gate_hold_srbs(&d->core, mask, keep);
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        drop[w] = mask[w] & ~keep[w];
    ob_gate_drop_srbs(d->srb, drop, ObBusResetCb, &cc);
    if (d->dump) { /* no timer in a dump: every held tag is due at once (quiet point 1 us, now 1 us) */
        ob_gate_reset_done(&d->g, mask, 0, 0);
        ob_gate_quiet_point(&d->g, &d->core, obans_orphan_mask(&d->core), 1, ObCollectCb, &cc);
    } else {
        ob_gate_reset_done(&d->g, mask, ObNowUs(d), to);
        if (ob_mask_any(mask)) { /* not documented as legal inside HwStorResetBus: StartIo answers BUSY without it. Whole seconds, rounded up, from CAP.TO */
            StorPortPause(d, (to + 999999u) / 1000000u);
            ObCount(d, VANS_GSTAT_PAUSE, &d->n_pause);
        }
    }
    __dmb(_ARM64_BARRIER_SY);
    d->g.resetting = 0;
    if (!d->dump)
        StorPortIssueDpc(d, &d->tdpc, NULL, NULL); /* the tick arms the quiet point under the lock */
    ObNotify(d, out, cc.n);
    return rc == 0;
}

static BOOLEAN ObResetBus(PVOID ext, ULONG path)
{
    UNREFERENCED_PARAMETER(path);
    return ObReset(ext);
}

#if OBANS_WRITE_BUILD
/* write build only: make the mediator forward a FLUSH before the shutdown; polled, bounded by CAP.TO */
static void ObFlush(OB_DEV *d)
{
    static const u8 sync_cache10[10] = {0x35};
    struct obans_req r;
    u32 tag = 0;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st;
    memset(&r, 0, sizeof(r));
    r.cdb = sync_cache10;
    r.cdb_len = sizeof(sync_cache10);
    if (obans_scsi(&d->core, &r, &tag, &st) != OBANS_SUBMITTED)
        return;
#ifdef OBANS_NATIVE
    u64 t0 = ObMonoUs(d);
#define OB_FLUSH_OVER() (ObMonoUs(d) - t0 > d->core.to_us)
#else
#define OB_FLUSH_OVER() 0
#endif
    for (u32 waited = 0; waited <= d->core.to_us && !OBANS_M_TEST(done, tag) && !OB_FLUSH_OVER(); waited += OB_STEP_US) {
        obans_poll(&d->core, done);
        if (!OBANS_M_TEST(done, tag))
            ObStall(d, OB_STEP_US);
    }
    obans_complete(&d->core, tag, &st, NULL, 0);
}
#endif

/* design 4, S4 -> S5: FLUSH (write builds), CC.SHN = normal, wait SHST = complete. The queue deletes are virtual-only and the core has no entry for them. */
#ifdef OBANS_NATIVE
/* native stop: queues deleted, CC.SHN, CC.EN 0, RTKit QUIESCED with the ASC left running (the driver cannot reset the coprocessor, so it is not put to
 * sleep). A restart is then a fresh start from the handshake. */
static SCSI_ADAPTER_CONTROL_STATUS ObStop(OB_DEV *d)
{
    int rc;
    u32 to = d->core.to_us;
    d->core.to_us = to < OB_STOP_NATIVE_US ? to : OB_STOP_NATIVE_US; /* Stop runs synchronised with the interrupt: every wait of it ends at this cap */
#if OBANS_WRITE_BUILD
    ObFlush(d);
#endif
    rc = obans_release(&d->core, OBANS_REL_STOP);
    d->core.to_us = to;
    ObStat(d, 5, (u32)rc);
    return rc == 0 ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
}
#else
static SCSI_ADAPTER_CONTROL_STATUS ObStop(OB_DEV *d)
{
    u32 to = d->core.to_us, wait = to < OB_STOP_WAIT_US ? to : OB_STOP_WAIT_US;
    SCSI_ADAPTER_CONTROL_STATUS rc = ScsiAdapterControlUnsuccessful;
    u64 end = ObNowUs(d) + wait;
    u32 iters = 0, max = ob_wait_max_iters(wait, OB_STEP_US);
    d->core.to_us = wait; /* Stop runs with Storport's I/O already stopped, so it needs no ob_gate_enter; the flush wait of a write build uses the core's budget */
#if OBANS_WRITE_BUILD
    ObFlush(d);
#endif
    ObWr32(d, VANS_CC, ObRd32(d, VANS_CC) | OB_CC_SHN_NORMAL);
    do {
        if (((ObRd32(d, VANS_CSTS) >> OB_CSTS_SHST_SHIFT) & 3u) == OB_SHST_COMPLETE) {
            rc = ScsiAdapterControlSuccess;
            break;
        }
        ObStall(d, OB_STEP_US);
    } while (ObNowUs(d) < end && ++iters < max);
    d->core.to_us = to;
    return rc;
}
#endif

static SCSI_ADAPTER_CONTROL_STATUS ObAdapterControl(PVOID ext, SCSI_ADAPTER_CONTROL_TYPE type, PVOID param)
{
    OB_DEV *d = ext;
    switch (type) {
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST l = param;
        static const SCSI_ADAPTER_CONTROL_TYPE want[] = {ScsiQuerySupportedControlTypes, ScsiStopAdapter, ScsiRestartAdapter, ScsiSetRunningConfig};
        for (u32 i = 0; i < sizeof(want) / sizeof(want[0]); i++)
            if ((ULONG)want[i] < l->MaxControlType)
                l->SupportedTypeList[want[i]] = TRUE;
        return ScsiAdapterControlSuccess;
    }
#ifdef OBANS_NATIVE
    case ScsiStopAdapter: {
        SCSI_ADAPTER_CONTROL_STATUS rc;
        d->in_control = TRUE;
        rc = ObStop(d);
        d->in_control = FALSE;
        return rc;
    }
    case ScsiRestartAdapter: {
        BOOLEAN ok;
        d->in_control = TRUE;
        ok = d->core.rtk.up ? ObReset(d) : ObBringUp(d); /* stopped by ObStop: the session is gone, start again from the handshake */
        d->in_control = FALSE;
        if (ok)
            StorPortIssueDpc(d, &d->tdpc, NULL, NULL);
        return ok ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
    }
#else
    case ScsiStopAdapter:
        return ObStop(d);
    case ScsiRestartAdapter:
        return ObReset(d) ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
#endif
    case ScsiSetRunningConfig:
        return ScsiAdapterControlSuccess;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

static BOOLEAN ObInitialize(PVOID ext)
{
    OB_DEV *d = ext;
    if (d->dump)
        return ObBringUp(d);
    for (u32 c = 0; c < 64; c++)
        StorPortInitializeDpc(d, &d->dpc[c], ObDpc);
    StorPortInitializeDpc(d, &d->tdpc, ObTickDpc);
#ifdef OBANS_NATIVE
    ExInitializeWorkItem(&d->wi, ObStatsWorker, d);
    {
        /* Without these Storport calls HwStartIo for one request at a time and completes everything on the interrupt's processor (the mediated build
         * never asked: its ceiling was elsewhere). The core is still entered under ObLock, so concurrent StartIo calls are safe. What Storport does
         * not offer is not asked for; a refusal changes nothing. */
        PERF_CONFIGURATION_DATA pc;
        memset(&pc, 0, sizeof(pc));
        pc.Version = STOR_PERF_VERSION;
        pc.Size = sizeof(pc);
        if (d->tune & 4u) {
            ObStat(d, 6, 0x20000000u | d->tune);
        } else if (StorPortInitializePerfOpts(d, TRUE, &pc) == STOR_STATUS_SUCCESS) {
            pc.Flags &= STOR_PERF_DPC_REDIRECTION | STOR_PERF_CONCURRENT_CHANNELS |
                        ((d->tune & 0x20u) ? STOR_PERF_OPTIMIZE_FOR_COMPLETION_DURING_STARTIO : 0) |
                        ((d->tune & 0x40u) ? STOR_PERF_DPC_REDIRECTION_CURRENT_CPU : 0) | ((d->tune & 0x80u) ? STOR_PERF_HETEROGENEOUS_CPU : 0);
            if (d->tune & 1u)
                pc.Flags &= ~STOR_PERF_DPC_REDIRECTION;
            if (d->tune & 2u)
                pc.Flags &= ~STOR_PERF_CONCURRENT_CHANNELS;
            if (pc.Flags & STOR_PERF_CONCURRENT_CHANNELS)
                pc.ConcurrentChannels = (d->tune >> 8) & 0xFFu ? (d->tune >> 8) & 0xFFu : KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
            ObStat(d, 6, StorPortInitializePerfOpts(d, FALSE, &pc) == STOR_STATUS_SUCCESS ? pc.Flags : 0x80000000u | pc.Flags);
        } else {
            ObStat(d, 6, 0x40000000u);
        }
    }
#endif
    return StorPortEnablePassiveInitialization(d, ObPassiveInit);
}


#ifdef OBANS_NATIVE
/* A status word from before any adapter exists (AddDevice, the first line of HwFindAdapter; NEVER DriverEntry: the info page exists only under the native image and an access on any other faults the guest): the info page is mapped for one store. PASSIVE_LEVEL only. Boot-start diagnostics. */
static BOOLEAN ObNativeTablePresent(void);
static void ObEarly(u32 slot, u32 v)
{
    PHYSICAL_ADDRESS pa;
    volatile u32 *p;
    /* the mediator image also publishes an OBNV0002 placeholder (no resources) so that Windows installs this driver on it; there the info page does not exist */
    if (!ObNativeTablePresent())
        return;
    pa.QuadPart = (LONGLONG)ANSN_INFO_IPA;
    p = (volatile u32 *)MmMapIoSpace(pa, 4096, MmNonCached);
    if (p) {
        p[(ANSN_GSTAT / 4) + slot] = v;
        MmUnmapIoSpace((PVOID)p, 4096);
    }
}
#else
#define ObEarly(slot, v) ((void)0)
#endif

#ifdef OBANS_NATIVE
/* HwFindAdapter progress in status word 22 (high half: the stage, low half: a value), 23: the last failure; boot-start diagnostics, EL2 logs it. Only after the info page is mapped. */
static void ObFa(OB_DEV *d, u32 stage, u32 v)
{
    ObStat(d, 22, (stage << 24) | (v & 0xFFFFFF));
}
static ULONG ObFaFail(OB_DEV *d, u32 code, u32 v)
{
    ObStat(d, 23, (code << 24) | (v & 0xFFFFFF));
    return SP_RETURN_NOT_FOUND;
}
#else
#define ObFa(d, stage, v) ((void)0)
#define ObFaFail(d, code, v) SP_RETURN_NOT_FOUND
#endif

#ifdef OBANS_NATIVE
/* Tune bits: 16 no Stats registry publication (work item off), 5 allow STOR_PERF_OPTIMIZE_FOR_COMPLETION_DURING_STARTIO, 6 allow STOR_PERF_DPC_REDIRECTION_CURRENT_CPU, 7 allow STOR_PERF_HETEROGENEOUS_CPU (a flag Storport does not offer is dropped; word 6 shows what it granted), 0 no DPC redirection, 1 no concurrent channels, 2 no StorPortInitializePerfOpts at all, 3 no CQ peek gate in the completion DPC,
 * 4 DPC rounds 1 (no further looks), 8..15 concurrent channels (0: one per processor). Missing value: 0. PASSIVE_LEVEL. */
static u32 ObReadParam(const WCHAR *vname, u32 dflt)
{
    UNICODE_STRING name, val;
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 8];
    ULONG got = 0;
    u32 v = dflt;
    RtlInitUnicodeString(&name, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\obansn\\Parameters");
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&h, KEY_READ, &oa))) {
        PKEY_VALUE_PARTIAL_INFORMATION kv = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        RtlInitUnicodeString(&val, vname);
        if (NT_SUCCESS(ZwQueryValueKey(h, &val, KeyValuePartialInformation, kv, sizeof(buf), &got)) && kv->Type == REG_DWORD && kv->DataLength == 4)
            v = *(ULONG *)kv->Data;
        ZwClose(h);
    }
    return v;
}

static u32 ObReadTune(void)
{
    return ObReadParam(L"Tune", 0);
}
#endif

static ULONG ObFindAdapter(PVOID ext, PVOID hw_ctx, PVOID bus, PCHAR arg, PPORT_CONFIGURATION_INFORMATION c, PBOOLEAN again)
{
    OB_DEV *d = ext;
    ACCESS_RANGE *range;
    STOR_PHYSICAL_ADDRESS pa;
    ULONG len = 0, tags;
    UNREFERENCED_PARAMETER(hw_ctx);
    UNREFERENCED_PARAMETER(bus);
    UNREFERENCED_PARAMETER(arg);
    UNREFERENCED_PARAMETER(again);

#ifdef OBANS_NATIVE
    ObEarly(26, 0xF1000000u | (c->NumberOfAccessRanges & 0xFF)); /* HwFindAdapter entered, with this many ranges */
    d->tune = ObReadTune();
    if (c->NumberOfAccessRanges < 4)
        return SP_RETURN_NOT_FOUND;
    for (u32 i = 0; i < 4; i++) {
        range = &(*c->AccessRanges)[i];
        if (!range->RangeInMemory || range->RangeLength < ObRegionBytes[i]) {
            ObEarly(27, 0xF2000000u | i);
            return SP_RETURN_NOT_FOUND;
        }
    }
    range = &(*c->AccessRanges)[0];
#else
    if (c->NumberOfAccessRanges < 1)
        return SP_RETURN_NOT_FOUND;
    range = &(*c->AccessRanges)[0];
    if (!range->RangeInMemory || range->RangeLength < VANS_SIZE)
        return SP_RETURN_NOT_FOUND;
#endif
    d->dump = c->DumpMode != 0;
    if (c->BusInterruptVector || c->BusInterruptLevel) /* the _CRS interrupt, as Storport translated it; the tick takes over at 1 ms if it never fires */
        StorPortDebugPrint(0, "obans: interrupt vector %lu level %lu mode %lu\n", c->BusInterruptVector, c->BusInterruptLevel, (ULONG)c->InterruptMode);
    else
        StorPortDebugPrint(0, "obans: no interrupt resource, the tick finds the completions\n");
#ifdef OBANS_NATIVE
    for (u32 i = 0; i < 4; i++) {
        d->rbase[i] = StorPortGetDeviceBase(d, c->AdapterInterfaceType, c->SystemIoBusNumber, (*c->AccessRanges)[i].RangeStart, ObRegionBytes[i], FALSE);
        if (!d->rbase[i]) {
            ObEarly(27, 0xF3000000u | i);
            return SP_RETURN_NOT_FOUND;
        }
    }
    d->base = d->rbase[ANSN_R_NVME];
    ObFa(d, 3, 0);
    for (u32 i = 0; i < sizeof(d->info) / 4; i++) /* the info page: EL2 answers each read; the copy is what the core is started with */
        ((u32 *)&d->info)[i] = ObNRd32(d, OB_R_INFO, 4 * i);
    ObFa(d, 4, d->info.magic);
    if (d->info.magic != ANSN_MAGIC || d->info.version != ANSN_VERSION) /* EL2 did not hand the controller over (S1 dead, release failed): no device */
        return ObFaFail(d, 0x14, d->info.version);
    /* the resources ACPI gave are the ones EL2 audited */
    if ((u64)(*c->AccessRanges)[ANSN_R_NVME].RangeStart.QuadPart != d->info.nvme_pa || (u64)(*c->AccessRanges)[ANSN_R_ASC].RangeStart.QuadPart != d->info.asc_pa ||
        (u64)(*c->AccessRanges)[ANSN_R_SART].RangeStart.QuadPart != d->info.sart_pa)
        return ObFaFail(d, 0x15, (u32)(*c->AccessRanges)[ANSN_R_NVME].RangeStart.QuadPart);
    /* The tag count is the driver's own business: the queues have 64 entries, hardware tags are slots 2..63, TCBs and PRP pages are the driver's memory. EL2 only
     * publishes the number (32 up to the image of 2026-11-18, ANSN_MAX_HW_TAGS since); Parameters\Tags (DWORD) picks any count in 2..ANSN_MAX_HW_TAGS (252), default ANSN_DEFAULT_TAGS (62); a larger value (253, the 1.0.0.13 maximum, crashed the ANS firmware) is a bad value: the default. */
    tags = ObReadParam(L"Tags", ANSN_DEFAULT_TAGS);
    if (tags < 2 || tags > ANSN_MAX_HW_TAGS) /* a bad registry value must not keep a boot-critical disk from starting */
        tags = ANSN_DEFAULT_TAGS;
    d->info.hw_tags = tags;
#else
    d->base = StorPortGetDeviceBase(d, c->AdapterInterfaceType, c->SystemIoBusNumber, range->RangeStart, VANS_SIZE, FALSE);
    if (!d->base)
        return SP_RETURN_NOT_FOUND;
    if (ObRd32(d, VANS_INFO + offsetof(struct vans_info, magic)) != VANS_INFO_MAGIC ||
        ObRd32(d, VANS_INFO + offsetof(struct vans_info, version)) != VANS_INFO_VERSION)
        return SP_RETURN_NOT_FOUND; /* obans_start repeats this and the rest of the info checks at HwInitialize */
    tags = ObRd32(d, VANS_INFO + offsetof(struct vans_info, tags));
    if (tags < 2 || tags > OBANS_VANS_MAX_TAGS)
        return SP_RETURN_NOT_FOUND;
#endif

    c->MaximumTransferLength = OB_MAX_XFER;
    c->NumberOfPhysicalBreaks = OB_MAX_SG - 1;
    c->ScatterGather = TRUE;
    c->Master = TRUE;
    c->NeedPhysicalAddresses = TRUE;
    c->TaggedQueuing = TRUE;
    c->MultipleRequestPerLu = TRUE;
    c->AutoRequestSense = TRUE;
    c->MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    /* Guest RAM starts at 1 TiB (EL2_S2_DRAM_BASE): no physical page lies below 4 GiB. With SCSI_DMA64_MINIPORT_SUPPORTED Storport confines the uncached
     * extension (and the SRB extensions) to the low 4 GiB, StorPortGetUncachedExtension then returns NULL and this routine returns SP_RETURN_NOT_FOUND
     * (storport.sys: StorPortGetUncachedExtension keeps its 32-bit limits unless Dma64BitAddresses is 2, 3 or 4). The controller takes 64-bit PRPs. */
    c->Dma64BitAddresses = SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED;
    c->NumberOfBuses = 1;
    c->MaximumNumberOfTargets = 1;
    c->MaximumNumberOfLogicalUnits = 1;
    c->SrbType = SRB_TYPE_STORAGE_REQUEST_BLOCK;
    c->AddressType = STOR_ADDRESS_TYPE_BTL8;
    c->SynchronizationModel = StorSynchronizeFullDuplex;
    c->InterruptSynchronizationMode = InterruptSynchronizeAll; /* the plan's name InterruptSupported does not exist in the WDK enum */
    c->MaxNumberOfIO = tags;
    c->MaxIOsPerLun = tags;
    c->InitialLunQueueDepth = tags;
    c->RequestedDumpBufferSize = OB_UNC_BYTES;

    ObFa(d, 5, 0);
    d->unc = StorPortGetUncachedExtension(d, c, OB_UNC_BYTES);
    if (!d->unc)
        return ObFaFail(d, 0x17, 0);
    pa = StorPortGetPhysicalAddress(d, NULL, d->unc, &len);
    if (len < OB_UNC_BYTES || (pa.QuadPart & (OB_PAGE - 1)))
        return ObFaFail(d, 0x18, len); /* one contiguous, page-aligned block: the core's buffers are cut from it */
    d->unc_pa = pa;
    memset(d->unc, 0, OB_UNC_BYTES);
#ifdef OBANS_NATIVE
    {
        struct obans_buf *slot[7] = {&d->mem.asq, &d->mem.acq, &d->mem.iosq, &d->mem.iocq, &d->mem.ident, &d->mem.atcb, &d->mem.iotcb};
        u32 skip = (u32)((OB_SLOT - ((u64)pa.QuadPart & (OB_SLOT - 1))) & (OB_SLOT - 1)); /* to the first 16 KiB boundary */
        PUCHAR va = d->unc + skip;
        u64 base = (u64)pa.QuadPart + skip;
        static const u32 units[7] = {1, 1, 1, 1, 1, 2, 2}; /* the TCB arrays are 256 * 128 bytes */
        u32 at = 0;
        for (u32 i = 0; i < 7; i++) {
            slot[i]->va = va + at * OB_SLOT;
            slot[i]->pa = base + at * OB_SLOT;
            slot[i]->len = units[i] * OB_SLOT;
            at += units[i];
        }
        for (u32 t = 0; t < ANSN_MAX_HW_TAGS; t++) {
            d->mem.prp[t].va = va + OB_PRP_OFF + t * OB_PAGE;
            d->mem.prp[t].pa = base + OB_PRP_OFF + t * OB_PAGE;
            d->mem.prp[t].len = OB_PAGE;
        }
        d->mem.rtkpool.va = va + OB_RTK_OFF;
        d->mem.rtkpool.pa = base + OB_RTK_OFF;
        d->mem.rtkpool.len = OB_RTK_BYTES;
        d->mem.bounce.va = va + OB_BOUNCE_OFF;
        d->mem.bounce.pa = base + OB_BOUNCE_OFF;
        d->mem.bounce.len = OB_MAX_XFER;
    }
#else
    {
        struct obans_buf *fixed[5] = {&d->mem.asq, &d->mem.acq, &d->mem.iosq, &d->mem.iocq, &d->mem.ident};
        for (u32 i = 0; i < 5; i++) {
            fixed[i]->va = d->unc + i * OB_PAGE;
            fixed[i]->pa = (u64)pa.QuadPart + i * OB_PAGE;
            fixed[i]->len = OB_PAGE;
        }
        for (u32 t = 0; t < OBANS_VANS_MAX_TAGS; t++) {
            d->mem.prp[t].va = d->unc + OB_PRP_OFF + t * OB_PAGE;
            d->mem.prp[t].pa = (u64)pa.QuadPart + OB_PRP_OFF + t * OB_PAGE;
            d->mem.prp[t].len = OB_PAGE;
        }
        d->mem.bounce.va = d->unc + OB_BOUNCE_OFF;
        d->mem.bounce.pa = (u64)pa.QuadPart + OB_BOUNCE_OFF;
        d->mem.bounce.len = OB_MAX_XFER;
    }
#endif
    ObFa(d, 6, 0);
    return SP_RETURN_FOUND;
}



#ifdef OBANS_NATIVE
/* True when the firmware published the native ANS SSDT (OemTableId "ANSN    "): ACPI keeps each table's key under HKLM\HARDWARE\ACPI\SSDT\<OEMID>\<TABLEID>. Only then does the info page exist and may
 * be stamped from DriverEntry; any other image answers an access to it with a guest fault. A key that is not there yet means no stamp, never a wrong one. */
static BOOLEAN ObNativeTablePresent(void)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    NTSTATUS st;
    RtlInitUnicodeString(&name, L"\\Registry\\Machine\\HARDWARE\\ACPI\\SSDT\\OPENBT\\ANSN____");
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwOpenKey(&h, KEY_READ, &oa);
    if (NT_SUCCESS(st))
        ZwClose(h);
    return NT_SUCCESS(st);
}
#endif
#ifdef OBANS_NATIVE
static PDRIVER_ADD_DEVICE ObOrigAddDevice;
static NTSTATUS ObInitStatus;
static NTSTATUS ObAddDevice(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    NTSTATUS st;
    ObEarly(25, 0xD0000001u); /* AddDevice is only called for a PDO of OBNV0002, which only the native firmware publishes */
    ObEarly(28, 0xA0000000u | (ObInitStatus & 0xFFFFFFu));
    ObEarly(29, 0xA1000000u);
    st = ObOrigAddDevice(drv, pdo);
    ObEarly(30, 0xA2000000u | (st & 0xFFFFFFu));
    return st;
}
#endif

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    HW_INITIALIZATION_DATA h;
#ifdef OBANS_NATIVE
    if (ObNativeTablePresent())
        ObEarly(31, 0xD0000001u); /* DriverEntry under the native firmware */
#endif
    RtlZeroMemory(&h, sizeof(h));
    h.HwInitializationDataSize = sizeof(h);
    /* Storport looks the HW_INITIALIZATION_DATA up by the PDO's bus type (IoGetDeviceProperty BusTypeGuid, GUID_BUS_TYPE_ACPI -> ACPIBus) and fails AddDevice
     * with STATUS_NO_SUCH_DEVICE (problem 31) when none matches; Internal marks a virtual miniport and matches no ACPI-enumerated device. In-box storufs says ACPIBus. */
    h.AdapterInterfaceType = ACPIBus;
    h.HwInitialize = ObInitialize;
    h.HwStartIo = ObStartIo;
    h.HwInterrupt = ObInterrupt;
#pragma warning(suppress : 4152) /* the field is a PVOID: PHW_FIND_ADAPTER for a physical miniport */
    h.HwFindAdapter = ObFindAdapter;
    h.HwResetBus = ObResetBus;
    h.HwAdapterControl = ObAdapterControl;
    h.HwBuildIo = ObBuildIo;
    h.DeviceExtensionSize = sizeof(OB_DEV);
    h.SrbExtensionSize = sizeof(OB_SRB);
#ifdef OBANS_NATIVE
    h.NumberOfAccessRanges = 4;
#else
    h.NumberOfAccessRanges = 1;
#endif
    h.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    h.NeedPhysicalAddresses = TRUE;
    h.TaggedQueuing = TRUE;
    h.AutoRequestSense = TRUE;
    h.MultipleRequestPerLu = TRUE;
    h.SrbTypeFlags = SRB_TYPE_FLAG_STORAGE_REQUEST_BLOCK;
#if OBANS_WRITE_BUILD
    DbgPrint("obans: %s\n", OBANS_PROFILE_TEXT);
#endif
#ifdef OBANS_NATIVE
    {
        NTSTATUS st = StorPortInitialize(drv, reg, &h, NULL);
        ObInitStatus = st; /* stamped by AddDevice: the info page does not exist on an image that serves none, DriverEntry must not touch it */
        if (NT_SUCCESS(st) && drv->DriverExtension->AddDevice) {
            ObOrigAddDevice = drv->DriverExtension->AddDevice;
            drv->DriverExtension->AddDevice = ObAddDevice; /* the call is stamped, Storport's own routine does the work */
        }
        return st;
    }
#else
    return StorPortInitialize(drv, reg, &h, NULL);
#endif
}
