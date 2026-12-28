/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obatc: one device per ATC port (ATC1 = port 2, ATC2 = port 3; SSDT ids in docs-src/drivers/acpi-ids.md). SKELETON: it keeps the
 * PHY open/close rules (core/obatc_state.c, host-tested) and publishes OBATC_IF. By default phy_open and phy_close change the
 * state only and no register is mapped. The _CRS carries the 5 usb-drd lines only.
 * Build switch OBATC_PHY_SEQ (default off): PrepareHardware reads "port-number", the PHY rows ("atc-phy-rows", core/obatc_rows.c),
 * the PHY tunables ("tunable_*", the device tree's 12-byte records) and the PHY CPU offsets from _DSD and maps every row, each access
 * bounded by its row; phy_open(CIO) runs the CIO power-up that passed on hardware under the monitor (tbmon `tb h3k`: tb_phy_cio_seq
 * probe OFF, then A1..A8, PHY left up), phy_up(flip) (OBATC_IF v3) the rest of it (tbmon `tb phyup`: tunables, crossbar, lane
 * overrides, MXWRAP idle, the PHY CPU start and RTKit boot of core/obatc_phycpu.c, UC_TNBL_DONE, reset release; HW PASS tb5-w9f-6)
 * and phy_close runs shutdown part B. phy_open(USB, flip) (OBATC_IF v5) runs the same power-up, the PHY in USB3 mode
 * (tb_phy_usb3_up_after_rst) and the pipehandler switch to the PHY (usb_ss_pipe; tbmon `tb ss`, HW PASS on port 3 with a USB-C dock). The PHY's PMGR gates
 * (USB_AON_V, COMMON, PHYMXWRAP) are PMGR registers that nobody writes (on at launch on this machine): ObaPlatPower(on) and the A6
 * hook ask the EL2 TB_PWR service (QUERY only, openboot/src/tbsvc/tbsvc_pwr.h, image switch TB_SVC_PWR=1) whether COMMON and
 * PHYMXWRAP read on, and fail otherwise; an image without the service stops phy_open(CIO) there (STATUS_NOT_IMPLEMENTED).
 * Not run on hardware under Windows. */
#include <ntddk.h>
#include <wdf.h>
#include <acpiioct.h>
#include <stdarg.h>

#include "obatc_if.h"
#include "obatc_state.h"
#ifdef OBATC_PHY_SEQ
#include "obatc_rows.h"
#include "obatc_phycpu.h"
#include "obatc_u3.h"
#include "obtb_dsd.h"
#include "tb_phy_cio_seq.h"
#include "usb_ss_pipe.h"
#include "../../obtb/kmdf/obtb_el2_km.h"
#include "oblog.h"
#include <ntstrsafe.h>

#define OBATC_DSD_CAP 0x8000u
/* the device tree's tunable property names, in tb_phy_cio_seq slot order (enum tb_phy_tun_slot) */
static const char *const ObaTunName[TB_TUN_COUNT] = {
    "tunable_ATC0AXI2AF", "tunable_ATC0AXI2AF_WR_DIS", "tunable_ATC0AXI2AF_LOCK_LOCK", "tunable_ATC_FABRIC", "tunable_ATC_COMMON_CFG",
    "tunable_ATC0AXI2AF_LIOA", "tunable_LN0_RX_CFG_TX_OF_RXCLK", "tunable_LN1_RX_CFG_TX_OF_RXCLK", "tunable_LN0_RX_EQ_DFLT",
    "tunable_LN1_RX_EQ_DFLT", "tunable_AUS40CMN_SHM", "tunable_AUSPLL_CORE", "tunable_CIO4PLL_CORE", "tunable_UC_REGS_CIO_DFLT",
    "tunable_LN0_RX_TOP_CIO_DFLT", "tunable_LN1_RX_TOP_CIO_DFLT", "tunable_LN0_RX_EQ_CIO_DFLT", "tunable_LN1_RX_EQ_CIO_DFLT",
};
#endif

typedef struct _OBATC_DEVICE {
    struct obatc_state st;
    WDFSPINLOCK lock;
    ULONG nirq;
    OBATC_IF itf;
#ifdef OBATC_PHY_SEQ
    WDFDEVICE wdf;
    WDFWAITLOCK seq_lock; /* one PHY sequence at a time; held across the bounded waits (PASSIVE_LEVEL) */
    struct tb_ops ops;
    struct tb_ops pipe_ops; /* ops that also reach the usb-drd rows (the pipehandler switch) */
    struct tb_phy_cio_cfg cfg;
    struct tb_phy_cio phy;
    volatile UCHAR *va[TB_PHY_NROWS];
    BOOLEAN rows_ok, phy_up, oob;
    PUCHAR tunbuf;      /* copies of the _DSD tunable buffers (cfg.tun points into it) */
    ULONG ntun;
    BOOLEAN cpu_ok;     /* PHY CPU mailbox and control offsets came from _DSD */
    uint64_t cpu_mb, cpu_ctl;
    struct obatc_phycpu pcs;
    /* usb-drd rows 0 (xHCI), 1 (config), 3 (pipehandler) of the node's "usb-drd-rows", for the USB3 tunnel PIPE mux (u3_mux) */
    volatile UCHAR *u3va[OBATC_U3_NROWS];
    uint64_t u3pa[OBATC_U3_NROWS];
    uint32_t u3len[OBATC_U3_NROWS];
    BOOLEAN u3_ok, u3_on;
    BOOLEAN ss_on;      /* phy_open(USB) put usb-drd on the PHY */
    uint32_t u3_saved_mux;
    KSPIN_LOCK log_lock;
    struct oblog log; /* mirror of every log line, written to the hardware key value ObLog (ObaLogFlush) */
#endif
} OBATC_DEVICE, *POBATC_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBATC_DEVICE, ObaGetDevice)

#ifdef OBATC_PHY_SEQ
/* The PHY CPU's firmware DATA window (atc-phy row 37, 64 KiB of SRAM) holds what iBoot left until the CPU first runs; the CPU does not
 * restart from the dirty window (second phy_up in one boot: no HELLO, UC_TNBL_DONE never sets; HW tb5-reen-1..16). The first start of
 * the boot snapshots it per port (2, 3) and every later start restores it. The SRAM keeps its content over the PMGR cycle. Freed at
 * driver unload. */
#define OBATC_PHY_DATA_ROW 37
#define OBATC_PHY_DATA_MAX 0x10000u
static PUCHAR g_phy_data[2];
static ULONG g_phy_data_len[2];
#endif

#define OBATC_NIRQ 5 /* usb-drd lines of one port (SSDT _CRS) */

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EvtObatcDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtObatcPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EvtObatcReleaseHardware;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtObatcIoctl;

static NTSTATUS ObaMap(int rc)
{
    return rc == OBATC_ST_OK ? STATUS_SUCCESS : rc == OBATC_ST_BUSY ? STATUS_DEVICE_BUSY : STATUS_INVALID_PARAMETER;
}


#ifdef OBATC_PHY_SEQ
/* every log line goes to DbgPrintEx and to the oblog mirror; ObaLogFlush writes the mirror as REG_MULTI_SZ "ObLog" under the device's
 * hardware key (diagnostics only, read with reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\OBAC0001\<n>\Device Parameters") */
static void ObaLogV(POBATC_DEVICE dev, const char *fmt, va_list ap)
{
    char line[OBLOG_LINE + 1]; /* one more than the ring keeps: a cut line reaches oblog_put too long and gets its '~' there */
    KIRQL irql;

    line[0] = 0;
    (void)RtlStringCbVPrintfA(line, sizeof line, fmt, ap);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "%s\n", line);
    KeAcquireSpinLock(&dev->log_lock, &irql);
    oblog_put(&dev->log, line);
    KeReleaseSpinLock(&dev->log_lock, irql);
}

static void ObaLogLine(POBATC_DEVICE dev, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    ObaLogV(dev, fmt, ap);
    va_end(ap);
}

static void ObaLogFlush(POBATC_DEVICE dev)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"ObLog");
    ULONG cap = 1u + 48u + OBLOG_LINES * OBLOG_LINE, n;
    PUSHORT buf;
    WDFKEY key;
    KIRQL irql;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, cap * sizeof(USHORT), 'ctaO');
    if (!buf)
        return;
    KeAcquireSpinLock(&dev->log_lock, &irql);
    n = oblog_multisz(&dev->log, buf, cap);
    KeReleaseSpinLock(&dev->log_lock, irql);
    if (n && NT_SUCCESS(WdfDeviceOpenRegistryKey(dev->wdf, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        (void)WdfRegistryAssignValue(key, &name, REG_MULTI_SZ, n * sizeof(USHORT), buf);
        WdfRegistryClose(key);
    }
    ExFreePoolWithTag(buf, 'ctaO');
}

#define OLOG(fmt, ...) ObaLogLine(dev, "obatc: " fmt, __VA_ARGS__) /* every caller has its device in `dev` */

static volatile UCHAR *ObaVaN(POBATC_DEVICE dev, uint64_t addr, ULONG n)
{
    for (ULONG r = 0; r < TB_PHY_NROWS; r++) {
        if (dev->va[r] && addr >= dev->cfg.row_pa[r] && addr - dev->cfg.row_pa[r] + n <= dev->cfg.row_len[r] && !(addr & (n - 1)))
            return dev->va[r] + (addr - dev->cfg.row_pa[r]);
    }
    dev->oob = TRUE;
    return NULL;
}

static volatile ULONG *ObaVa(POBATC_DEVICE dev, uint64_t addr)
{
    return (volatile ULONG *)ObaVaN(dev, addr, sizeof(ULONG));
}

/* 64-bit accesses: the PHY CPU mailbox data words (the monitor that passed accesses them 64 bits wide) */
static ULONG64 ObaRead64(POBATC_DEVICE dev, uint64_t addr)
{
    volatile ULONG64 *r = (volatile ULONG64 *)ObaVaN(dev, addr, sizeof(ULONG64));
    return r ? READ_REGISTER_ULONG64((PULONG64)r) : 0;
}

static void ObaWrite64(POBATC_DEVICE dev, uint64_t addr, ULONG64 val)
{
    volatile ULONG64 *r = (volatile ULONG64 *)ObaVaN(dev, addr, sizeof(ULONG64));
    if (r)
        WRITE_REGISTER_ULONG64((PULONG64)r, val);
}

static uint32_t ObaRead32(void *ctx, uint64_t addr)
{
    volatile ULONG *r = ObaVa(ctx, addr);
    return r ? READ_REGISTER_ULONG((PULONG)r) : 0;
}

static void ObaWrite32(void *ctx, uint64_t addr, uint32_t val)
{
    volatile ULONG *r = ObaVa(ctx, addr);
    if (r)
        WRITE_REGISTER_ULONG((PULONG)r, val);
}

static void ObaDelayUs(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    if (us <= 50) {
        KeStallExecutionProcessor(us);
    } else {
        LARGE_INTEGER t;
        t.QuadPart = -(LONGLONG)us * 10;
        KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
}

/* bounded, measured on the interrupt-time clock (a sleep lasts at least one timer tick) */
static int ObaPoll32(void *ctx, uint64_t addr, uint32_t mask, uint32_t want, uint32_t timeout_us)
{
    ULONGLONG end = KeQueryInterruptTime() + (ULONGLONG)timeout_us * 10;

    for (;;) {
        if ((ObaRead32(ctx, addr) & mask) == want)
            return TB_OK;
        if (KeQueryInterruptTime() >= end)
            return (ObaRead32(ctx, addr) & mask) == want ? TB_OK : TB_ERR_TIMEOUT;
        ObaDelayUs(ctx, 100);
    }
}

static void *ObaAlloc(void *ctx, size_t size)
{
    UNREFERENCED_PARAMETER(ctx);
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size, 'ctaO');
}

static void ObaFree(void *ctx, void *p)
{
    UNREFERENCED_PARAMETER(ctx);
    if (p)
        ExFreePoolWithTag(p, 'ctaO');
}

static void ObaLog(void *ctx, int level, const char *fmt, ...)
{
    va_list ap;

    UNREFERENCED_PARAMETER(level);
    va_start(ap, fmt);
    ObaLogV((POBATC_DEVICE)ctx, fmt, ap); /* tbcore lines (tb_phy_cio) into the mirror too */
    va_end(ap);
}

/* PMGR gates of the PHY (USB_AON_V, COMMON, PHYMXWRAP): nobody writes them; EL2 reports. QUERY: STATUS_SUCCESS when COMMON and
 * PHYMXWRAP read ACTUAL f (state bit PHY_ON), STATUS_DEVICE_POWER_FAILURE when not, the mapped status when the call fails. */
static NTSTATUS ObaPhyQuery(POBATC_DEVICE dev, const char *who)
{
    struct obtb_el2 e;
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o;

    ObtbEl2Init(&e, dev->itf.port);
    o = obtb_el2_query(&e, 0, &r);
    OLOG("%s pmgr query %s st=%lld state=0x%llx ps=0x%016llx phy_on=%d", who, obtb_el2_out_name(o), r.st, r.x1, r.x3,
         (r.x1 & OBTB_EL2_ST_PHY_ON) ? 1 : 0);
    if (o != OBTB_EL2_OK)
        return ObtbEl2Status(o);
    return (r.x1 & OBTB_EL2_ST_PHY_ON) ? STATUS_SUCCESS : STATUS_DEVICE_POWER_FAILURE;
}

static NTSTATUS ObaPlatPower(POBATC_DEVICE dev, BOOLEAN on)
{
    return on ? ObaPhyQuery(dev, "step=pmgr on:") : STATUS_SUCCESS; /* off: nothing (the gates stay as they were at launch) */
}

/* A6: PHYMXWRAP must read on: the same QUERY. Off: nothing to do. */
static int ObaHookMxwrap(void *ctx, int on)
{
    return on && !NT_SUCCESS(ObaPhyQuery((POBATC_DEVICE)ctx, "A6 mxwrap:")) ? TB_ERR_INVAL : TB_OK;
}

static void ObaHookStep(void *ctx, const char *id)
{
    POBATC_DEVICE dev = (POBATC_DEVICE)ctx;

    OLOG("phy step %s", id);
}

static NTSTATUS ObaPhyCioUp(POBATC_DEVICE dev)
{
    NTSTATUS st;
    int r;

    if (!dev->rows_ok)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    dev->oob = FALSE;
    if (tb_phy_cio_init(&dev->phy, &dev->cfg) != TB_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (tb_phy_cio_probe(&dev->phy) != TB_PHY_OFF) { /* the only state this step may start from */
        OLOG("phy_open: R39 +0=0x%08x +4=0x%08x not off", ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_CFG]), ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_CFG] + 4));
        return STATUS_DEVICE_BUSY;
    }
    st = ObaPlatPower(dev, TRUE);
    if (!NT_SUCCESS(st))
        return st;
    r = tb_phy_cio_powerup_rst(&dev->phy);
    if (r != TB_OK || dev->oob) {
        OLOG("phy_open: powerup_rst r=%d step=%s oob=%d: shutdown part B", r, dev->phy.fail_step ? dev->phy.fail_step : "-", (int)dev->oob);
        (void)tb_phy_cio_down_partb(&dev->phy);
        (void)ObaPlatPower(dev, FALSE);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    dev->phy_up = TRUE;
    OLOG("phy_open: PHY power-up done, R2+0x260=0x%08x (UC_TNBL_DONE bit 10)", ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_TOP] + 0x260));
    return STATUS_SUCCESS;
}

static void ObaPhyCpuStop(POBATC_DEVICE dev);

static void ObaPhyCioDown(POBATC_DEVICE dev)
{
    int r;

    ObaPhyCpuStop(dev); /* the PHY CPU first (macOS: power-down message, CPU off, then part B), also after a failed phy_up */
    if (!dev->phy_up)
        return;
    r = tb_phy_cio_down_partb(&dev->phy);
    (void)ObaPlatPower(dev, FALSE);
    dev->phy_up = FALSE;
    OLOG("phy_close: part B r=%d probe=%d", r, (int)tb_phy_cio_probe(&dev->phy));
}

/* ---- D4: the PHY CPU start and its RTKit cold boot (core/obatc_phycpu.c; mailbox and control inside row 38) ---- */
static int ObaMbEmpty(POBATC_DEVICE dev) { return !!(ObaRead32(dev, dev->cpu_mb + 0x114) & (1u << 17)); }

/* next outbox message within us (spin on the outbox flag at PASSIVE_LEVEL, interrupt-time bound): 1 = got one */
static int ObaMbRecv(POBATC_DEVICE dev, uint32_t us, uint64_t *m0, uint64_t *m1)
{
    ULONGLONG end = KeQueryInterruptTime() + (ULONGLONG)us * 10;

    while (!dev->oob && ObaMbEmpty(dev)) {
        if (KeQueryInterruptTime() >= end)
            return 0;
        KeStallExecutionProcessor(10);
    }
    if (dev->oob)
        return 0;
    *m0 = ObaRead64(dev, dev->cpu_mb + 0x830);
    *m1 = ObaRead64(dev, dev->cpu_mb + 0x838); /* pops */
    return 1;
}

/* one message out of the outbox that `ok` accepts, within us in total: 1 = got it. Other messages in between are logged and dropped. */
static int ObaMbWaitFor(POBATC_DEVICE dev, uint32_t us, int (*ok)(uint64_t, uint64_t))
{
    ULONGLONG end = KeQueryInterruptTime() + (ULONGLONG)us * 10;
    uint64_t m0, m1;

    while (!dev->oob && KeQueryInterruptTime() < end) {
        if (!ObaMbRecv(dev, 1000, &m0, &m1))
            continue;
        if (ok(m0, m1))
            return 1;
        OLOG("phycpu stop: other rx %016llx %016llx", m0, m1);
    }
    return 0;
}

/* CIO80 power-down message, IOP power QUIESCED, run word back to its never-started value. Does nothing unless the run bit is set. */
static void ObaPhyCpuStop(POBATC_DEVICE dev)
{
    struct obatc_phycpu_tx tx[2];
    uint64_t m0, m1;
    unsigned k;
    int pd, q;

    if (!dev->rows_ok || !dev->cpu_ok || !(ObaRead32(dev, dev->cpu_ctl + 0x28) & 0x10u))
        return;
    for (k = 0; k < OBATC_PHYCPU_STALE && ObaMbRecv(dev, 0, &m0, &m1); k++)
        OLOG("phycpu stop: stale%u %016llx %016llx", k, m0, m1);
    obatc_phycpu_pd_msgs(tx);
    ObaWrite64(dev, dev->cpu_mb + 0x800, tx[0].m0);
    ObaWrite64(dev, dev->cpu_mb + 0x808, tx[0].m1);
    ObaWrite64(dev, dev->cpu_mb + 0x800, tx[1].m0);
    ObaWrite64(dev, dev->cpu_mb + 0x808, tx[1].m1);
    pd = ObaMbWaitFor(dev, 500000, obatc_phycpu_pd_ack);
    obatc_phycpu_quiesce_msg(tx);
    ObaWrite64(dev, dev->cpu_mb + 0x800, tx[0].m0);
    ObaWrite64(dev, dev->cpu_mb + 0x808, tx[0].m1);
    q = ObaMbWaitFor(dev, 500000, obatc_phycpu_quiesce_ack);
    ObaWrite32(dev, dev->cpu_ctl + 0x28, OBATC_PHYCPU_RUN_STOPPED);
    OLOG("phycpu stop: pd_ack=%d quiesce_ack=%d ctl+28=0x%08x +44=0x%08x", pd, q, ObaRead32(dev, dev->cpu_ctl + 0x28), ObaRead32(dev, dev->cpu_ctl + 0x44));
}

/* snapshot (first start of the boot) or restore (every later one) of the firmware DATA window; FALSE = the CPU is dirty and there is nothing to restore */
static BOOLEAN ObaPhyDataPrepare(POBATC_DEVICE dev)
{
    ULONG ix = dev->itf.port - 2, len = dev->cfg.row_len[OBATC_PHY_DATA_ROW], o;
    volatile UCHAR *va = dev->va[OBATC_PHY_DATA_ROW];

    if (ix > 1 || !va || !len)
        return FALSE;
    if (len > OBATC_PHY_DATA_MAX)
        len = OBATC_PHY_DATA_MAX;
    if (g_phy_data[ix]) {
        for (o = 0; o < g_phy_data_len[ix]; o += 8)
            ObaWrite64(dev, dev->cfg.row_pa[OBATC_PHY_DATA_ROW] + o, ((uint64_t *)g_phy_data[ix])[o / 8]);
        OLOG("phyup cpu: firmware DATA restored (%lu bytes)", g_phy_data_len[ix]);
        return TRUE;
    }
    if (ObaRead32(dev, dev->cpu_ctl + 0x28) & 0x10u) {
        OLOG("phyup cpu: run word set and no DATA snapshot (the CPU ran before this driver loaded): a restart needs a reboot");
        return FALSE;
    }
    g_phy_data[ix] = ExAllocatePool2(POOL_FLAG_NON_PAGED, len, 'ctaO');
    if (!g_phy_data[ix])
        return TRUE; /* first start still goes ahead; a later one will refuse */
    for (o = 0; o < len; o += 8)
        ((uint64_t *)g_phy_data[ix])[o / 8] = ObaRead64(dev, dev->cfg.row_pa[OBATC_PHY_DATA_ROW] + o);
    g_phy_data_len[ix] = len;
    OLOG("phyup cpu: firmware DATA snapshot (%lu bytes)", len);
    return TRUE;
}

static int ObaHookPhyCpu(void *ctx)
{
    POBATC_DEVICE dev = (POBATC_DEVICE)ctx;
    struct obatc_phycpu *s = &dev->pcs;
    struct obatc_phycpu_tx tx[2];
    ULONGLONG end;
    uint64_t m0, m1;
    unsigned k, n, i;

    if (!dev->cpu_ok)
        return TB_ERR_INVAL;
    OLOG("phyup cpu before: ctl+28=0x%08x +44=0x%08x mb+110=0x%08x +114=0x%08x", ObaRead32(dev, dev->cpu_ctl + 0x28), ObaRead32(dev, dev->cpu_ctl + 0x44),
         ObaRead32(dev, dev->cpu_mb + 0x110), ObaRead32(dev, dev->cpu_mb + 0x114));
    if (!ObaPhyDataPrepare(dev))
        return TB_ERR_INVAL;
    for (k = 0; k < OBATC_PHYCPU_STALE && ObaMbRecv(dev, 0, &m0, &m1); k++)
        OLOG("phyup stale%u: %016llx %016llx", k, m0, m1);
    ObaWrite32(dev, dev->cpu_mb + 0x114, ObaRead32(dev, dev->cpu_mb + 0x114) | 1u);
    ObaWrite32(dev, dev->cpu_ctl + 0x28, 0x10);
    if (dev->oob)
        return TB_ERR_INVAL;
    obatc_phycpu_start(s);
    end = KeQueryInterruptTime() + (ULONGLONG)OBATC_PHYCPU_TOTAL_US * 10;
    while (obatc_phycpu_more(s) && KeQueryInterruptTime() < end) {
        if (!ObaMbRecv(dev, obatc_phycpu_wait_us(s), &m0, &m1)) {
            if (dev->oob)
                break;
            n = obatc_phycpu_timeout(s, tx);
            if (!n) {
                OLOG("phyup rtkit: nothing more (k=%u)", s->k);
                break;
            }
        } else {
            OLOG("phyup rx: %016llx %016llx ep=%u type=0x%x", m0, m1, (unsigned)(m1 & 0xff), (unsigned)((m0 >> 52) & 0xff));
            n = obatc_phycpu_rx(s, m0, m1, tx);
        }
        for (i = 0; i < n; i++) {
            ObaWrite64(dev, dev->cpu_mb + 0x800, tx[i].m0);
            ObaWrite64(dev, dev->cpu_mb + 0x808, tx[i].m1);
            OLOG("phyup tx: %016llx %016llx", tx[i].m0, tx[i].m1);
        }
    }
    OLOG("phyup cpu after: eps=0x%x on=%d b=%d ctl+28=0x%08x +44=0x%08x mb+114=0x%08x", s->eps, s->sent_on, s->got_b, ObaRead32(dev, dev->cpu_ctl + 0x28),
         ObaRead32(dev, dev->cpu_ctl + 0x44), ObaRead32(dev, dev->cpu_mb + 0x114));
    return dev->oob ? TB_ERR_INVAL : TB_OK; /* as the monitor: UC_TNBL_DONE (D6) is the gate that follows */
}

/* phy_up(flip): B1..D7 after phy_open(CIO) (tbmon `tb phyup`). The PHY stays as it is on failure; phy_close runs part B. */
static NTSTATUS ObaPhyUp(PVOID ctx, ULONG flip)
{
    POBATC_DEVICE dev = (POBATC_DEVICE)ctx;
    uint32_t top[3], r39;
    NTSTATUS st = STATUS_SUCCESS;
    int r;

    WdfWaitLockAcquire(dev->seq_lock, NULL);
    if (!dev->phy_up || dev->st.mode != OBATC_MODE_CIO) {
        OLOG("PHYUP FAIL step=state phy_up=%d mode=%d", (int)dev->phy_up, (int)dev->st.mode);
        st = STATUS_INVALID_DEVICE_STATE;
    } else if (!dev->cpu_ok || !dev->ntun) {
        OLOG("PHYUP FAIL step=dsd tunables=%lu cpu=%d", dev->ntun, (int)dev->cpu_ok);
        st = STATUS_DEVICE_CONFIGURATION_ERROR;
    } else {
        r39 = ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_CFG]);
        OLOG("phyup: port=%lu tunables=%lu flip=%lu mb=0x%llx ctl=0x%llx R39 +0=0x%x +4=0x%x", dev->itf.port, dev->ntun, flip, dev->cpu_mb, dev->cpu_ctl,
             r39, ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_CFG] + 4));
        dev->oob = FALSE;
        r = tb_phy_cio_up_after_rst(&dev->phy, flip ? 1 : 0);
        top[0] = ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_TOP] + 0x6c);
        top[1] = ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_TOP] + 0x78);
        top[2] = ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_TOP] + 0x260);
        r39 = ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_CFG]);
        if (r || dev->oob) {
            OLOG("PHYUP FAIL step=%s r=%d oob=%d r2+6c=0x%08x +78=0x%08x +260=0x%08x r39=0x%x", dev->phy.fail_step ? dev->phy.fail_step : "-", r,
                 (int)dev->oob, top[0], top[1], top[2], r39);
            st = STATUS_DEVICE_HARDWARE_ERROR;
        } else {
            OLOG("TBV PHYUP PASS tnbl=%u r2+6c=0x%08x +78=0x%08x +260=0x%08x r39=0x%x flip=%lu eps=0x%x", (top[2] >> 10) & 1, top[0], top[1], top[2],
                 r39 & 0x1f, flip, dev->pcs.eps);
        }
    }
    WdfWaitLockRelease(dev->seq_lock);
    ObaLogFlush(dev);
    return st;
}

/* ---- USB3 tunnel PIPE mux (OBATC_IF v4), the logic is core/obatc_u3.c ---- */
static volatile ULONG *ObaU3Va(POBATC_DEVICE dev, unsigned row, uint32_t off)
{
    if (row >= OBATC_U3_NROWS || !dev->u3va[row] || (off & 3) || (ULONG64)off + 4 > dev->u3len[row]) {
        dev->oob = TRUE;
        return NULL;
    }
    return (volatile ULONG *)(dev->u3va[row] + off);
}

static uint32_t ObaU3Rd(void *ctx, unsigned row, uint32_t off)
{
    volatile ULONG *r = ObaU3Va((POBATC_DEVICE)ctx, row, off);
    return r ? READ_REGISTER_ULONG((PULONG)r) : 0;
}

static void ObaU3Wr(void *ctx, unsigned row, uint32_t off, uint32_t v)
{
    /* PORTSC and the rest of the xHCI row are never written; the config row only through the core's reads */
    if (row == OBATC_U3_ROW_XHCI || row == OBATC_U3_ROW_CFG) {
        ((POBATC_DEVICE)ctx)->oob = TRUE;
        return;
    }
    volatile ULONG *r = ObaU3Va((POBATC_DEVICE)ctx, row, off);
    if (r)
        WRITE_REGISTER_ULONG((PULONG)r, v);
}

static uint64_t ObaU3Now(void *ctx) { UNREFERENCED_PARAMETER(ctx); return KeQueryInterruptTime() / 10; }
static void ObaU3Pause(void *ctx, uint32_t us) { ObaDelayUs(ctx, us); }

static NTSTATUS ObaU3Mux(PVOID ctx, ULONG tunnel)
{
    POBATC_DEVICE dev = (POBATC_DEVICE)ctx;
    struct obatc_u3_io io = {dev, ObaU3Rd, ObaU3Wr, ObaU3Now, ObaU3Pause};
    struct obatc_u3_res r;
    uint32_t ps = 0;
    NTSTATUS st = STATUS_SUCCESS;
    int rc, ccs = 0;

    WdfWaitLockAcquire(dev->seq_lock, NULL);
    dev->oob = FALSE;
    if (!dev->u3_ok) {
        OLOG("U3MUX FAIL stage=rows ok=%d", (int)dev->u3_ok);
        st = STATUS_DEVICE_CONFIGURATION_ERROR;
    } else if (tunnel) {
        if (dev->u3_on) {
            OLOG("U3MUX already on mux=0x%08x", ObaU3Rd(dev, OBATC_U3_ROW_PIPE, OBATC_U3_PH_MUX));
        } else {
            dev->u3_saved_mux = ObaU3Rd(dev, OBATC_U3_ROW_PIPE, OBATC_U3_PH_MUX);
            OLOG("u3mux: port=%lu before ovr=%08x val=%08x mux=%08x lock=%08x ack=%08x aon=%08x ns=%08x cfg28=%08x portsc2=%08x", dev->itf.port,
                 ObaU3Rd(dev, OBATC_U3_ROW_PIPE, OBATC_U3_PH_OVR), ObaU3Rd(dev, OBATC_U3_ROW_PIPE, OBATC_U3_PH_VAL), dev->u3_saved_mux,
                 ObaU3Rd(dev, OBATC_U3_ROW_PIPE, OBATC_U3_PH_LOCK), ObaU3Rd(dev, OBATC_U3_ROW_PIPE, OBATC_U3_PH_ACK),
                 ObaU3Rd(dev, OBATC_U3_ROW_PIPE, OBATC_U3_PH_AON), ObaU3Rd(dev, OBATC_U3_ROW_PIPE, OBATC_U3_PH_NS),
                 ObaU3Rd(dev, OBATC_U3_ROW_CFG, OBATC_U3_CFG_STATUS),
                 ObaU3Rd(dev, OBATC_U3_ROW_XHCI, (ObaU3Rd(dev, OBATC_U3_ROW_XHCI, 0) & 0xffu) + OBATC_U3_PORTSC_OFF));
            rc = obatc_u3_mux(&io, OBATC_U3_MUX_TUNNEL, 1, &r);
            dev->u3_on = TRUE;
            ccs = obatc_u3_wait_ccs(&io, OBATC_U3_CCS_US, &ps);
            OLOG("u3mux: rc=%d mux %08x>%08x ack=%08x ns=%08x cfg28=%08x ready=%u locked=%u portsc2=%08x ccs=%d pls=%u speed=%u oob=%d", rc, r.mux_before,
                 r.mux_after, r.ack, r.ns, r.cfg28, r.ready, r.locked, ps, ccs, (ps >> 5) & 0xf, (ps >> 10) & 0xf, (int)dev->oob);
            if (rc == -1 || dev->oob) {
                st = STATUS_IO_TIMEOUT;
            } else if (!ccs) {
                st = STATUS_NO_SUCH_DEVICE;
            }
            OLOG("TBV U3MUX %s mux=%08x ready=%u ccs=%d", NT_SUCCESS(st) ? "PASS" : "FAIL", r.mux_after, r.ready, ccs);
        }
    } else if (dev->u3_on) {
        rc = obatc_u3_mux(&io, dev->u3_saved_mux & 0x73u, 0, &r);
        dev->u3_on = FALSE;
        OLOG("u3mux back: rc=%d mux %08x>%08x (saved %08x) oob=%d", rc, r.mux_before, r.mux_after, dev->u3_saved_mux, (int)dev->oob);
    }
    WdfWaitLockRelease(dev->seq_lock);
    ObaLogFlush(dev);
    return st;
}

/* ---- the direct USB3 lanes (phy_open(USB), OBATC_IF v5) ---- */
static int ObaU3Row(POBATC_DEVICE dev, uint64_t addr, unsigned *row, uint32_t *off)
{
    for (unsigned r = 0; r < OBATC_U3_NROWS; r++) {
        if (dev->u3va[r] && addr >= dev->u3pa[r] && addr - dev->u3pa[r] < dev->u3len[r]) {
            *row = r;
            *off = (uint32_t)(addr - dev->u3pa[r]);
            return 1;
        }
    }
    return 0;
}

static uint32_t ObaPipeRead32(void *ctx, uint64_t addr)
{
    unsigned row;
    uint32_t off;

    return ObaU3Row((POBATC_DEVICE)ctx, addr, &row, &off) ? ObaU3Rd(ctx, row, off) : ObaRead32(ctx, addr);
}

static void ObaPipeWrite32(void *ctx, uint64_t addr, uint32_t val)
{
    unsigned row;
    uint32_t off;

    if (ObaU3Row((POBATC_DEVICE)ctx, addr, &row, &off))
        ObaU3Wr(ctx, row, off, val); /* refuses the xHCI and config rows */
    else
        ObaWrite32(ctx, addr, val);
}

static int ObaPipePoll32(void *ctx, uint64_t addr, uint32_t mask, uint32_t want, uint32_t timeout_us)
{
    ULONGLONG end = KeQueryInterruptTime() + (ULONGLONG)timeout_us * 10;

    for (;;) {
        if ((ObaPipeRead32(ctx, addr) & mask) == want)
            return TB_OK;
        if (KeQueryInterruptTime() >= end)
            return (ObaPipeRead32(ctx, addr) & mask) == want ? TB_OK : TB_ERR_TIMEOUT;
        ObaDelayUs(ctx, 50);
    }
}

static void ObaPipe(POBATC_DEVICE dev, struct usb_ss_pipe *p)
{
    p->ops = &dev->pipe_ops;
    p->ph = dev->u3pa[OBATC_U3_ROW_PIPE];
    p->cfg = dev->u3pa[OBATC_U3_ROW_CFG];
    p->bist = dev->cfg.row_pa[TB_PHY_ROW_BIST];
}

static uint32_t ObaPortsc2(POBATC_DEVICE dev)
{
    return ObaU3Rd(dev, OBATC_U3_ROW_XHCI, (ObaU3Rd(dev, OBATC_U3_ROW_XHCI, 0) & 0xffu) + OBATC_U3_PORTSC_OFF);
}

/* the port back on the dummy PIPE, before the PHY goes (seq_lock held) */
static void ObaUsb3PipeOff(POBATC_DEVICE dev)
{
    struct usb_ss_pipe p;
    struct usb_ss_pipe_res r = {0};
    int rc;

    if (!dev->ss_on)
        return;
    dev->ss_on = FALSE;
    if (!dev->u3_ok)
        return;
    dev->oob = FALSE;
    ObaPipe(dev, &p);
    rc = usb_ss_pipe_to_dummy(&p, &r);
    OLOG("usb3 pipe off: rc=%d mux=%08x ns=%08x lock_to=%u unlock_to=%u oob=%d", rc, r.mux, r.ns, r.lock_to, r.unlock_to, (int)dev->oob);
}

/* seq_lock held, state OFF; a failure undoes what was done */
static NTSTATUS ObaUsb3Up(POBATC_DEVICE dev, ULONG flip)
{
    struct obatc_u3_io io = {dev, ObaU3Rd, ObaU3Wr, ObaU3Now, ObaU3Pause};
    struct usb_ss_pipe p;
    struct usb_ss_pipe_res r = {0};
    uint32_t ps = 0;
    NTSTATUS st;
    int rc, ccs;

    if (!dev->u3_ok || !dev->cpu_ok || !dev->ntun || dev->u3_on) {
        OLOG("USB3 FAIL step=dsd rows=%d cpu=%d tunables=%lu tunnel=%d", (int)dev->u3_ok, (int)dev->cpu_ok, dev->ntun, (int)dev->u3_on);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    st = ObaPhyCioUp(dev); /* the power-up is the same for both modes */
    if (!NT_SUCCESS(st))
        return st;
    OLOG("usb3: port=%lu flip=%lu tunables=%lu portsc2=%08x", dev->itf.port, flip, dev->ntun, ObaPortsc2(dev));
    rc = tb_phy_usb3_up_after_rst(&dev->phy, flip ? 1 : 0);
    if (rc != TB_OK || dev->oob) {
        OLOG("USB3 FAIL step=%s r=%d oob=%d r2+260=0x%08x", dev->phy.fail_step ? dev->phy.fail_step : "-", rc, (int)dev->oob,
             ObaRead32(dev, dev->cfg.row_pa[TB_PHY_ROW_TOP] + 0x260));
        ObaPhyCioDown(dev);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    ObaPipe(dev, &p);
    rc = usb_ss_pipe_to_usb3(&p, &r);
    dev->ss_on = rc != TB_ERR_INVAL; /* INVAL: the controller is in reset, nothing was written */
    OLOG("usb3 pipe: rc=%d mux=%08x ns=%08x cfg28=%08x ready=%u lock_to=%u ns_to=%u unlock_to=%u bist_to=%u oob=%d", rc, r.mux, r.ns, r.cfg28, r.ready,
         r.lock_to, r.ns_to, r.unlock_to, r.bist_to, (int)dev->oob);
    if (rc != TB_OK || dev->oob || r.lock_to) {
        ObaUsb3PipeOff(dev);
        ObaPhyCioDown(dev);
        OLOG("USB3 FAIL step=pipe r=%d", rc);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    ccs = obatc_u3_wait_ccs(&io, OBATC_U3_CCS_US, &ps); /* a report only: a device may train later, usbxhci owns the port */
    OLOG("TBV USB3 %s port=%lu flip=%lu portsc2=%08x ccs=%d pls=%u speed=%u", ccs ? "PASS" : "UP-NO-LINK", dev->itf.port, flip, ps, ccs, (ps >> 5) & 0xf,
         (ps >> 10) & 0xf);
    return STATUS_SUCCESS;
}

/* the PHY tunables: each present, non-empty "tunable_*" buffer (12-byte records) copied into one pool block */
static void ObaTunables(POBATC_DEVICE dev, const PUCHAR dsd, ULONG got)
{
    const uint8_t *b[TB_TUN_COUNT];
    uint32_t len[TB_TUN_COUNT], total = 0, at = 0;
    ULONG i;

    for (i = 0; i < TB_TUN_COUNT; i++) {
        if (obtb_dsd_buf(dsd, got, ObaTunName[i], &b[i], &len[i]) || len[i] < 12 || len[i] % 12) {
            b[i] = NULL;
            len[i] = 0;
        }
        total += len[i];
    }
    if (!total)
        return;
    dev->tunbuf = ExAllocatePool2(POOL_FLAG_NON_PAGED, total, 'ctaO');
    if (!dev->tunbuf)
        return;
    for (i = 0; i < TB_TUN_COUNT; i++) {
        if (!b[i])
            continue;
        RtlCopyMemory(dev->tunbuf + at, b[i], len[i]);
        dev->cfg.tun[i].rec = (const uint32_t *)(dev->tunbuf + at);
        dev->cfg.tun[i].n = len[i] / 12;
        at += len[i];
        dev->ntun++;
    }
    OLOG("_DSD tunables=%lu bytes=%lu", dev->ntun, total);
}

static void ObaPhyPrepare(POBATC_DEVICE dev)
{
    PUCHAR dsd = ExAllocatePool2(POOL_FLAG_NON_PAGED, OBATC_DSD_CAP, 'ctaO');
    ACPI_EVAL_INPUT_BUFFER_V2 in2;
    WDF_MEMORY_DESCRIPTOR di, dout;
    ULONG_PTR got = 0;
    const uint8_t *rows;
    uint32_t rlen;
    uint64_t v = 0, count = 0;
    uint32_t len[TB_PHY_NROWS];
    NTSTATUS st;
    int r;

    RtlZeroMemory(&dev->cfg, sizeof dev->cfg);
    if (!dsd)
        return;
    RtlZeroMemory(&in2, sizeof in2);
    in2.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE_V2;
    RtlCopyMemory(in2.MethodName, "_DSD", 4);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&di, &in2, sizeof in2);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&dout, dsd, OBATC_DSD_CAP);
    st = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(dev->wdf), NULL, IOCTL_ACPI_EVAL_METHOD_V2, &di, &dout, NULL, &got);
    if (NT_SUCCESS(st) && obtb_dsd_int(dsd, (uint32_t)got, "port-number", &v) == 0)
        dev->itf.port = (ULONG)v;
    if (NT_SUCCESS(st) && obtb_dsd_int(dsd, (uint32_t)got, "atc-phy-row-count", &count) == 0 &&
        obtb_dsd_buf(dsd, (uint32_t)got, "atc-phy-rows", &rows, &rlen) == 0) {
        r = obatc_rows_parse(rows, rlen, count, dev->cfg.row_pa, len, TB_PHY_NROWS);
        if (r == 0) {
            for (ULONG i = 0; i < TB_PHY_NROWS; i++)
                dev->cfg.row_len[i] = len[i];
            dev->rows_ok = TRUE;
        }
        OLOG("_DSD atc-phy-rows count=%llu parse=%d", count, r);
    }
    if (NT_SUCCESS(st) && dev->rows_ok) {
        uint64_t mbo = 0, cto = 0;

        ObaTunables(dev, dsd, (ULONG)got);
        /* the PHY CPU (acio-phy-cpu reg 0 / reg 1) as offsets into row 38 (HW tb5-w9f-6: mb=0x2ab148000 ctl=0x2ab140000, row 38 0x2ab140000) */
        if (obtb_dsd_int(dsd, (uint32_t)got, "phy-cpu-mailbox-offset", &mbo) == 0 && obtb_dsd_int(dsd, (uint32_t)got, "phy-cpu-control-offset", &cto) == 0 &&
            mbo + 0x840 <= dev->cfg.row_len[TB_PHY_ROW_MXWRAP] && cto + 0x48 <= dev->cfg.row_len[TB_PHY_ROW_MXWRAP]) {
            dev->cpu_mb = dev->cfg.row_pa[TB_PHY_ROW_MXWRAP] + mbo;
            dev->cpu_ctl = dev->cfg.row_pa[TB_PHY_ROW_MXWRAP] + cto;
            dev->cpu_ok = TRUE;
        }
        OLOG("_DSD phy cpu mb=0x%llx ctl=0x%llx ok=%d", dev->cpu_mb, dev->cpu_ctl, (int)dev->cpu_ok);
    }
    if (NT_SUCCESS(st)) { /* the usb-drd rows 0, 1 and 3 (xHCI, config, pipehandler) for u3_mux; mapped below after the port check */
        const uint8_t *drows;
        uint32_t dlen, dl[10];
        uint64_t dpa[10], dcount = 0;

        if (obtb_dsd_int(dsd, (uint32_t)got, "usb-drd-row-count", &dcount) == 0 && dcount >= 4 && dcount <= 10 &&
            obtb_dsd_buf(dsd, (uint32_t)got, "usb-drd-rows", &drows, &dlen) == 0 && obatc_rows_parse(drows, dlen, dcount, dpa, dl, 10) == 0) {
            dev->u3pa[OBATC_U3_ROW_XHCI] = dpa[0]; dev->u3len[OBATC_U3_ROW_XHCI] = dl[0];
            dev->u3pa[OBATC_U3_ROW_CFG] = dpa[1]; dev->u3len[OBATC_U3_ROW_CFG] = dl[1];
            dev->u3pa[OBATC_U3_ROW_PIPE] = dpa[3]; dev->u3len[OBATC_U3_ROW_PIPE] = dl[3];
            dev->u3_ok = TRUE;
        }
        OLOG("_DSD usb-drd-rows count=%llu u3=%d", dcount, (int)dev->u3_ok);
    }
    ExFreePoolWithTag(dsd, 'ctaO');
    OLOG("_DSD st=0x%08x %llu bytes port-number=%lu rows=%d", st, (unsigned long long)got, dev->itf.port, (int)dev->rows_ok);
    if (dev->itf.port != 2 && dev->itf.port != 3) /* port 1 (debug link) or unknown: never touched */
        dev->rows_ok = FALSE;
    for (ULONG i = 0; i < TB_PHY_NROWS && dev->rows_ok; i++) { /* every row: phy_up reaches rows 3..43 (tunables, PHY CPU in row 38) */
        PHYSICAL_ADDRESS pa;

        pa.QuadPart = (LONGLONG)dev->cfg.row_pa[i];
        dev->va[i] = MmMapIoSpaceEx(pa, dev->cfg.row_len[i], PAGE_READWRITE | PAGE_NOCACHE);
        if (!dev->va[i])
            dev->rows_ok = FALSE;
    }
    if (dev->itf.port != 2 && dev->itf.port != 3)
        dev->u3_ok = FALSE;
    for (ULONG i = 0; i < OBATC_U3_NROWS && dev->u3_ok; i++) {
        PHYSICAL_ADDRESS pa;

        pa.QuadPart = (LONGLONG)dev->u3pa[i];
        dev->u3va[i] = MmMapIoSpaceEx(pa, dev->u3len[i], PAGE_READWRITE | PAGE_NOCACHE);
        if (!dev->u3va[i])
            dev->u3_ok = FALSE;
    }
    dev->cfg.ops = &dev->ops;
    dev->cfg.phy_index = dev->itf.port - 1;
    dev->cfg.hooks.ctx = dev;
    dev->cfg.hooks.mxwrap_power = ObaHookMxwrap;
    dev->cfg.hooks.step = ObaHookStep;
    dev->cfg.hooks.mbi_ready = ObaHookPhyCpu;
}
#endif

static NTSTATUS ObaPhyOpen(PVOID ctx, enum obatc_phy_mode mode, ULONG flip)
{
    POBATC_DEVICE dev = (POBATC_DEVICE)ctx;
    int rc;

#ifndef OBATC_PHY_SEQ
    UNREFERENCED_PARAMETER(flip);
#else
    WdfWaitLockAcquire(dev->seq_lock, NULL);
    /* the PHY sequence runs only where the state allows the open */
    if ((mode == OBATC_MODE_CIO || mode == OBATC_MODE_USB) && dev->st.mode == 0 && !dev->st.acio_on) {
        NTSTATUS st = mode == OBATC_MODE_USB ? ObaUsb3Up(dev, flip) : ObaPhyCioUp(dev);

        if (!NT_SUCCESS(st)) {
            WdfWaitLockRelease(dev->seq_lock);
            OLOG("phy_open mode=%d: PHY sequence 0x%08x", (int)mode, st);
            ObaLogFlush(dev);
            return st;
        }
    }
#endif
    WdfSpinLockAcquire(dev->lock);
    rc = obatc_state_open(&dev->st, (int)mode);
    WdfSpinLockRelease(dev->lock);
#ifdef OBATC_PHY_SEQ
    WdfWaitLockRelease(dev->seq_lock);
    OLOG("phy_open mode=%d rc=%d phy_up=%d", (int)mode, rc, (int)dev->phy_up);
    ObaLogFlush(dev);
#else
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "obatc: phy_open mode=%d rc=%d (state only, no PHY sequence)\n", (int)mode, rc);
#endif
    return ObaMap(rc);
}

static NTSTATUS ObaPhyClose(PVOID ctx)
{
    POBATC_DEVICE dev = (POBATC_DEVICE)ctx;
    int rc;

#ifdef OBATC_PHY_SEQ
    WdfWaitLockAcquire(dev->seq_lock, NULL);
#endif
    WdfSpinLockAcquire(dev->lock);
    rc = obatc_state_close(&dev->st);
    WdfSpinLockRelease(dev->lock);
#ifdef OBATC_PHY_SEQ
    if (rc == OBATC_ST_OK) {
        ObaUsb3PipeOff(dev);
        ObaPhyCioDown(dev);
    }
    WdfWaitLockRelease(dev->seq_lock);
    OLOG("phy_close rc=%d", rc);
    ObaLogFlush(dev);
#else
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "obatc: phy_close rc=%d\n", rc);
#endif
    return ObaMap(rc);
}

static NTSTATUS ObaAcioState(PVOID ctx, ULONG on)
{
    POBATC_DEVICE dev = (POBATC_DEVICE)ctx;
    int rc;

    WdfSpinLockAcquire(dev->lock);
    rc = obatc_state_acio(&dev->st, on != 0);
    WdfSpinLockRelease(dev->lock);
    return ObaMap(rc);
}

static enum obatc_phy_mode ObaPhyMode(PVOID ctx)
{
    return (enum obatc_phy_mode)((POBATC_DEVICE)ctx)->st.mode;
}

VOID EvtObatcIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    POBATC_DEVICE dev = ObaGetDevice(WdfIoQueueGetDevice(queue));
    POBATC_IF out;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(inLen);
    if (code != IOCTL_OBATC_GET_IF || WdfRequestGetRequestorMode(request) != KernelMode) {
        WdfRequestComplete(request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    st = WdfRequestRetrieveOutputBuffer(request, sizeof(OBATC_IF), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(st) || outLen < sizeof(OBATC_IF)) {
        WdfRequestComplete(request, NT_SUCCESS(st) ? STATUS_BUFFER_TOO_SMALL : st);
        return;
    }
    *out = dev->itf;
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(OBATC_IF));
}

/* Only the resource shape is checked: 5 interrupts, no memory (the register rows come as _DSD data). */
NTSTATUS EvtObatcPrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    POBATC_DEVICE dev = ObaGetDevice(device);
    ULONG n = WdfCmResourceListGetCount(translated);
    ULONG irq = 0, mem = 0;

    UNREFERENCED_PARAMETER(raw);
    for (ULONG i = 0; i < n; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);
        if (d->Type == CmResourceTypeInterrupt)
            irq++;
        else if (d->Type == CmResourceTypeMemory)
            mem++;
    }
    dev->nirq = irq;
#ifdef OBATC_PHY_SEQ
    OLOG("prepare irq=%lu (want %d) mem=%lu (want 0)", irq, OBATC_NIRQ, mem);
    ObaPhyPrepare(dev);
    ObaLogFlush(dev);
#else
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "obatc: prepare irq=%lu (want %d) mem=%lu (want 0)\n", irq, OBATC_NIRQ, mem);
#endif
    return (irq == OBATC_NIRQ && mem == 0) ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS EvtObatcReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
#ifdef OBATC_PHY_SEQ
    {
        POBATC_DEVICE dev = ObaGetDevice(device);

        for (ULONG i = 0; i < TB_PHY_NROWS; i++) {
            if (dev->va[i])
                MmUnmapIoSpace((PVOID)dev->va[i], dev->cfg.row_len[i]);
            dev->va[i] = NULL;
        }
        dev->rows_ok = FALSE;
        for (ULONG i = 0; i < OBATC_U3_NROWS; i++) {
            if (dev->u3va[i])
                MmUnmapIoSpace((PVOID)dev->u3va[i], dev->u3len[i]);
            dev->u3va[i] = NULL;
        }
        dev->u3_ok = dev->u3_on = FALSE;
        if (dev->tunbuf)
            ExFreePoolWithTag(dev->tunbuf, 'ctaO');
        dev->tunbuf = NULL;
        dev->ntun = 0;
        dev->cpu_ok = FALSE;
    }
#else
    UNREFERENCED_PARAMETER(device);
#endif
    return STATUS_SUCCESS;
}

NTSTATUS EvtObatcDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_IO_QUEUE_CONFIG qc;
    WDFDEVICE device;
    POBATC_DEVICE dev;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtObatcPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtObatcReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBATC_DEVICE);
    st = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(st))
        return st;
    dev = ObaGetDevice(device);
    obatc_state_init(&dev->st);
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    st = WdfSpinLockCreate(&attr, &dev->lock);
    if (!NT_SUCCESS(st))
        return st;
#ifdef OBATC_PHY_SEQ
    dev->wdf = device;
    KeInitializeSpinLock(&dev->log_lock);
    oblog_init(&dev->log);
    st = WdfWaitLockCreate(&attr, &dev->seq_lock);
    if (!NT_SUCCESS(st))
        return st;
    dev->ops.ctx = dev;
    dev->ops.read32 = ObaRead32;
    dev->ops.write32 = ObaWrite32;
    dev->ops.poll32 = ObaPoll32;
    dev->ops.delay_us = ObaDelayUs;
    dev->ops.alloc = ObaAlloc;
    dev->ops.free = ObaFree;
    dev->ops.log = ObaLog;
    dev->pipe_ops = dev->ops;
    dev->pipe_ops.read32 = ObaPipeRead32;
    dev->pipe_ops.write32 = ObaPipeWrite32;
    dev->pipe_ops.poll32 = ObaPipePoll32;
#endif
    dev->itf.version = OBATC_IF_VERSION;
    dev->itf.ctx = dev;
    dev->itf.phy_open = ObaPhyOpen;
    dev->itf.phy_close = ObaPhyClose;
    dev->itf.acio_state = ObaAcioState;
    dev->itf.phy_mode = ObaPhyMode;
#ifdef OBATC_PHY_SEQ
    dev->itf.phy_up = ObaPhyUp;
    dev->itf.u3_mux = ObaU3Mux;
#else
    dev->itf.phy_up = NULL; /* no PHY sequence in this build */
    dev->itf.u3_mux = NULL;
#endif

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.EvtIoDeviceControl = EvtObatcIoctl;
    st = WdfIoQueueCreate(device, &qc, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st))
        return st;
    return WdfDeviceCreateDeviceInterface(device, &GUID_OBATC_IF, NULL);
}

#ifdef OBATC_PHY_SEQ
static VOID EvtObatcUnload(WDFDRIVER driver)
{
    UNREFERENCED_PARAMETER(driver);
    for (ULONG i = 0; i < 2; i++) {
        if (g_phy_data[i])
            ExFreePoolWithTag(g_phy_data[i], 'ctaO');
        g_phy_data[i] = NULL;
        g_phy_data_len[i] = 0;
    }
}
#endif

NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, EvtObatcDeviceAdd);
#ifdef OBATC_PHY_SEQ
    config.EvtDriverUnload = EvtObatcUnload;
#endif
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
