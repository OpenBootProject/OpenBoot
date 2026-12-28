/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb bring-up: the ACIO sequence that passed on hardware under the monitor (tbmon `tb h3k 2; tb h4a 2; tb m3fast 2 206;
 * tb ring0 2`, run tb5-h5-default: TBV H5 PASS vid=05ac did=2012; P2b adds `tb phyup 2` after h4a and `tb lstx 2; tb enum 2` after the
 * read, run tb5-w9f-6: TBV H7 / H8 PASS), driven by the pure core (core/obtb_seq.c for the order,
 * core/obtb_m3seq.c for the RTKit messages, core/obtb_ring0.c for ring 0 and the DART map). Compiled only with the build switch
 * OBTB_BRINGUP (default off: the driver then touches no register, as before). NOT RUN ON HARDWARE under Windows.
 *
 * Who does what:
 *   PHY       obatc (OBATC_IF.phy_open(CIO)) of the same port, found by its "port-number".
 *   PHYUP     obatc (OBATC_IF v3 phy_up(flip)), flip from the HpmDataStatus word (Parameters key of the service).
 *   ENUM      core/obtb_cm.c on ring 0 (H7, H8), the host static data from this node's _DSD.
 *   DOMAINS   the ATCn_CIO, CIO_PCIE, CIO_USB, CIO_AUSS PMGR gates,
 *   EDGE      the CIO reconfig register, and
 *   LSTX      the port's LSTX pin (aop-gpio0): PMGR and AOP GPIO registers, not in this node's rows; they stay at EL2 (as for
 *             obusbc) and go through the TB_PWR hypercall (openboot/src/tbsvc/tbsvc_pwr.h, image switch TB_SVC_PWR=1; client
 *             core/obtb_el2.c). An image without it answers -1 and the sequence stops at DOMAINS (STATUS_NOT_IMPLEMENTED).
 *             Waits for EL2 are PENDING retries on this PnP thread against interrupt-time deadlines (obtb_el2_until).
 *   the rest  MMIO of this node's rows: mailbox (row 6), rc (row 1), NHI (row 0), DART (row 8), and the tunables from _DSD.
 * Waits are bounded polls inside one bring-up step (ops.poll32, interrupt-time ceilings); the event alternatives are the
 * mailbox outbox interrupt and the ring-0 RX interrupt, not armed yet. No fixed delay. */
#include "obtb_drv.h"

#include <acpiioct.h>

#include "obtb_dsd.h"
#include "obtb_ring0.h"
#include "obtb_el2_km.h"
#include "hpm_decode.h"

#define OBTB_TAG 'btbO'
#define OBTB_DSD_CAP 0x4000u
#define OBTB_RTK_MAXMSG 64u

#define LOG(fmt, ...) OBTB_DLOG(dev, fmt, __VA_ARGS__) /* every caller has its device in `dev` */

static WDFDEVICE g_ctrl; /* the unnamed control device of the deferred teardowns: the ancestor of their work items and of the ACPI target */

#ifdef OBTB_BRINGUP
#include <ntstrsafe.h>

VOID ObtbLogV(POBTB_DEVICE dev, const char *fmt, va_list ap)
{
    char line[OBLOG_LINE + 1]; /* one more than the ring keeps: a cut line reaches oblog_put too long and gets its '~' there */
    KIRQL irql;

    line[0] = 0;
    (void)RtlStringCbVPrintfA(line, sizeof line, fmt, ap); /* cut at OBLOG_LINE, always terminated */
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "%s\n", line);
    KeAcquireSpinLock(&dev->log_lock, &irql);
    oblog_put(&dev->log, line);
    KeReleaseSpinLock(&dev->log_lock, irql);
}

VOID ObtbLogLine(POBTB_DEVICE dev, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    ObtbLogV(dev, fmt, ap);
    va_end(ap);
}

/* Diagnostics only (no driver reads it back); a failure here is ignored. */
VOID ObtbLogFlush(POBTB_DEVICE dev)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"ObLog");
    ULONG cap = 1u + 48u + OBLOG_LINES * OBLOG_LINE, n;
    PUSHORT buf;
    WDFKEY key;
    KIRQL irql;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, cap * sizeof(USHORT), OBTB_TAG);
    if (!buf)
        return;
    KeAcquireSpinLock(&dev->log_lock, &irql);
    n = oblog_multisz(&dev->log, buf, cap);
    KeReleaseSpinLock(&dev->log_lock, irql);
    if (n && (dev->td_pending || dev->evw.stuck)) { /* the deferred teardown, or a worker that outlived the stop: the WDFDEVICE may be gone, the PDO's key is not */
        HANDLE h;

        if (NT_SUCCESS(IoOpenDeviceRegistryKey(dev->pdo, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &h))) {
            (void)ZwSetValueKey(h, &name, 0, REG_MULTI_SZ, buf, n * sizeof(USHORT));
            ZwClose(h);
        }
    } else if (n && NT_SUCCESS(WdfDeviceOpenRegistryKey(dev->wdf, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        (void)WdfRegistryAssignValue(key, &name, REG_MULTI_SZ, n * sizeof(USHORT), buf);
        WdfRegistryClose(key);
    }
    ExFreePoolWithTag(buf, OBTB_TAG);
}
#endif

static ULONGLONG RowPa(POBTB_DEVICE dev, ULONG row) { return dev->map[row].pa; }
static uint32_t Rd(POBTB_DEVICE dev, ULONGLONG pa) { return dev->ops.read32(dev->ops.ctx, pa); }
static void Wr(POBTB_DEVICE dev, ULONGLONG pa, uint32_t v) { dev->ops.write32(dev->ops.ctx, pa, v); }
static int Poll(POBTB_DEVICE dev, ULONGLONG pa, uint32_t mask, uint32_t want, uint32_t us) { return dev->ops.poll32(dev->ops.ctx, pa, mask, want, us); }

/* _DSD by IOCTL_ACPI_EVAL_METHOD_V2, else V1 (as obbt). Returns the byte count in out, 0 on failure. */
ULONG ObtbEvalDsd(POBTB_DEVICE dev, PUCHAR out, ULONG cap)
{
    ACPI_EVAL_INPUT_BUFFER in1;
    ACPI_EVAL_INPUT_BUFFER_V2 in2;
    WDF_MEMORY_DESCRIPTOR di, dout;
    ULONG_PTR got = 0;
    NTSTATUS st;

    RtlZeroMemory(&in2, sizeof in2);
    in2.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE_V2;
    RtlCopyMemory(in2.MethodName, "_DSD", 4);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&di, &in2, sizeof in2);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&dout, out, cap);
    st = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(dev->wdf), NULL, IOCTL_ACPI_EVAL_METHOD_V2, &di, &dout, NULL, &got);
    if (NT_SUCCESS(st))
        return (ULONG)got;
    RtlZeroMemory(&in1, sizeof in1);
    in1.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(in1.MethodName, "_DSD", 4);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&di, &in1, sizeof in1);
    got = 0;
    st = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(dev->wdf), NULL, IOCTL_ACPI_EVAL_METHOD, &di, &dout, NULL, &got);
    if (!NT_SUCCESS(st)) {
        LOG("_DSD: 0x%08x", st);
        return 0;
    }
    return (ULONG)got;
}

/* ---- platform steps that belong to EL2 (PMGR, AOP GPIO): TB_PWR ---- */
/* "el2 N" is the EL2 time of the slowest call so far, in counter ticks, as that call reported it in x2; QUERY and a refused call report
 * none (el2 0), their EL2 time is only in the EL2 trace (monitor `tbsvc trace`). hvc_ns_max is the guest-side time of the slowest call. */
static void El2Log(POBTB_DEVICE dev, const char *what, enum obtb_el2_out o, const struct obtb_el2_res *r)
{
    LOG("step=%s %s st=%lld state=0x%llx calls=%lu pending=%lu busy=%lu el2_ticks_max=%llu hvc_ns_max=%llu (op %u el2 %llu)", what,
        obtb_el2_out_name(o), r->st, r->x1, dev->el2.calls, dev->el2.pending, dev->el2.busy, dev->el2.el2_ticks_max, dev->el2.hvc_ns_max,
        dev->el2.hvc_max_op, dev->el2.hvc_max_el2);
}

static uint32_t ObtbRdRc0c(void *ctx)
{
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;

    return Rd(dev, RowPa(dev, OBTB_ROW_ACIO1) + OBTB_RC_M3CTRL);
}

static NTSTATUS ObtbPlatDomains(POBTB_DEVICE dev, BOOLEAN on)
{
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o;

    if (on) {
        uint32_t need = OBTB_EL2_CAP_ACIO | OBTB_EL2_CAP_LSTX | OBTB_EL2_CAP_RELEASE | (dev->port == 3 ? OBTB_EL2_CAP_EDGE_P3 : OBTB_EL2_CAP_EDGE_P2);

        o = obtb_el2_query(&dev->el2, need, &r);
        if (o == OBTB_EL2_OK && !(r.x1 & OBTB_EL2_ST_AVAIL))
            o = OBTB_EL2_HW; /* refused at init (state bits 24-31 = why) or by the launch re-check */
        LOG("step=domains query %s st=%lld state=0x%llx caps=0x%llx ps=0x%016llx why=%u", obtb_el2_out_name(o), r.st, r.x1, r.x2, r.x3,
            OBTB_EL2_ST_WHY(r.x1));
        if (o != OBTB_EL2_OK)
            return ObtbEl2Status(o);
        dev->lstx_prev = OBTB_EL2_ST_LSTX(r.x1);
        dev->acio_requested = TRUE; /* from here on the teardown owes RELEASE_PORT, whatever this call answers */
        o = obtb_el2_until(&dev->el2, OBTB_EL2_OP_ACIO, 1, OBTB_EL2_OP_SETTLE, OBTB_EL2_PS_DEADLINE_US, &r);
        El2Log(dev, "domains on", o, &r);
    } else {
        /* RELEASE_PORT: LSTX to the hold level (macOS: high unless rc+0x0c holds level 2), then ACIO off, EDGE cleared. Nothing when ACIO
         * on was never requested; rc+0x0c (an ACIO register: it can fault with the domains off) is read only after the LSTX step. */
        unsigned hold;

        if (!obtb_el2_release_plan(dev->acio_requested, (dev->seq.done >> OBTB_STEP_LSTX) & 1u, ObtbRdRc0c, dev, &hold)) {
            LOG("step=release skipped: ACIO on was never requested (%s)", "nothing held at EL2");
            return STATUS_SUCCESS;
        }
        o = obtb_el2_until(&dev->el2, OBTB_EL2_OP_RELEASE_PORT, hold, OBTB_EL2_OP_SETTLE, OBTB_EL2_PS_DEADLINE_US, &r);
        El2Log(dev, hold == OBTB_EL2_LSTX_HOLD_HIGH ? "release hold=high" : "release hold=low", o, &r);
        if (obtb_el2_nothing_held(o, r.x1)) {
            LOG("step=release: nothing held at EL2 (%s, avail=%d)", obtb_el2_out_name(o), (r.x1 & OBTB_EL2_ST_AVAIL) ? 1 : 0);
            return STATUS_SUCCESS;
        }
    }
    return ObtbEl2Status(o);
}

static NTSTATUS ObtbPlatEdge(POBTB_DEVICE dev)
{
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o = obtb_el2_until(&dev->el2, OBTB_EL2_OP_EDGE, 0, OBTB_EL2_OP_EDGE_STATUS, OBTB_EL2_EDGE_DEADLINE_US, &r);

    El2Log(dev, "edge", o, &r); /* the raw reconfig values are in the EL2 trace (monitor `tbsvc trace`) */
    return ObtbEl2Status(o);
}

static NTSTATUS StepLstx(POBTB_DEVICE dev)
{
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o = obtb_el2_until(&dev->el2, OBTB_EL2_OP_LSTX, OBTB_EL2_LSTX_FUNC1, OBTB_EL2_OP_SETTLE, OBTB_EL2_PS_DEADLINE_US, &r);

    El2Log(dev, "lstx func1", o, &r);
    return ObtbEl2Status(o);
}

/* PrepareHardware: an earlier instance (crash, unload without D0Exit, reload in this boot) may have left ACIO, the edge or LSTX
 * held at EL2. Release them before a new bring-up (hold level: the LSTX state QUERY reports, else low). Cutting ACIO also resets a
 * running M3. Nothing is done when QUERY fails (no service: nothing can be held) or the port is off. */
VOID ObtbStaleRelease(POBTB_DEVICE dev)
{
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o;
    unsigned hold;

    ObtbEl2Init(&dev->el2, dev->port);
    o = obtb_el2_query(&dev->el2, 0, &r);
    if (o != OBTB_EL2_OK || !(r.x1 & OBTB_EL2_ST_AVAIL)) {
        LOG("prepare: TB_PWR query %s st=%lld state=0x%llx", obtb_el2_out_name(o), r.st, r.x1);
        return;
    }
    if (OBTB_EL2_ST_ACIO(r.x1) == 0 && !(r.x1 & (OBTB_EL2_ST_EDGE_WRITTEN | OBTB_EL2_ST_PENDING)) && OBTB_EL2_ST_LSTX(r.x1) != OBTB_EL2_LSTX_FUNC1) {
        LOG("prepare: TB_PWR port %lu off, state=0x%llx", dev->port, r.x1);
        return;
    }
    hold = obtb_el2_stale_hold(OBTB_EL2_ST_LSTX(r.x1));
    o = obtb_el2_until(&dev->el2, OBTB_EL2_OP_RELEASE_PORT, hold, OBTB_EL2_OP_SETTLE, OBTB_EL2_PS_DEADLINE_US, &r);
    El2Log(dev, "prepare stale release", o, &r);
}

/* ---- PHY through obatc ---- */
NTSTATUS ObtbAtcFind(POBTB_DEVICE dev)
{
    PWSTR list = NULL, p;
    NTSTATUS st;

    st = IoGetDeviceInterfaces(&GUID_OBATC_IF, NULL, 0, &list);
    if (!NT_SUCCESS(st))
        return st;
    st = STATUS_NOT_FOUND;
    for (p = list; *p; p += wcslen(p) + 1) {
        UNICODE_STRING name;
        PFILE_OBJECT fo;
        PDEVICE_OBJECT dobj;
        OBATC_IF itf;
        IO_STATUS_BLOCK iosb;
        KEVENT ev;
        PIRP irp;
        NTSTATUS st2;

        RtlInitUnicodeString(&name, p);
        if (!NT_SUCCESS(IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &fo, &dobj)))
            continue;
        RtlZeroMemory(&itf, sizeof itf);
        KeInitializeEvent(&ev, NotificationEvent, FALSE);
        irp = IoBuildDeviceIoControlRequest(IOCTL_OBATC_GET_IF, dobj, NULL, 0, &itf, sizeof itf, FALSE, &ev, &iosb);
        st2 = STATUS_INSUFFICIENT_RESOURCES;
        if (irp) {
            st2 = IoCallDriver(dobj, irp);
            if (st2 == STATUS_PENDING) { /* obatc completes in its dispatch routine; this does not happen */
                KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
                st2 = iosb.Status;
            }
        }
        LOG("obatc candidate: st=0x%08x version=%lu port=%lu (want %lu)", st2, itf.version, itf.port, dev->port);
        if (NT_SUCCESS(st2) && itf.version >= 2 && itf.port == dev->port) {
            dev->atc = itf;
            dev->atc_file = fo;
            st = STATUS_SUCCESS;
            break;
        }
        ObDereferenceObject(fo);
    }
    ExFreePool(list);
    return st;
}

static NTSTATUS StepPhy(POBTB_DEVICE dev)
{
    NTSTATUS st = dev->atc_file ? STATUS_SUCCESS : ObtbAtcFind(dev); /* the event worker already waited for it and holds the reference */

    if (!NT_SUCCESS(st)) {
        LOG("step=phy: no obatc interface for port %lu (0x%08x)", dev->port, st);
        return st;
    }
    st = dev->atc.phy_open(dev->atc.ctx, OBATC_MODE_CIO, 0);
    LOG("step=phy: obatc phy_open(CIO) = 0x%08x", st);
    return st;
}

/* ---- PHYUP: the rest of the CIO PHY bring-up in obatc (OBATC_IF v3) ---- */
VOID ObtbReadHpm(POBTB_DEVICE dev)
{
    uint32_t w = 0, b4 = 0, fl = 0;
    int64_t est = 0;
    int el2_ok, connected = 0, reg_ok = 0;
    ULONG rv = 0;

    dev->have_hpm = FALSE;
    dev->hpm_raw = 0;
    if (dev->hpm_force) { /* the event loop's word: the HPM event that started this bring-up (the EL2 snapshot is the boot-time one) */
        dev->have_hpm = TRUE;
        dev->hpm_raw = dev->hpm_force_word;
        dev->hpm_word = dev->hpm_force_word;
        dev->hpm_have = TRUE;
        LOG("hpm data status: 0x%08lx (the HPM event of the event loop)", dev->hpm_force_word);
        return;
    }
    dev->hpm_have = FALSE;
    dev->hpm_word = 0;
    /* the word comes from the EL2 snapshot (TB_HPM_GET, P2c plan 3); the registry is read only when EL2 gave none, and only in a bring-up build */
    el2_ok = obtb_el2_hpm_get(&dev->el2, &w, &b4, &fl, &est);
    if (el2_ok) {
        dev->hpm_have = TRUE;
        dev->hpm_word = w;
        connected = hpm_plug_orientation(hpm_data_status_normalise(w, 0)) != 0;
        LOG("hpm data status: 0x%08lx byte4 0x%02lx (el2 snapshot, flags 0x%lx)", (ULONG)w, (ULONG)b4, (ULONG)fl);
        LOG("hpm snapshot is boot-time and may be stale after a replug or a driver reload (P3: live events)");
    } else {
        LOG("hpm data status: no el2 word (status %ld)", (LONG)est);
    }
#ifdef OBTB_BRINGUP
    if (obtb_hpm_want_registry(el2_ok)) {
        UNICODE_STRING name = RTL_CONSTANT_STRING(L"HpmDataStatus");
        WDFKEY key;
        NTSTATUS st;

        st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
        if (NT_SUCCESS(st)) {
            st = WdfRegistryQueryULong(key, &name, &rv);
            WdfRegistryClose(key);
        }
        reg_ok = NT_SUCCESS(st);
    }
#endif
    switch (obtb_hpm_select(el2_ok, connected, reg_ok)) {
    case OBTB_HPM_EL2:
        dev->have_hpm = TRUE;
        dev->hpm_raw = w;
        break;
    case OBTB_HPM_REGISTRY:
        dev->have_hpm = TRUE;
        dev->hpm_raw = rv;
        dev->hpm_have = TRUE;
        dev->hpm_word = rv;
        LOG("hpm data status: registry override (no el2 word) HpmDataStatus 0x%08lx", rv);
        break;
    case OBTB_HPM_NOT_CONNECTED:
        LOG("hpm word: not connected at launch (0x%08lx), phyup and enum skipped", (ULONG)w);
        break;
    default:
        break;
    }
}

#ifdef OBTB_BRINGUP
/* lab switches (diagnosis only): a DWORD in the service Parameters key, non-zero = on */
static BOOLEAN LabFlag(PCWSTR name)
{
    UNICODE_STRING un;
    WDFKEY key;
    ULONG v = 0;
    NTSTATUS st;

    RtlInitUnicodeString(&un, name);
    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(st)) {
        st = WdfRegistryQueryULong(key, &un, &v);
        WdfRegistryClose(key);
    }
    return NT_SUCCESS(st) && v != 0;
}
/* a DWORD lab value of the service Parameters key; def when absent */
ULONG ObtbLabValue(PCWSTR name, ULONG def)
{
    UNICODE_STRING un;
    WDFKEY key;
    ULONG v = def;

    RtlInitUnicodeString(&un, name);
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &un, &v)))
            v = def;
        WdfRegistryClose(key);
    }
    return v;
}
#else
#define LabFlag(name) FALSE
#endif

static NTSTATUS StepPhyUp(POBTB_DEVICE dev)
{
    ULONG flip;
    NTSTATUS st;

    dev->phyup_ran = FALSE;
    if (!dev->have_hpm) {
        LOG("step=phyup skipped (%s)", "no hpm word");
        return STATUS_SUCCESS;
    }
    if (dev->atc.version < 3 || !dev->atc.phy_up) {
        LOG("step=phyup skipped: obatc interface version %lu has no phy_up", dev->atc.version);
        return STATUS_SUCCESS;
    }
    flip = hpm_plug_orientation(hpm_data_status_normalise(dev->hpm_raw, 0)) == 2;
    st = dev->atc.phy_up(dev->atc.ctx, flip);
    LOG("step=phyup: obatc phy_up(flip=%lu) = 0x%08x (data status 0x%08lx)", flip, st, dev->hpm_raw);
    if (NT_SUCCESS(st))
        dev->phyup_ran = TRUE;
    return st;
}

/* ---- RTKit handshake ---- */
static NTSTATUS MbSend(POBTB_DEVICE dev, ULONGLONG mb, uint64_t m0, uint8_t ep)
{
    if (Poll(dev, mb + OBTB_MB_A2I_CTRL, OBTB_MB_FULL, 0, 10000) != TB_OK) {
        LOG("rtkit: inbox stays full (a2i_ctrl=0x%08x)", Rd(dev, mb + OBTB_MB_A2I_CTRL));
        return STATUS_IO_TIMEOUT;
    }
    ObtbWrite64(dev, mb + OBTB_MB_A2I_MSG0, m0);
    ObtbWrite64(dev, mb + OBTB_MB_A2I_MSG1, ep);
    LOG("rtkit tx ep=%u %016llx", ep, m0);
    return STATUS_SUCCESS;
}

static NTSTATUS StepRtkit(POBTB_DEVICE dev)
{
    ULONGLONG mb = RowPa(dev, OBTB_ROW_MAILBOX);
    struct obtb_m3_tx tx[OBTB_M3_MAXTX];
    unsigned ntx, i, k;
    NTSTATUS st;

    obtb_m3seq_start(&dev->m3);
    for (k = 0; k < OBTB_RTK_MAXMSG && !obtb_m3seq_done(&dev->m3); k++) {
        uint32_t ceil = obtb_m3seq_ceiling_us(dev->m3.state);
        uint64_t m0, m1;

        if (Poll(dev, mb + OBTB_MB_I2A_CTRL, OBTB_MB_EMPTY, 0, ceil) != TB_OK) {
            LOG("rtkit: no message in %s within %lu us (i2a_ctrl=0x%08x a2i_ctrl=0x%08x)", obtb_m3seq_name(dev->m3.state), ceil,
                Rd(dev, mb + OBTB_MB_I2A_CTRL), Rd(dev, mb + OBTB_MB_A2I_CTRL));
            return STATUS_IO_TIMEOUT;
        }
        m0 = ObtbRead64(dev, mb + OBTB_MB_I2A_MSG0);
        m1 = ObtbRead64(dev, mb + OBTB_MB_I2A_MSG1); /* pops */
        obtb_m3seq_rx(&dev->m3, m0, obtb_mb_ep(m1), tx, &ntx);
        LOG("rtkit rx ep=%u %016llx type=0x%x -> %s", obtb_mb_ep(m1), m0, obtb_rtk_type(m0), obtb_m3seq_name(dev->m3.state));
        for (i = 0; i < ntx; i++) {
            st = MbSend(dev, mb, tx[i].m0, tx[i].ep);
            if (!NT_SUCCESS(st))
                return st;
        }
        if (dev->oob)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    LOG("rtkit: state=%s fail=%s ignored=%u iop_pwr=0x%x ap_pwr=0x%x", obtb_m3seq_name(dev->m3.state), dev->m3.fail ? dev->m3.fail : "-", dev->m3.ignored,
        dev->m3.iop_pwr, dev->m3.ap_pwr);
    return dev->m3.state == OBTB_M3_READY ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS StepM3Ctrl(POBTB_DEVICE dev)
{
    ULONGLONG rc = RowPa(dev, OBTB_ROW_ACIO1);

    Wr(dev, rc + OBTB_RC_M3CTRL, obtb_el2_m3ctrl_for(dev->lstx_prev)); /* 3 (start | cable), 2 after a low hold (macOS); LSTX after READ */
    LOG("step=m3ctrl rc+0x0c=0x%08x", Rd(dev, rc + OBTB_RC_M3CTRL));
    return STATUS_SUCCESS;
}

static NTSTATUS StepFwReady(POBTB_DEVICE dev)
{
    ULONGLONG rc = RowPa(dev, OBTB_ROW_ACIO1);
    int r = Poll(dev, rc + OBTB_RC_FWSTATE, OBTB_FWSTATE_MASK, OBTB_FWSTATE_READY, OBTB_FWREADY_US);

    LOG("step=fwready rc+0xa8=0x%08x %s", Rd(dev, rc + OBTB_RC_FWSTATE), r == TB_OK ? "ready" : "timeout");
    return r == TB_OK ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

static NTSTATUS StepTunables(POBTB_DEVICE dev)
{
    PUCHAR dsd = ExAllocatePool2(POOL_FLAG_NON_PAGED, OBTB_DSD_CAP, OBTB_TAG);
    ULONG got, i, applied = 0;
    NTSTATUS st = STATUS_SUCCESS;

    if (!dsd)
        return STATUS_INSUFFICIENT_RESOURCES;
    got = ObtbEvalDsd(dev, dsd, OBTB_DSD_CAP);
    for (i = 0; i < OBTB_NTUN && got; i++) {
        const struct obtb_tun_src *t = &obtb_tun_order[i];
        const struct obtb_map *row = &dev->map[t->row];
        const uint8_t *b;
        uint32_t len;
        unsigned j, n;
        int r;

        if (obtb_dsd_buf(dsd, got, t->prop, &b, &len)) {
            LOG("tunables %s: absent", t->prop);
            continue;
        }
        r = obtb_tun_check(b, len, t->base, (uint32_t)row->len);
        if (r) {
            LOG("tunables %s: bad record %d (len %lu, row %lu)", t->prop, -r - 1, len, t->row);
            st = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        n = obtb_tun_count(len);
        for (j = 0; j < n; j++) {
            struct obtb_tun rec;
            ULONGLONG pa;

            obtb_tun_get(b, len, j, &rec);
            pa = row->pa + t->base + rec.off;
            Wr(dev, pa, obtb_tun_word(Rd(dev, pa), rec.mask, rec.val));
        }
        applied += n;
        LOG("tunables %s at 0x%llx: %u records", t->prop, row->pa + t->base, n);
    }
    ExFreePoolWithTag(dsd, OBTB_TAG);
    if (!got)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    LOG("step=tunables applied=%lu rc+0=0x%08x rc+0x2c=0x%08x", applied, Rd(dev, RowPa(dev, OBTB_ROW_ACIO1)), Rd(dev, RowPa(dev, OBTB_ROW_ACIO1) + 0x2c));
    return dev->oob ? STATUS_DEVICE_CONFIGURATION_ERROR : st;
}

/* ---- DART ---- */
static NTSTATUS DmaAlloc(POBTB_DEVICE dev)
{
    PHYSICAL_ADDRESS lo, hi, bnd;
    ULONG i;

    lo.QuadPart = 1ll << 40;
    hi.QuadPart = (4ll << 40) - 1;
    bnd.QuadPart = OBTB_R0_PAGE; /* a 16 KiB block that crosses no 16 KiB boundary is 16 KiB aligned */
    for (i = 0; i < OBTB_NDMA; i++) {
        if (dev->dma[i])
            continue;
        dev->dma[i] = MmAllocateContiguousMemorySpecifyCache(OBTB_R0_PAGE, lo, hi, bnd, MmNonCached);
        if (!dev->dma[i])
            return STATUS_INSUFFICIENT_RESOURCES;
        RtlZeroMemory(dev->dma[i], OBTB_R0_PAGE);
        dev->dma_pa[i] = (ULONGLONG)MmGetPhysicalAddress(dev->dma[i]).QuadPart;
    }
    return STATUS_SUCCESS;
}

static void DmaFree(POBTB_DEVICE dev)
{
    ULONG i;

    if (dev->dma_keep) {
        LOG("dma pages kept: a teardown step failed (%d)", 1);
        return;
    }
    for (i = 0; i < OBTB_NDMA; i++) {
        if (dev->dma[i])
            MmFreeContiguousMemorySpecifyCache(dev->dma[i], OBTB_R0_PAGE, MmNonCached);
        dev->dma[i] = NULL;
        dev->dma_pa[i] = 0;
    }
}

static int DartFlush(POBTB_DEVICE dev, ULONGLONG dart, unsigned sid)
{
    Wr(dev, dart + OBTB_DART_TLB, 0x100u | sid);
    return Poll(dev, dart + OBTB_DART_TLB, OBTB_DART_TLB_BUSY, 0, 1000);
}

static NTSTATUS DartSidOn(POBTB_DEVICE dev, unsigned sid)
{
    ULONGLONG dart = RowPa(dev, OBTB_ROW_DART);
    uint32_t want = obtb_dart_ttbr(dev->dma_pa[1]), ttbr, tcr;

    ttbr = Rd(dev, dart + OBTB_DART_TTBR + 4 * sid);
    LOG("dart sid=0x%x before: ttbr=0x%08x tcr=0x%08x enable=0x%08x", sid, ttbr, Rd(dev, dart + OBTB_DART_TCR + 4 * sid),
        Rd(dev, dart + OBTB_DART_ENS + 4 * (sid / 32)));
    if (ttbr & 1)
        return STATUS_DEVICE_BUSY; /* a table is already there and it is not ours: never modified */
    Wr(dev, dart + OBTB_DART_TTBR + 4 * sid, want);
    Wr(dev, dart + OBTB_DART_TCR + 4 * sid, OBTB_DART_TCR_ON);
    Wr(dev, dart + OBTB_DART_ENS + 4 * (sid / 32), 1u << (sid % 32)); /* plain store, as the monitor that passed */
    if (DartFlush(dev, dart, sid) != TB_OK)
        return STATUS_IO_TIMEOUT;
    ttbr = Rd(dev, dart + OBTB_DART_TTBR + 4 * sid);
    tcr = Rd(dev, dart + OBTB_DART_TCR + 4 * sid);
    LOG("dart sid=0x%x wrote ttbr=0x%08x, reads ttbr=0x%08x tcr=0x%08x", sid, want, ttbr, tcr);
    return ttbr == want && (tcr & OBTB_DART_TCR_ON) == OBTB_DART_TCR_ON ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
}

static int DartSidOff(POBTB_DEVICE dev, unsigned sid)
{
    ULONGLONG dart = RowPa(dev, OBTB_ROW_DART);

    Wr(dev, dart + OBTB_DART_TCR + 4 * sid, 0);
    Wr(dev, dart + OBTB_DART_TTBR + 4 * sid, 0);
    return DartFlush(dev, dart, sid);
}

/* Bring-up exception (owner question): tbsvc_allow_t6050.c marks dart-acio1/2 TBSVC_OWN_EL2, but this driver programs dart-acio1
 * (row 8) directly; the allow table is not enforced at EL2 today. Way out: a TB_DART op, or the row flipped to OWN_GUEST by the
 * owner. */
static NTSTATUS StepDart(POBTB_DEVICE dev)
{
    NTSTATUS st = DmaAlloc(dev);

    if (!NT_SUCCESS(st))
        return st;
    LOG("dma page=0x%llx l0=0x%llx l1=0x%llx l2=0x%llx", dev->dma_pa[0], dev->dma_pa[1], dev->dma_pa[2], dev->dma_pa[3]);
    if (!obtb_dart_ok(dev->dma_pa[0], dev->dma_pa[1], dev->dma_pa[2], dev->dma_pa[3]))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    obtb_dart_fill((uint64_t *)dev->dma[1], (uint64_t *)dev->dma[2], (uint64_t *)dev->dma[3], dev->dma_pa[2], dev->dma_pa[3], dev->dma_pa[0]);
    KeMemoryBarrier();
    st = DartSidOn(dev, OBTB_DART_SID_TX);
    if (NT_SUCCESS(st))
        st = DartSidOn(dev, OBTB_DART_SID_RX);
    return st;
}

/* ---- ring 0 and the router read ---- */
static NTSTATUS StepRing0(POBTB_DEVICE dev)
{
    ULONGLONG nhi = RowPa(dev, OBTB_ROW_ACIO0);
    struct obtb_reg_write w[16];
    unsigned n, i;
    int len;

    len = obtb_ring0_build(dev->dma[0], dev->dma_pa[0]);
    if (len <= 0)
        return STATUS_INTERNAL_ERROR;
    KeMemoryBarrier();
    n = obtb_ring0_start_plan(dev->dma_pa[0], w, 16);
    for (i = 0; i < n; i++)
        Wr(dev, nhi + w[i].off, w[i].val);
    LOG("step=ring0 hop=0x%08x tx ctrl=0x%08x rx ctrl=0x%08x", Rd(dev, nhi + NHI_HOP_COUNT), Rd(dev, nhi + nhi_tx_ctrl(0)), Rd(dev, nhi + nhi_rx_ctrl(0)));
    return dev->oob ? STATUS_DEVICE_CONFIGURATION_ERROR : STATUS_SUCCESS;
}

static NTSTATUS StepRead(POBTB_DEVICE dev)
{
    ULONGLONG nhi = RowPa(dev, OBTB_ROW_ACIO0), end;
    struct obtb_reg_write s = obtb_ring0_send();
    volatile ULONG *rxw2 = (volatile ULONG *)(dev->dma[0] + OBTB_R0_RXD + 8);
    unsigned len = 0;
    uint16_t vid = 0, did = 0;
    uint32_t w2;
    int r;

    Wr(dev, nhi + s.off, s.val);
    if (Poll(dev, nhi + nhi_tx_desc(0) + NHI_DESC_INDEX, 0xffffu, 1u, 100000) != TB_OK) {
        LOG("step=read FAIL stage=send tx_idx=0x%08x rx_idx=0x%08x dart_err=0x%08x", Rd(dev, nhi + nhi_tx_desc(0) + NHI_DESC_INDEX),
            Rd(dev, nhi + nhi_rx_desc(0) + NHI_DESC_INDEX), Rd(dev, RowPa(dev, OBTB_ROW_DART) + OBTB_DART_ERR));
        return STATUS_IO_TIMEOUT;
    }
    /* RX descriptor 0 completion in DMA memory (non-cached), bounded 1 s; the event alternative is the RX ring-0 interrupt */
    end = KeQueryInterruptTime() + 10000000ull;
    for (;;) {
        w2 = *rxw2;
        if (obtb_ring0_rx_done(w2, &len) || KeQueryInterruptTime() >= end)
            break;
        dev->ops.delay_us(dev->ops.ctx, 100);
    }
    if (!obtb_ring0_rx_done(w2, &len)) {
        LOG("step=read FAIL stage=recv no-reply desc=0x%08x rx_idx=0x%08x irq=0x%08x dart_err=0x%08x", w2, Rd(dev, nhi + nhi_rx_desc(0) + NHI_DESC_INDEX),
            Rd(dev, nhi + NHI_IRQ_STATUS_LO), Rd(dev, RowPa(dev, OBTB_ROW_DART) + OBTB_DART_ERR));
        return STATUS_IO_TIMEOUT;
    }
    KeMemoryBarrier();
    r = obtb_ring0_decode(dev->dma[0], len, &vid, &did);
    if (r) {
        LOG("step=read FAIL stage=decode r=%d len=%u", r, len);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    LOG("TBV H5 PASS vid=%04x did=%04x ring0=ok id=%s", vid, did, vid == 0x05ac && did == 0x2012 ? "expected" : "UNEXPECTED");
    return STATUS_SUCCESS;
}

/* ---- ENUM: the connection manager on ring 0 (core/obtb_cm.c) ---- */
static uint32_t CmRd(void *ctx, uint32_t off) { POBTB_DEVICE dev = (POBTB_DEVICE)ctx; return Rd(dev, RowPa(dev, OBTB_ROW_ACIO0) + off); }
static void CmWr(void *ctx, uint32_t off, uint32_t v) { POBTB_DEVICE dev = (POBTB_DEVICE)ctx; Wr(dev, RowPa(dev, OBTB_ROW_ACIO0) + off, v); }
static uint64_t CmNow(void *ctx) { UNREFERENCED_PARAMETER(ctx); return KeQueryInterruptTime() / 10; }
static void CmPause(void *ctx, uint32_t us) { POBTB_DEVICE dev = (POBTB_DEVICE)ctx; dev->ops.delay_us(dev->ops.ctx, us); }
static void CmSync(void *ctx) { UNREFERENCED_PARAMETER(ctx); KeMemoryBarrier(); }
static void CmLog(void *ctx, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
#ifdef OBTB_BRINGUP
    ObtbLogV((POBTB_DEVICE)ctx, fmt, ap);
#else
    UNREFERENCED_PARAMETER(ctx);
    vDbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, fmt, ap);
#endif
    va_end(ap);
}

/* the host's static data from this node's _DSD (the device tree's acio properties, as the monitor's en_host_static) */
static NTSTATUS HostStatic(POBTB_DEVICE dev)
{
    PUCHAR dsd = ExAllocatePool2(POOL_FLAG_NON_PAGED, OBTB_DSD_CAP, OBTB_TAG);
    struct obcm_host_static *hs = &dev->hs;
    const uint8_t *b;
    uint32_t len, i;
    uint64_t v;
    unsigned n = 0;
    ULONG got;
    NTSTATUS st = STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(hs, sizeof *hs);
    if (!dsd)
        return STATUS_INSUFFICIENT_RESOURCES;
    got = ObtbEvalDsd(dev, dsd, OBTB_DSD_CAP);
    if (got && obtb_dsd_ints(dsd, got, "portmap", dev->hs_portmap, OBCM_ENUM_MAX_ADAPTERS - 1, &n) == 0 && n && obtb_dsd_int(dsd, got, "vid-did", &v) == 0) {
        hs->portmap = dev->hs_portmap;
        hs->nports = n;
        hs->vid = (uint16_t)(v & 0xffff);
        hs->did = (uint16_t)((v >> 16) & 0xffff);
        if (obtb_dsd_buf(dsd, got, "port-defaults", &b, &len) == 0 && len == 4 * n) {
            for (i = 0; i < n; i++)
                dev->hs_defaults[i] = (uint32_t)b[4 * i] | (uint32_t)b[4 * i + 1] << 8 | (uint32_t)b[4 * i + 2] << 16 | (uint32_t)b[4 * i + 3] << 24;
            hs->port_defaults = dev->hs_defaults;
        }
        if (obtb_dsd_int(dsd, got, "spec-version", &v) == 0)
            hs->spec_version = (uint32_t)v;
        if (obtb_dsd_int(dsd, got, "link-width-default", &v) == 0)
            hs->link_width_default = (uint32_t)v;
        if (obtb_dsd_int(dsd, got, "link-speed-default", &v) == 0)
            hs->link_speed_default = (uint32_t)v;
        if (obtb_dsd_buf(dsd, got, "thunderbolt-drom", &b, &len) == 0 && len && len <= OBCM_DROM_MAX) {
            RtlCopyMemory(dev->hs_drom, b, len);
            hs->drom = dev->hs_drom;
            hs->drom_len = len;
        }
        st = STATUS_SUCCESS;
    }
    ExFreePoolWithTag(dsd, OBTB_TAG);
    LOG("enum host static: nports=%u vid=%04x did=%04x spec=0x%x lw=0x%x ls=0x%x defaults=%d drom=%u", hs->nports, hs->vid, hs->did, hs->spec_version,
        hs->link_width_default, hs->link_speed_default, hs->port_defaults != NULL, (unsigned)hs->drom_len);
    return st;
}

#ifdef OBTB_USB3
/* The USB3 tunnel to the dock hub (plan P2c section 4, HW order of tb5-ud-3: `tb tun 2 2`, then `tb u3mux 2`): the paths and adapter enables
 * (core/obtb_u3.c), then obatc's PIPE mux, then the host USB3 adapter to U0. Not fatal for the bring-up: on any failure the pieces made so
 * far are undone and the line "TBV U3 FAIL" says where. */
static VOID Usb3Undo(POBTB_DEVICE dev)
{
    if (dev->u3_mux) {
        NTSTATUS ms = dev->atc.u3_mux(dev->atc.ctx, 0);

        LOG("u3: mux back = 0x%08x", ms);
        dev->u3_mux = FALSE;
    }
    if (dev->u3.t)
        LOG("u3: close r=%d", obtb_u3_close(&dev->cm, &dev->u3));
}

static VOID StepUsb3(POBTB_DEVICE dev)
{
    uint32_t cs4 = 0;
    NTSTATUS ms;
    int r;

    if (dev->atc.version < 4 || !dev->atc.u3_mux) {
        LOG("step=usb3 skipped: obatc interface version %lu has no u3_mux", dev->atc.version);
        return;
    }
    r = obtb_u3_open(&dev->cm, dev->enm, dev->tun, &dev->u3);
    if (r) {
        LOG("TBV U3 FAIL stage=tunnel r=%d", r);
        Usb3Undo(dev);
        return;
    }
    dev->u3_mux = TRUE;
    ms = dev->atc.u3_mux(dev->atc.ctx, 1);
    if (!NT_SUCCESS(ms)) {
        LOG("TBV U3 FAIL stage=mux status=0x%08x", ms);
        Usb3Undo(dev);
        return;
    }
    r = obtb_u3_wait_u0(&dev->cm, &dev->u3, OBTB_U3_U0_US, &cs4);
    LOG("step=usb3 host usb3 adapter cs4=0x%08x r=%d", cs4, r);
    if (r) {
        LOG("TBV U3 FAIL stage=u0 cs4=0x%08x", cs4);
        Usb3Undo(dev);
        return;
    }
    LOG("TBV U3 PASS tunnel+mux+u0 host_cs4=0x%08x", cs4);
}
#else
static VOID StepUsb3(POBTB_DEVICE dev) { UNREFERENCED_PARAMETER(dev); }
#endif

#ifdef OBTB_DP
/* ---- W2: the DP tunnels (core/obtb_dp.c) bound to EL2 display pipes. Not fatal for the bring-up: a failure is undone and logged ("TBV DPTUN FAIL" from the
 * core, "TBV DPX TUNNEL ... rc=" here). Order after the macOS openTunnel -> initDPTunnel: DP_CLK SET (pclk 1, rate 0: informational in W2), then DPX_TUNNEL up.
 * k must be 0 and FWD stays off in W2 (EL2 refuses the rest): a tunnel on another DP-IN is closed again and the line says why. No wait here but the bounded
 * polls of the core and the retry policy of obtb_el2.c. NOT BUILT OR RUN on hardware at the time of writing. ---- */
#define OBTB_DP_RATE_NONE 0u
#define OBTB_DP_MAX_DEFAULT OBTB_DP_MAX_TUNNELS_DEFAULT /* 2: both XDR of the dock; without a dock or with one XDR the scan binds what exists (obtb_dp_limit) */

#ifdef OBTB_BRINGUP
static VOID ObtbDcpxProbe(POBTB_DEVICE dev);
#endif

static VOID DpClk(POBTB_DEVICE dev, unsigned k)
{
    unsigned pclk = k + 1u; /* the pixel clock of dpin k */
    uint64_t r[3] = {0, 0, 0};
    enum obtb_el2_out o;

    o = obtb_el2_dpclk(&dev->el2, dev->port, OBTB_EL2_DPCLK_QUERY, 0, 0, r);
    LOG("TBV DPCLK QUERY port=%lu rc=%s ps=0x%08lx src=0x%08lx cfg=0x%llx sta=0x%llx", dev->port, obtb_el2_out_name(o), (ULONG)r[0], (ULONG)(r[0] >> 32), r[1], r[2]);
    o = obtb_el2_dpclk(&dev->el2, dev->port, OBTB_EL2_DPCLK_SET, pclk, OBTB_DP_RATE_NONE, r);
    LOG("TBV DPCLK SET port=%lu pclk=%u rate=%u rc=%s x1=0x%llx", dev->port, pclk, OBTB_DP_RATE_NONE, obtb_el2_out_name(o), r[0]);
}

#ifdef OBTB_DPFWD
/* ---- W2b (OBTB_DPFWD): forwarded DP port calls. Needs the DP event line (32 interrupts, OPENBOOT_ACPI_TB_DP firmware) and the `dp-regs` _DSD buffer.
 * Order after the macOS openTunnel -> initDPTunnel: DP_CLK QUERY (the ATC power gate), S9 (obtb_dpl_s9: acquire, W1C, pclk gate), DPX_TUNNEL up with the FWD flag.
 * From then on EL2 pushes the DCP's Activate / Deactivate / WillChange / DidChange / SetLinkRate to its queue and raises the DP line; the ISR acks it (obtb_irq.c),
 * the worker (ObtbDpWork, PASSIVE_LEVEL) runs GET -> obtb_dpl_call -> REPLY until the queue is empty. No timer, no poll: the line is the only wake-up. The waits
 * inside obtb_dpl (dpin ACK, 1 s ceiling; the dpxbar readiness bit, 20 ms ceiling) are the only others. NOT RUN on hardware at the time of writing. ---- */
static ULONGLONG DpfNowUs(POBTB_DEVICE dev)
{
    return dev->el2.now_ns ? dev->el2.now_ns(dev->el2.ctx) / 1000 : KeQueryInterruptTime() / 10;
}

static uint64_t DpfNowCb(void *ctx)
{
    return DpfNowUs((POBTB_DEVICE)ctx);
}

static int DpfClkCb(void *ctx, unsigned op, unsigned pclk, unsigned rate, uint64_t r[3])
{
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;
    enum obtb_el2_out o = obtb_el2_dpclk(&dev->el2, dev->port, op, pclk, rate, r);

    if (op == OBTB_EL2_DPCLK_QUERY)
        LOG("TBV DPCLK QUERY port=%lu rc=%s ps=0x%08lx src=0x%08lx cfg=0x%llx sta=0x%llx", dev->port, obtb_el2_out_name(o), (ULONG)r[0], (ULONG)(r[0] >> 32), r[1], r[2]);
    else
        LOG("TBV DPCLK SET port=%lu pclk=%u rate=%u rc=%s x1=0x%llx", dev->port, pclk, rate, obtb_el2_out_name(o), r[0]);
    return o != OBTB_EL2_OK;
}

static const char *DpfCallName(unsigned id)
{
    switch (id) {
    case OBTB_DPL_PC_ACTIVATE: return "Activate";
    case OBTB_DPL_PC_DEACTIVATE: return "Deactivate";
    case OBTB_DPL_PC_WILL_CHANGE: return "WillChange";
    case OBTB_DPL_PC_DID_CHANGE: return "DidChange";
    case OBTB_DPL_PC_SET_RATE: return "SetLinkRate";
    default: return "other";
    }
}

/* one 16 KiB window of dp-regs; already mapped = fine */
static BOOLEAN DpfMap(POBTB_DEVICE dev, unsigned idx, uint64_t pa)
{
    struct obtb_map *m = &dev->dpf.map[idx];
    PHYSICAL_ADDRESS a;

    if (m->va)
        return m->pa == pa;
    a.QuadPart = (LONGLONG)pa;
    m->va = MmMapIoSpaceEx(a, OBTB_DPF_MAP_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!m->va)
        return FALSE;
    m->pa = pa;
    m->len = OBTB_DPF_MAP_LEN;
    return TRUE;
}

static VOID DpfUnmap(POBTB_DEVICE dev, unsigned idx)
{
    struct obtb_map *m = &dev->dpf.map[idx];

    if (m->va)
        MmUnmapIoSpace((PVOID)m->va, m->len);
    RtlZeroMemory(m, sizeof *m);
}

/* the dpin k window of a tunnel that is going away, and the dpxbar window when no forwarded tunnel is left (callers cleared f->fwd first) */
static VOID DpfRelease(POBTB_DEVICE dev, unsigned k)
{
    unsigned s;
    BOOLEAN keep_k = FALSE, keep_x = FALSE;

    for (s = 0; s < OBTB_DP_MAX; s++) {
        if (dev->dpf.s[s].fwd) {
            keep_x = TRUE;
            keep_k = keep_k || dev->dpf.s[s].k == k;
        }
    }
    if (!keep_k)
        DpfUnmap(dev, 1 + k);
    if (!keep_x)
        DpfUnmap(dev, 0);
}

VOID ObtbDpFwdUnmap(POBTB_DEVICE dev)
{
    for (unsigned i = 0; i < OBTB_DPF_NMAP; i++)
        DpfUnmap(dev, i);
}

VOID ObtbDpFwdReset(POBTB_DEVICE dev)
{
    RtlZeroMemory(dev->dpf.s, sizeof dev->dpf.s);
}

/* PrepareHardware: `dp-regs` = a Buffer of 40 bytes, five little-endian QWORDs (dpxbar, dpin0..3; TbAcpi.asl) */
VOID ObtbDpfDsd(POBTB_DEVICE dev, const UCHAR *dsd, ULONG got)
{
    const uint8_t *b = NULL;
    uint32_t len = 0;
    unsigned i, j;

    dev->dpf.active = FALSE;
    if (!dev->dpf.line)
        return;
    if (!got || obtb_dsd_buf(dsd, got, "dp-regs", &b, &len) != 0 || len != 8u * OBTB_DPL_NREGS) {
        LOG("dp: dp-regs missing or not %u bytes (len=%lu), forwarding off", 8u * OBTB_DPL_NREGS, (ULONG)len);
        return;
    }
    for (i = 0; i < OBTB_DPL_NREGS; i++) {
        uint64_t v = 0;

        for (j = 0; j < 8; j++)
            v |= (uint64_t)b[8 * i + j] << (8 * j);
        dev->dpf.regs[i] = v;
    }
    /* validate before anything is mapped: port 2 or 3 and the exact dp_seq table addresses (obtb_dpl_init checks them again) */
    if (dev->port != 2 && dev->port != 3) {
        LOG("dp: port %lu is not 2 or 3, forwarding off", dev->port);
        return;
    }
    {
        unsigned atc = (unsigned)dev->port - 1;
        BOOLEAN ok = dev->dpf.regs[0] == tb_dp_dpxbar_pa(atc);

        for (i = 0; i < TB_DP_NDPIN; i++)
            ok = ok && dev->dpf.regs[1 + i] == tb_dp_dpin_pa(atc, i);
        if (!ok) {
            LOG("dp: dp-regs are not the dp_seq table of port %lu (xbar=0x%llx), forwarding off", dev->port, dev->dpf.regs[0]);
            return;
        }
    }
    dev->dpf.active = TRUE;
    LOG("dp: dp-regs xbar=0x%llx dpin0=0x%llx dpin1=0x%llx", dev->dpf.regs[0], dev->dpf.regs[1], dev->dpf.regs[2]);
    LOG("dp: dp-regs dpin2=0x%llx dpin3=0x%llx, forwarding on", dev->dpf.regs[3], dev->dpf.regs[4]);
}

static struct obtb_dpf_tun *DpfFind(POBTB_DEVICE dev, unsigned d)
{
    for (unsigned s = 0; s < OBTB_DP_MAX; s++)
        if (dev->dpf.s[s].fwd && dev->dpf.s[s].display == d)
            return &dev->dpf.s[s];
    return NULL;
}

/* the link stage of display d (PROBE x1 bits 8..11); 0 or the PROBE status */
static int DpfStage(POBTB_DEVICE dev, unsigned d, unsigned *stage, uint64_t *x1out)
{
    uint64_t x1 = 0;
    int st = obtb_el2_dpx_probe(&dev->el2, d, &x1, NULL, NULL);

    if (st != OBTB_EL2_DPX_OK)
        return st;
    *stage = (unsigned)((x1 >> OBTB_EL2_DPX_PROBE_STAGE_SHIFT) & 0xfu);
    if (x1out)
        *x1out = x1;
    return 0;
}

static VOID DpfProbe(POBTB_DEVICE dev, struct obtb_dpf_tun *f)
{
    unsigned st = 0;
    uint64_t x1 = 0;

    if (DpfStage(dev, f->display, &st, &x1) != 0 || st == f->stage)
        return;
    LOG("TBV DPX STAGE d=%u %u -> %u (probe x1=0x%llx)", f->display, f->stage, st, x1);
    f->stage = st;
    if (st == OBTB_EL2_DPX_LK_LINKED && !f->pass_logged) {
        f->pass_logged = TRUE;
        LOG("TBV DPX LINK PASS d=%u port=%lu stage=linked rate=0x%x calls=%lu", f->display, dev->port, f->dpl.rate, f->calls);
    } else if (st == OBTB_EL2_DPX_LK_FAILED) {
        LOG("TBV DPX LINK FAIL d=%u port=%lu stage=failed calls=%lu probe x1=0x%llx", f->display, dev->port, f->calls, x1);
    }
}

/* every queued call of the display, oldest first: GET -> obtb_dpl_call -> REPLY */
static VOID DpfServe(POBTB_DEVICE dev, struct obtb_dpf_tun *f)
{
    unsigned n;

    for (n = 0; n < OBTB_DPF_DRAIN_MAX; n++) {
        unsigned tag = 0, id = 0;
        uint64_t value = 0, drive = 0, ans = 0;
        ULONGLONG t0 = DpfNowUs(dev);
        int g = obtb_el2_dpx_get(&dev->el2, f->display, &tag, &id, &value, &drive), hw = 0, crc, st;

        if (g < 0) {
            LOG("TBV DPX GET d=%u failed st=%d", f->display, g);
            break;
        }
        if (!g)
            break;
        crc = obtb_dpl_call(&f->dpl, id, value, drive, &ans, &hw);
        st = obtb_el2_dpx_reply(&dev->el2, f->display, tag, (unsigned)crc, ans);
        f->calls++;
        if (id == OBTB_DPL_PC_DEACTIVATE && crc == 0 && f->down_asked)
            f->deacts++;
        LOG("TBV DPX CALL d=%u id=%u %s rc=%d hw=%d value=0x%llx us=%llu%s", f->display, id, DpfCallName(id), crc, hw, value, (ULONGLONG)(DpfNowUs(dev) - t0),
            st == OBTB_EL2_DPX_OK ? "" : " REPLY-FAILED");
        if (st != OBTB_EL2_DPX_OK)
            LOG("TBV DPX REPLY d=%u tag=%u st=%d", f->display, tag, st);
    }
    if (n == OBTB_DPF_DRAIN_MAX) { /* more may be queued: serve on the next turn (the event stays signalled) */
        WdfInterruptAcquireLock(dev->dpf.intr); /* the ISR's lock: ev_mask is shared with it */
        dev->dpf.ev_mask |= (LONG)(1u << f->display);
        WdfInterruptReleaseLock(dev->dpf.intr);
        KeSetEvent(&dev->dpf.ev, IO_NO_INCREMENT, FALSE);
    }
    DpfProbe(dev, f);
}

VOID ObtbDpWork(POBTB_DEVICE dev)
{
    LONG mask, err = dev->dpf.isr_err;
    unsigned s;

    if (!dev->dpf.intr) /* 31 interrupts: no DP line, dpf is zeroed */
        return;
    WdfInterruptAcquireLock(dev->dpf.intr); /* the ISR's lock: take and clear the mask between two ISRs */
    mask = dev->dpf.ev_mask;
    dev->dpf.ev_mask = 0;
    WdfInterruptReleaseLock(dev->dpf.intr);

    if (err != dev->dpf.isr_err_seen) {
        dev->dpf.isr_err_seen = err;
        LOG("TBV DPX EV ACK failed: %ld errors so far, last status %ld (the DP line may stay high)", err, dev->dpf.isr_st);
    }
    for (s = 0; s < OBTB_DP_MAX; s++) {
        struct obtb_dpf_tun *f = &dev->dpf.s[s];

        if (f->fwd && ((unsigned)mask & (1u << f->display)))
            DpfServe(dev, f);
    }
}

/* DPX_TUNNEL is down: keep serving the DP line until the link is idle (the DCP's displayRelease / hpd 0 / forwarded Deactivate happen under EL2's release
 * window: 2 x DCPX_LINK_POST_US + DCPX_LINK_DEACT_US = 6 s), with OBTB_DPF_IDLE_CEIL_US (6.5 s) as the failure bound; then the HW side: obtb_dpl_down, unmap. */
static VOID DpfFinish(POBTB_DEVICE dev, struct obtb_dpf_tun *f, unsigned d, int rc)
{
    ULONGLONG t0 = DpfNowUs(dev), end = t0 + OBTB_DPF_IDLE_CEIL_US;
    unsigned idle = 0, slot = (unsigned)(f - dev->dpf.s), k = f->k;
    int hw;

    f->down_asked = TRUE;
    if (rc == OBTB_EL2_DPX_OK) {
        for (;;) {
            unsigned st = 0;
            ULONGLONG now;
            LARGE_INTEGER to;

            ObtbDpWork(dev);
            DpfServe(dev, f);
            if (DpfStage(dev, d, &st, NULL) == 0 && (st == OBTB_EL2_DPX_LK_IDLE || st == OBTB_EL2_DPX_LK_FAILED)) {
                idle = 1;
                break;
            }
            now = DpfNowUs(dev);
            if (now >= end)
                break;
            to.QuadPart = -(LONGLONG)(end - now) * 10;
            (void)KeWaitForSingleObject(&dev->dpf.ev, Executive, KernelMode, FALSE, &to); /* the DP line wakes it; the timeout is the failure bound */
        }
    }
    LOG("TBV DPX TUNNEL down d=%u rc=%d idle=%u deact=%lu calls=%lu us=%llu", d, rc, idle, f->deacts, f->calls, (ULONGLONG)(DpfNowUs(dev) - t0));
    hw = obtb_dpl_down(&f->dpl);
    LOG("TBV DPX HWDOWN d=%u rc=%d use=%u", d, hw, f->dpl.dpin.tunnel_use);
    f->fwd = FALSE;
    DpfRelease(dev, k);
    if (dev->dp.tun[slot].display == d)
        dev->dp.tun[slot].display = 0;
    f->display = 0;
}

/* a forwarded bind; FALSE = not applicable (no forwarding on this device, or a DP-IN EL2 does not bind): the W2 bind follows */
static BOOLEAN DpfBind(POBTB_DEVICE dev, unsigned slot)
{
    struct obtb_dp_tun *t = &dev->dp.tun[slot];
    struct obtb_dpf_tun *f = &dev->dpf.s[slot];
    struct obtb_dpl_s9 s9;
    unsigned d = 0, stage = 0;
    uint64_t word = 0;
    int rc, hw;

    if (!dev->dpf.active)
        return FALSE;
    if (t->k > 1) {
        LOG("TBV DPX S9 skipped port=%lu dpin=%u: EL2 binds DP-IN 0 and 1 only, no forwarding for this tunnel", dev->port, t->k);
        return FALSE;
    }
    RtlZeroMemory(f, sizeof *f);
    dev->dpf.cb.ctx = dev;
    dev->dpf.cb.dpclk = DpfClkCb;
    dev->dpf.cb.now_us = DpfNowCb;
    if (!DpfMap(dev, 0, dev->dpf.regs[0]) || !DpfMap(dev, 1 + t->k, dev->dpf.regs[1 + t->k])) {
        LOG("TBV DPX S9 FAIL port=%lu dpin=%u stage=map: the dp-regs windows could not be mapped", dev->port, t->k);
        goto fail;
    }
    hw = obtb_dpl_init(&f->dpl, &dev->ops, &dev->dpf.cb, (unsigned)dev->port, t->k, 0, dev->dpf.regs, 1); /* ufp is set after the bind (display - 1) */
    if (hw) {
        LOG("TBV DPX S9 FAIL port=%lu dpin=%u stage=init rc=%d (a dp-regs address is not the table's, or a bad port)", dev->port, t->k, hw);
        goto fail;
    }
    hw = obtb_dpl_ps_gate(&f->dpl);
    if (hw) {
        LOG("TBV DPX S9 FAIL port=%lu dpin=%u stage=psgate rc=%d: DP_CLK QUERY did not answer ok", dev->port, t->k, hw);
        goto fail;
    }
    hw = obtb_dpl_s9(&f->dpl, &s9);
    LOG("TBV DPX S9 port=%lu dpin=%u hpd=%u irq04=0x%08x use=%u ps=0x%llx rc=%d", dev->port, t->k, (s9.hpd00 >> 2) & 1u, s9.irq04, s9.use, s9.ps, hw);
    if (hw)
        goto fail;
    rc = obtb_el2_dpx_tunnel(&dev->el2, (unsigned)dev->port, t->k, 1, 0, OBTB_EL2_DPX_TUN_FLAG_FWD, ((uint64_t)dev->port << 32) | slot, &d, &stage, &word);
    LOG("TBV DPX TUNNEL up port=%lu dpin=%u in=a%u out=%llx:a%u flags=fwd d=%u rc=%d stage=%u word=0x%llx", dev->port, t->k, t->dpin, t->out_route, t->out_adp, d,
        rc, stage, word);
    if (rc == OBTB_EL2_DPX_OK && d >= 1 && d <= OBTB_DP_MAX) {
        f->fwd = TRUE;
        f->display = d;
        f->k = t->k;
        f->stage = stage;
        f->dpl.ufp = 2u * t->k; /* the mux selector is the dispext of the DCP core: dpin k -> dispext 2k (macOS H0: atc1-dpin0 -> dispext0, dpin1 -> dispext2; PROVEN for k 0 / 1); the display number d is the guest's */
        t->display = d;
        return TRUE;
    }
    LOG("TBV DPX TUNNEL up refused rc=%d: S9 released, the tunnel in=a%u is closed again", rc, t->dpin);
    hw = obtb_dpl_down(&f->dpl);
    LOG("TBV DPX HWDOWN d=0 rc=%d use=%u", hw, f->dpl.dpin.tunnel_use);
fail:
    f->fwd = FALSE;
    DpfRelease(dev, t->k);
    obtb_dp_close(&dev->cm, &dev->dp, slot);
    return TRUE;
}
#endif

static VOID DpBind(POBTB_DEVICE dev, unsigned slot)
{
    struct obtb_dp_tun *t = &dev->dp.tun[slot];
    unsigned d = 0, stage = 0;
    uint64_t word = 0;
    int rc;

#ifdef OBTB_DPFWD
    if (DpfBind(dev, slot))
        return;
#endif
    DpClk(dev, t->k); /* a failure is logged and does not stop the bind */
    rc = obtb_el2_dpx_tunnel(&dev->el2, (unsigned)dev->port, t->k, 1, 0, 0, ((uint64_t)dev->port << 32) | slot, &d, &stage, &word);
    LOG("TBV DPX TUNNEL up port=%lu dpin=%u in=a%u out=%llx:a%u d=%u rc=%d stage=%u word=0x%llx", dev->port, t->k, t->dpin, t->out_route, t->out_adp, d, rc, stage, word);
    if (rc == OBTB_EL2_DPX_OK && d >= 1 && d <= OBTB_DP_MAX) {
        t->display = d;
        return;
    }
    LOG("TBV DPX TUNNEL up refused rc=%d: the tunnel in=a%u is closed again", rc, t->dpin);
    obtb_dp_close(&dev->cm, &dev->dp, slot);
}

VOID ObtbDpScan(POBTB_DEVICE dev)
{
    unsigned free_pipes = 0, used = 0, max, limit, s;
    int rc;

    if (!dev->enm || !dev->tun)
        return;
    if (LabFlag(L"LabNoDp")) {
        LOG("step=dp skipped (lab switch LabNoDp)%s", "");
        return;
    }
    if (dev->dp.t != dev->tun)
        obtb_dp_init(&dev->dp, dev->tun);
    rc = obtb_el2_dpx_free_pipes(&dev->el2, &free_pipes);
    if (rc != OBTB_EL2_DPX_OK || !free_pipes) {
        LOG("TBV DPTUN SKIP %s (free=%u rc=%d)", rc != OBTB_EL2_DPX_OK ? "no display service" : "no free display pipe", free_pipes, rc);
        return;
    }
#ifdef OBTB_BRINGUP
    max = ObtbLabValue(L"DpMaxTunnels", OBTB_DP_MAX_DEFAULT);
#else
    max = OBTB_DP_MAX_DEFAULT;
#endif
    for (s = 0; s < OBTB_DP_MAX; s++)
        used += dev->dp.tun[s].used != 0;
    limit = obtb_dp_limit(used, free_pipes, max);
    LOG("step=dp scan free=%u max=%u used=%u limit=%u", free_pipes, max, used, limit);
    (void)obtb_dp_scan(&dev->cm, dev->enm, &dev->dp, limit);
    for (s = 0; s < OBTB_DP_MAX; s++) {
        if (dev->dp.tun[s].used && !dev->dp.tun[s].display)
            DpBind(dev, s);
    }
#ifdef OBTB_BRINGUP
    ObtbDcpxProbe(dev);
#endif
#ifdef OBTB_DPFWD
    if (dev->dpf.active)
        ObtbDpWork(dev); /* a call may be queued already; with 31 interrupts dpf is zeroed (no interrupt object) */
#endif
}

VOID ObtbDpDown(POBTB_DEVICE dev, unsigned displays)
{
    unsigned d;
    int rc;

    for (d = 1; d <= OBTB_DP_MAX; d++) {
        if (!(displays & (1u << d)))
            continue;
        rc = obtb_el2_dpx_tunnel(&dev->el2, (unsigned)dev->port, 0, 0, d, 0, 0, NULL, NULL, NULL); /* W2: k is 0 for every bound tunnel */
#ifdef OBTB_DPFWD
        {
            struct obtb_dpf_tun *f = DpfFind(dev, d);

            if (f) { /* a forwarded tunnel: served until the link is idle (ceiling), then the HW side goes */
                DpfFinish(dev, f, d, rc);
                continue;
            }
        }
#endif
        LOG("TBV DPX TUNNEL down d=%u rc=%d", d, rc);
    }
}

/* the teardown: every bound tunnel is sent down and closed, before the USB3 side goes */
static VOID DpUndo(POBTB_DEVICE dev)
{
    unsigned s;

    for (s = 0; s < OBTB_DP_MAX; s++) {
        struct obtb_dp_tun *t = &dev->dp.tun[s];

        if (!t->used)
            continue;
        if (t->display)
            ObtbDpDown(dev, 1u << t->display);
        LOG("dp: close slot=%u r=%d", s, obtb_dp_close(&dev->cm, &dev->dp, s));
    }
}

#ifdef OBTB_DPFWD
VOID ObtbDpFwdStop(POBTB_DEVICE dev)
{
    for (unsigned s = 0; s < OBTB_DP_MAX; s++) {
        struct obtb_dpf_tun *f = &dev->dpf.s[s];

        if (f->fwd)
            ObtbDpDown(dev, 1u << f->display); /* DPX_TUNNEL down, served until idle (ceiling), HW released and unmapped; the slot's display is cleared */
    }
}
#endif
#else
#define ObtbDpScan(dev) ((void)(dev))
#define DpUndo(dev) ((void)(dev))
#endif

#ifdef OBTB_PCIE
/* ---- P2c step (a): the PCIe tunnel to the dock, the root complex of port 2, and the reveal of PCI1 (plan 5.1, 5.7). Not fatal for the bring-up: on any
 * failure what was made is undone and "TBV PCIE FAIL" says where. Needs OBTB_USB3's enumeration (dev->enm) and the page-0 row (TBN1 only). ---- */
#define OBTB_ECAM_BYTES 0x200000u        /* buses 0 and 1 */
#define OBTB_DART_DEADLINE_US 2000000u   /* TB_DART INSTALL: work-sliced, ~26 calls of 40 accesses */
#define OBTB_RC_DEADLINE_US 50000u       /* TB_RC gate: the PMGR settle, as the PS group */
#define OBTB_PCIE_GONE_US 2000000u       /* RCON(0): the OS removes the bridge's devices; ceiling = failure bound */

static uint32_t RcP0Rd(void *ctx, uint32_t off) { POBTB_DEVICE dev = (POBTB_DEVICE)ctx; return Rd(dev, RowPa(dev, OBTB_ROW_P0) + off); }
static void RcP0Wr(void *ctx, uint32_t off, uint32_t v) { POBTB_DEVICE dev = (POBTB_DEVICE)ctx; Wr(dev, RowPa(dev, OBTB_ROW_P0) + off, v); }
static uint32_t RcRpRd(void *ctx, uint32_t off) { POBTB_DEVICE dev = (POBTB_DEVICE)ctx; return READ_REGISTER_ULONG((volatile ULONG *)(dev->ecam + off)); }
static void RcRpWr(void *ctx, uint32_t off, uint32_t v) { POBTB_DEVICE dev = (POBTB_DEVICE)ctx; WRITE_REGISTER_ULONG((volatile ULONG *)(dev->ecam + off), v); }
static uint32_t RcCfgId(void *ctx, unsigned bus, unsigned devno)
{
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;

    return READ_REGISTER_ULONG((volatile ULONG *)(dev->ecam + ((ULONG)bus << 20) + ((ULONG)devno << 15)));
}
static int RcEl2Rc(void *ctx, unsigned op, unsigned arg)
{
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o = obtb_el2_until_same(&dev->el2r, op, arg, 0, OBTB_RC_DEADLINE_US, &r);

    LOG("step=rc TB_RC op %u arg %u %s st=%lld x1=0x%llx x2=%llu calls=%lu pending=%lu hvc_ns_max=%llu el2_ticks_max=%llu", op, arg, obtb_el2_out_name(o), r.st, r.x1,
        r.x2, dev->el2r.calls, dev->el2r.pending, dev->el2r.hvc_ns_max, dev->el2r.el2_ticks_max);
    return o == OBTB_EL2_OK ? 0 : (int)o + 1;
}
static int RcEl2Dart(void *ctx, unsigned op)
{
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o = obtb_el2_until_same(&dev->el2d, op, 0, OBTB_EL2_STALL_US, OBTB_DART_DEADLINE_US, &r);

    LOG("step=rc TB_DART op %u %s st=%lld x1=0x%llx calls=%lu pending=%lu hvc_ns_max=%llu el2_ticks_max=%llu", op, obtb_el2_out_name(o), r.st, r.x1, dev->el2d.calls,
        dev->el2d.pending, dev->el2d.hvc_ns_max, dev->el2d.el2_ticks_max);
    return o == OBTB_EL2_OK ? 0 : (int)o + 1;
}

/* the ACPI method evaluations of the PCIe reveal go as plain IRPs to the PDO (ACPI's own device object, referenced by the device structure): they work in every
 * power state of this device and after its WDFDEVICE is deleted, which the deferred teardown needs (a WDF target would die with the device) */
static NTSTATUS AcpiIoctl(POBTB_DEVICE dev, ULONG code, PVOID in, ULONG inlen, PVOID out, ULONG outlen, PULONG_PTR got)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS st;

    *got = 0;
    if (!dev->pdo)
        return STATUS_INVALID_DEVICE_STATE;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    RtlZeroMemory(&iosb, sizeof iosb);
    irp = IoBuildDeviceIoControlRequest(code, dev->pdo, in, inlen, out, outlen, FALSE, &ev, &iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    st = IoCallDriver(dev->pdo, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    *got = iosb.Information;
    return st;
}

/* TBN1.RCON(arg) / RCST through the ACPI method evaluation of this device; returns the integer the method returned, or ~0 on a failed evaluation */
static ULONG RcAcpiInt(POBTB_DEVICE dev, ULONG name, BOOLEAN has_arg, ULONG arg)
{
    ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER in;
    UCHAR outb[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + 16];
    ACPI_EVAL_OUTPUT_BUFFER *out = (ACPI_EVAL_OUTPUT_BUFFER *)outb;
    ULONG_PTR got = 0;
    NTSTATUS st;

    RtlZeroMemory(&in, sizeof in);
    RtlZeroMemory(outb, sizeof outb);
    in.Signature = ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE;
    in.MethodNameAsUlong = name;
    in.IntegerArgument = has_arg ? arg : 0;
    if (!has_arg) {
        ACPI_EVAL_INPUT_BUFFER in0;

        RtlZeroMemory(&in0, sizeof in0);
        in0.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
        in0.MethodNameAsUlong = name;
        st = AcpiIoctl(dev, IOCTL_ACPI_EVAL_METHOD, &in0, sizeof in0, outb, sizeof outb, &got);
    } else {
        st = AcpiIoctl(dev, IOCTL_ACPI_EVAL_METHOD, &in, sizeof in, outb, sizeof outb, &got);
    }
    if (!NT_SUCCESS(st) || out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || out->Count < 1 || out->Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER) {
        LOG("step=rc acpi %c%c%c%c: st=0x%08x got=%lu", (char)(name & 0xff), (char)((name >> 8) & 0xff), (char)((name >> 16) & 0xff), (char)((name >> 24) & 0xff), st, (ULONG)got);
        return 0xffffffffu;
    }
    return out->Argument[0].Argument;
}
#define OBTB_NAME_RCON 'NOCR'
#define OBTB_NAME_RCST 'TSCR'

/* GUID_ACPI_INTERFACE_STANDARD2 (wdmguid.h of the EWDK: {E8695F63-1831-4870-A8CF-9C2F03F9DCB5}) */
static const GUID ObtbGuidAcpi2 = {0xe8695f63, 0x1831, 0x4870, {0xa8, 0xcf, 0x9c, 0x2f, 0x03, 0xf9, 0xdc, 0xb5}};
#define OBTB_ACPI_NOTIFY_EJECTED 0x80u /* TbAcpi.asl: PCI1._EJ0 / PCI2._EJ0 notify their TBN node with this code after clearing RCP */

/* the ACPI device notification of this node (PASSIVE_LEVEL): the OS removed the dock's PCIe devices and ran _EJ0 */
static VOID ObtbAcpiNotify(PVOID ctx, ULONG code)
{
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;

    if (code == OBTB_ACPI_NOTIFY_EJECTED)
        KeSetEvent(&dev->evw.eject_ev, IO_NO_INCREMENT, FALSE);
}

/* The eject completes through the ACPI driver of this node: it tells us when _EJ0 ran, so the teardown waits for that and not for a clock. Registered by the
 * event worker's start; released when the teardown that owes an eject wait is over (ObtbBringDown, the deferred teardown), or at once when the worker could not start. */
VOID ObtbAcpiNotifyRegister(POBTB_DEVICE dev)
{
    NTSTATUS st;

    if (dev->evw.acpi_reg)
        return;
    RtlZeroMemory(&dev->evw.acpi_ifc, sizeof dev->evw.acpi_ifc);
    st = WdfFdoQueryForInterface(dev->wdf, &ObtbGuidAcpi2, (PINTERFACE)&dev->evw.acpi_ifc, sizeof dev->evw.acpi_ifc, 1, NULL);
    if (NT_SUCCESS(st) && dev->evw.acpi_ifc.RegisterForDeviceNotifications)
        st = dev->evw.acpi_ifc.RegisterForDeviceNotifications(dev->evw.acpi_ifc.Context, ObtbAcpiNotify, dev);
    else if (NT_SUCCESS(st))
        st = STATUS_NOT_SUPPORTED;
    dev->evw.acpi_reg = NT_SUCCESS(st);
    LOG("ev: ACPI eject notification (code 0x%02x of this node) %s 0x%08x", OBTB_ACPI_NOTIFY_EJECTED, dev->evw.acpi_reg ? "registered" : "NOT registered", st);
}

VOID ObtbAcpiNotifyUnregister(POBTB_DEVICE dev)
{
    if (!dev->evw.acpi_reg)
        return;
    dev->evw.acpi_ifc.UnregisterForDeviceNotifications(dev->evw.acpi_ifc.Context);
    dev->evw.acpi_reg = FALSE;
    if (dev->evw.acpi_ifc.InterfaceDereference)
        dev->evw.acpi_ifc.InterfaceDereference(dev->evw.acpi_ifc.Context);
}

/* RCST == 0 (the OS removed the dock's PCIe devices and ran _EJ0), waited for on the ACPI eject notification of this node with `end` (KeQueryInterruptTime) as the
 * failure bound. RCST is read before the first wait (the eject may be done already) and after every wake, never on a clock. Without the notification (the
 * ACPI interface was not available) it is read once. The event is cleared by whoever sends the eject request (ObtbEjectRequest). Returns the last RCST.
 * stoppable (the event worker only): the stop of the worker also ends the wait (obtb_ev_eject_wait, R-UNPLUG): the removal that sets it is the PnP action the
 * eject is queued behind. *stopped says that the stop ended it. */
typedef struct _OBTB_EJW {
    POBTB_DEVICE dev;
    BOOLEAN stoppable;
    ULONG again; /* how often the request was repeated */
} OBTB_EJW;

static uint32_t EjwRevealed(void *ctx)
{
    return RcAcpiInt(((OBTB_EJW *)ctx)->dev, OBTB_NAME_RCST, FALSE, 0);
}

static uint64_t EjwNow(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    return KeQueryInterruptTime() / 10; /* 100 ns -> us */
}

static enum obtb_ev_wake EjwWait(void *ctx, uint64_t timeout_us)
{
    OBTB_EJW *j = (OBTB_EJW *)ctx;
    LARGE_INTEGER t;
    PVOID objs[2];
    ULONG n = 0;
    NTSTATUS st;

    t.QuadPart = -(LONGLONG)(timeout_us * 10u); /* the failure bound, relative; the wake is the notification or the stop */
    objs[n++] = &j->dev->evw.eject_ev;
    if (j->stoppable)
        objs[n++] = &j->dev->evw.stop_ev;
    st = KeWaitForMultipleObjects(n, objs, WaitAny, Executive, KernelMode, FALSE, &t, NULL);
    if (st == STATUS_TIMEOUT)
        return OBTB_EV_WAKE_TIMEOUT;
    return (j->stoppable && st == (NTSTATUS)(STATUS_WAIT_0 + 1)) ? OBTB_EV_WAKE_STOP : OBTB_EV_WAKE_EJECT;
}

/* RCON(0): the eject request. The notification event is cleared first: a signal of an earlier eject is not this one's. */
static ULONG EjectRequest(POBTB_DEVICE dev)
{
    KeClearEvent(&dev->evw.eject_ev);
    return RcAcpiInt(dev, OBTB_NAME_RCON, TRUE, 0);
}

static void EjwAgain(void *ctx)
{
    OBTB_EJW *j = (OBTB_EJW *)ctx;
    POBTB_DEVICE dev = j->dev;

    j->again++;
    LOG("ev: PCI%lu is still revealed, a program may hold a device of the dock: eject request %lu", dev->port - 1, j->again + 1);
    (void)EjectRequest(dev);
}

static ULONG WaitEjected(POBTB_DEVICE dev, ULONGLONG end, BOOLEAN stoppable, BOOLEAN *stopped)
{
    OBTB_EJW j = {dev, stoppable, 0};
    struct obtb_ev_eject_io io;
    int st = 0;
    ULONG v;

    io.ctx = &j;
    io.revealed = EjwRevealed;
    io.now_us = EjwNow;
    io.wait = EjwWait;
    io.armed = dev->evw.acpi_reg ? 1 : 0;
    io.again = stoppable ? EjwAgain : NULL; /* the event worker only: a removal of this device itself asks once */
    v = obtb_ev_eject_wait(&io, end / 10, &st);
    if (stopped)
        *stopped = st != 0;
    return v;
}

/* the page-0 trap counters of EL2 (TB_RC P0STAT): accesses accepted and refused by the allowlist, and the last refusal (offset, -rc) */
static VOID LogP0Stat(POBTB_DEVICE dev, const char *when)
{
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o;

    if (dev->el2r.fid != OBTB_EL2_FID_RC)
        return;
    o = obtb_el2_until_same(&dev->el2r, OBTB_EL2_RC_P0STAT, 0, 0, OBTB_EL2_PS_DEADLINE_US, &r);
    LOG("TBV P0STAT %s %s st=%lld ok=%llu refused=%llu last_off=0x%llx last_rc=%d", when, obtb_el2_out_name(o), r.st, r.x1, r.x2, r.x3 >> 32, -(int)(uint32_t)r.x3);
}

static VOID PcieUndo(POBTB_DEVICE dev)
{
    if (dev->pcie_shown) { /* RCON(0) is an eject request: the OS removes the devices, then _EJ0 clears RCP. Wait for that, never tear down under live devices */
        ULONGLONG end = KeQueryInterruptTime() + (ULONGLONG)OBTB_PCIE_GONE_US * 10;
        ULONG v;

        (void)EjectRequest(dev);
        v = WaitEjected(dev, end, FALSE, NULL);
        LOG("pcie: RCON(0) sent, PCI%lu revealed=%lu (0 = devices removed)", dev->port - 1, v);
        if (v != 0) {
            LOG("TBV PCIE DOWN FAIL stage=removal: the bridge is still revealed; root complex, DART and tunnel stay up (dma contained, never torn under live devices)%s", "");
            return;
        }
        dev->pcie_shown = FALSE;
    }
    if (dev->rc_up) {
        int r = obtb_rc_down(&dev->rc);

        LOG("pcie: obtb_rc_down r=%d", r);
        dev->rc_up = FALSE;
        LogP0Stat(dev, "teardown");
    }
    if (dev->pcie_tun) {
        LOG("pcie: close r=%d", obtb_pcie_close(&dev->cm, &dev->pcie));
        dev->pcie_tun = FALSE;
    }
}

/* the event loop: RCON(arg) (1 = reveal or bus check of PCI1, 0 = eject request); the method's answer, ~0 on a failed evaluation */
ULONG ObtbRcon(POBTB_DEVICE dev, ULONG arg)
{
    return RcAcpiInt(dev, OBTB_NAME_RCON, TRUE, arg);
}

/* the event loop's teardown (worker thread, not a PnP callback, so the eject can complete while it waits): RCON(0), then the real signal that the OS removed
 * PCI1's devices and ran _EJ0: the ACPI notification of this node (TbAcpi.asl, evw.eject_ev), with ceiling_us as the failure bound of the wait. RCST = 0 is
 * the state the notification announces; it is read before the first wait (the eject may be done already) and after every wake, never on a clock. Without the
 * notification (the ACPI interface was not available) RCST is read once. TRUE = hidden (pcie_shown cleared), FALSE = still revealed. */
BOOLEAN ObtbPciEject(POBTB_DEVICE dev, ULONG ceiling_us)
{
    ULONGLONG t0 = KeQueryInterruptTime(), end = t0 + (ULONGLONG)ceiling_us * 10;
    BOOLEAN stopped = FALSE;
    ULONG v;

    (void)EjectRequest(dev);
    v = WaitEjected(dev, end, TRUE, &stopped);
    LOG("ev: PCI%lu eject: revealed=%lu after %llu ms (0 = the dock's PCIe devices are gone; wait on the ACPI eject notification %s%s)", dev->port - 1, v,
        (KeQueryInterruptTime() - t0) / 10000, dev->evw.acpi_reg ? "armed" : "NOT armed: one look only",
        stopped ? "; ended by the stop of the worker: the platform's deferred teardown follows" : "");
    if (v == 0)
        dev->pcie_shown = FALSE;
    return v == 0;
}

static VOID StepPcie(POBTB_DEVICE dev)
{
    PUCHAR dsd;
    ULONG got;
    const uint8_t *b;
    uint32_t len;
    uint64_t ecam_pa = 0;
    PHYSICAL_ADDRESS pa;
    struct obtb_el2_res r = {0};
    enum obtb_el2_out o;
    int rc;
    ULONG shown;

    if (!obtb_port_lookup(dev->port) || !obtb_port_lookup(dev->port)->pcie || !dev->map[OBTB_ROW_P0].va) {
        LOG("step=pcie skipped: %s", !obtb_port_lookup(dev->port) || !obtb_port_lookup(dev->port)->pcie ? "no PCIe root service for this port" : "no page-0 row");
        return;
    }
    if (dev->pcie_shown || dev->rc_up)
        PcieUndo(dev); /* a second build (the tunnels were lost under a port that stays up): the old bridge and root complex go first */
    if (dev->pcie_shown || obtb_rc_renew(&dev->rc, &dev->rcio)) {
        LOG("TBV PCIE FAIL stage=renew: the old root complex is still up (gate=%d dart=%d port=%d msi=%d): kept for the teardown", dev->rc.gate, dev->rc.dart,
            dev->rc.port, dev->rc.msi);
        return;
    }
    dsd = ExAllocatePool2(POOL_FLAG_NON_PAGED, OBTB_DSD_CAP, OBTB_TAG);
    if (!dsd)
        return;
    got = ObtbEvalDsd(dev, dsd, OBTB_DSD_CAP);
    if (!got || obtb_dsd_buf(dsd, got, "rc-config-tunables", &b, &len) || obtb_rc_parse_tunables(b, len, dev->rc.cfg, OBTB_RC_MAX_TUN, &dev->rc.ncfg) ||
        obtb_dsd_buf(dsd, got, "rc-rp-tunables", &b, &len) || obtb_rc_parse_tunables(b, len, dev->rc.rp, OBTB_RC_MAX_TUN, &dev->rc.nrp) ||
        obtb_dsd_buf(dsd, got, "rc-ecam", &b, &len) || len != 8) {
        LOG("TBV PCIE FAIL stage=dsd (rc-config-tunables / rc-rp-tunables / rc-ecam)%s", "");
        ExFreePoolWithTag(dsd, OBTB_TAG);
        return;
    }
    ecam_pa = (uint64_t)b[0] | (uint64_t)b[1] << 8 | (uint64_t)b[2] << 16 | (uint64_t)b[3] << 24 | (uint64_t)b[4] << 32 | (uint64_t)b[5] << 40;
    ExFreePoolWithTag(dsd, OBTB_TAG);
    /* the EL2 clients: TB_DART and TB_RC must both be there and the root gate must be possible */
    dev->el2d = dev->el2;
    dev->el2r = dev->el2;
    dev->el2d.fid = OBTB_EL2_FID_DART;
    dev->el2r.fid = OBTB_EL2_FID_RC;
    dev->el2d.calls = dev->el2d.pending = dev->el2d.busy = 0; dev->el2d.el2_ticks_max = dev->el2d.hvc_ns_max = 0;
    dev->el2r.calls = dev->el2r.pending = dev->el2r.busy = 0; dev->el2r.el2_ticks_max = dev->el2r.hvc_ns_max = 0;
    o = obtb_el2_until_same(&dev->el2r, OBTB_EL2_RC_QUERY, 0, 0, OBTB_EL2_PS_DEADLINE_US, &r);
    LOG("step=pcie TB_RC query %s st=%lld state=0x%llx caps=0x%llx", obtb_el2_out_name(o), r.st, r.x1, r.x2);
    if (o != OBTB_EL2_OK || (r.x2 & 3u) != 3u) {
        LOG("TBV PCIE FAIL stage=el2-rc (no TB_RC with PCIE and MSI)%s", "");
        return;
    }
    o = obtb_el2_until_same(&dev->el2d, OBTB_EL2_DART_QUERY, 0, 0, OBTB_EL2_PS_DEADLINE_US, &r);
    LOG("step=pcie TB_DART query %s st=%lld caps=0x%llx", obtb_el2_out_name(o), r.st, r.x1);
    if (o != OBTB_EL2_OK || !(r.x1 & 1u)) {
        LOG("TBV PCIE FAIL stage=el2-dart (no TB_DART for apciec%lu)", dev->port - 1);
        return;
    }
    rc = obtb_pcie_open(&dev->cm, dev->enm, dev->tun, &dev->pcie);
    if (rc) {
        LOG("TBV PCIE FAIL stage=tunnel r=%d", rc);
        dev->pcie_tun = TRUE; /* closes whatever was made */
        PcieUndo(dev);
        return;
    }
    dev->pcie_tun = TRUE;
    pa.QuadPart = (LONGLONG)ecam_pa;
    dev->ecam = (volatile UCHAR *)MmMapIoSpaceEx(pa, OBTB_ECAM_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
    if (!dev->ecam) {
        LOG("TBV PCIE FAIL stage=ecam-map%s", "");
        PcieUndo(dev);
        return;
    }
    rc = obtb_rc_up(&dev->rc);
    dev->rc_up = TRUE; /* what was reached is undone by down, also after a failure */
    MmUnmapIoSpace((PVOID)dev->ecam, OBTB_ECAM_BYTES);
    dev->ecam = NULL;
    if (rc) {
        LOG("TBV PCIE FAIL stage=rc code=%d", rc);
        PcieUndo(dev);
        return;
    }
    dev->pcie_shown = TRUE;
    shown = RcAcpiInt(dev, OBTB_NAME_RCON, TRUE, 1);
    LOG("step=pcie RCON(1) -> %lu", shown);
    if (shown != 1) {
        PcieUndo(dev);
        LOG("TBV PCIE FAIL stage=rcon r=%lu", shown);
        return;
    }
    LOG("TBV PCIE PASS 1:0:0=%04x:%04x link_us=%u id_us=%u rc_calls=%lu dart_calls=%lu", (unsigned)(dev->rc.id10 & 0xffff), (unsigned)(dev->rc.id10 >> 16), dev->rc.link_us,
        dev->rc.id_us, dev->el2r.calls, dev->el2d.calls);
}
#else
ULONG ObtbRcon(POBTB_DEVICE dev, ULONG arg) { UNREFERENCED_PARAMETER(dev); UNREFERENCED_PARAMETER(arg); return 0xffffffffu; }
BOOLEAN ObtbPciEject(POBTB_DEVICE dev, ULONG ceiling_us) { UNREFERENCED_PARAMETER(dev); UNREFERENCED_PARAMETER(ceiling_us); return TRUE; }
VOID ObtbAcpiNotifyRegister(POBTB_DEVICE dev) { UNREFERENCED_PARAMETER(dev); }
VOID ObtbAcpiNotifyUnregister(POBTB_DEVICE dev) { UNREFERENCED_PARAMETER(dev); }
static VOID StepPcie(POBTB_DEVICE dev) { UNREFERENCED_PARAMETER(dev); }
static VOID PcieUndo(POBTB_DEVICE dev) { UNREFERENCED_PARAMETER(dev); }
static VOID LogP0Stat(POBTB_DEVICE dev, const char *when) { UNREFERENCED_PARAMETER(dev); UNREFERENCED_PARAMETER(when); }
#endif

static NTSTATUS StepEnum(POBTB_DEVICE dev)
{
    struct obtb_cm_res res;
    uint32_t ti;
    NTSTATUS st;
    int r;

    if (!dev->have_hpm || !dev->phyup_ran) {
        LOG("step=enum skipped (%s)", dev->have_hpm ? "phyup did not run" : "no hpm word");
        return STATUS_SUCCESS;
    }
    st = HostStatic(dev);
    if (!NT_SUCCESS(st))
        return st;
    dev->cmio.ctx = dev;
    dev->cmio.rd = CmRd;
    dev->cmio.wr = CmWr;
    dev->cmio.now_us = CmNow;
    dev->cmio.pause_us = CmPause;
    dev->cmio.sync = CmSync;
    dev->cmio.log = CmLog;
    ti = Rd(dev, RowPa(dev, OBTB_ROW_ACIO0) + nhi_tx_desc(0) + NHI_DESC_INDEX);
    obtb_cm_init(&dev->cm, &dev->cmio, &dev->ops, dev->dma[0], dev->dma_pa[0], ti);
    dev->cm.no_tmu = LabFlag(L"LabNoTmu");
    LOG("enum: start tx_idx=0x%08x rx_idx=0x%08x -> tx=%u rx tail=%u head=%u", ti, Rd(dev, RowPa(dev, OBTB_ROW_ACIO0) + nhi_rx_desc(0) + NHI_DESC_INDEX),
        dev->cm.tx, dev->cm.rx_tail, dev->cm.rx_head);
    r = obtb_cm_enum(&dev->cm, &dev->hs, 1, dev->hpm_raw, &dev->enm, &res);
    LOG("step=enum r=%d h7=%d h8=%d devs=%u stage=%s", r, res.h7, res.h8, res.devs, res.stage ? res.stage : "-");
    if (r == 0 && dev->enm) {
        struct obcm_tun_opts to;

        RtlZeroMemory(&to, sizeof to);
        dev->tun = obcm_tun_create(dev->enm, &to); /* NULL: each tunnel makes its own (as before) */
        if (LabFlag(L"LabNoTunnels"))
            LOG("step=tunnels skipped (lab switch LabNoTunnels: the event loop builds them at the next plug event)%s", "");
        else
            ObtbBuildTunnels(dev);
    }
    return r == 0 ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

/* the USB3 and PCIe tunnels of the enumeration (bring-up, or the event loop's first plug after LabNoTunnels / a late cable) */
VOID ObtbBuildTunnels(POBTB_DEVICE dev)
{
    if (!dev->enm)
        return;
    if (LabFlag(L"LabNoUsb3"))
        LOG("step=usb3 skipped (lab switch LabNoUsb3)%s", "");
    else
        StepUsb3(dev);
    ObtbDpScan(dev); /* DP after USB3, before the XDR PCIe: the macOS order (OBTB_DP builds only) */
    if (LabFlag(L"LabNoPcie"))
        LOG("step=pcie skipped (lab switch LabNoPcie)%s", "");
    else
        StepPcie(dev);
}

#ifdef OBTB_BRINGUP
/* W1 (OB_DCPX images of EL2): one PROBE of the display service per display index, read only. The hypercall is EL2_HVC_FID_DCP_FLIP (ABI-NUMBERS.md),
 * x1 = op | display << 16, op 0 = PROBE; the answer comes back in x0..x3 (the glue passes no more). Display 0 is the flip service (x1 caps, x2 slots,
 * x3 INTID); 1..4 are the dcpext sessions (x1 caps: attached, linked, mode set, dead; x2 state | attach step << 8 | dcpext << 16 | pipes << 24 | Hz << 32;
 * x3 width | height << 32, 0 until a mode is set). An image without the service answers x0 -1 (NOT_SUPPORTED): the line says so and nothing else happens.
 * NOT BUILT OR RUN here: this is Windows driver code and needs the driver kit. */
#define OBTB_HVC_DCP_FLIP 0xC6000007ull

static VOID ObtbDcpxProbe(POBTB_DEVICE dev)
{
    unsigned d;

    for (d = 0; d <= 4; d++) {
        ULONG64 r[4];

        r[0] = OBTB_HVC_DCP_FLIP;
        r[1] = (ULONG64)d << 16; /* op 0 PROBE */
        r[2] = 0;
        r[3] = 0;
        dev->el2.hvc(dev->el2.ctx, r);
        LOG("TBV DCPX PROBE d=%u rc=%lld caps=0x%llx x2=0x%llx x3=0x%llx state=%llu", d, (LONGLONG)r[0], r[1], r[2], r[3], d ? (r[2] & 0xff) : 0ull);
    }
}
#endif

/* ---- sequence ---- */
NTSTATUS ObtbBringUp(POBTB_DEVICE dev)
{
    NTSTATUS st = STATUS_SUCCESS;

    if (!obtb_port_ok(dev->port)) { /* port 1 is the debug link and has no node; anything but 2 or 3, or a port outside OBTB_PORTS, is refused */
        LOG("bring-up refused: port-number=%lu", dev->port);
#ifdef OBTB_BRINGUP
        ObtbLogFlush(dev);
#endif
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    obtb_seq_init(&dev->seq);
    dev->oob = FALSE;
    ObtbEl2Init(&dev->el2, dev->port);
    dev->lstx_prev = 0;
    dev->acio_requested = FALSE;
    dev->phyup_ran = FALSE;
    dev->enm = NULL;
    dev->u3_mux = FALSE;
    dev->tun = NULL;
    RtlZeroMemory(&dev->u3, sizeof dev->u3);
#ifdef OBTB_DP
    RtlZeroMemory(&dev->dp, sizeof dev->dp);
#endif
#ifdef OBTB_DPFWD
    ObtbDpFwdReset(dev);
#endif
#ifdef OBTB_PCIE
    dev->pcie_tun = dev->rc_up = dev->pcie_shown = FALSE;
    dev->ecam = NULL;
    RtlZeroMemory(&dev->pcie, sizeof dev->pcie);
    dev->rcio.ctx = dev;
    dev->rcio.p0_rd = RcP0Rd;
    dev->rcio.p0_wr = RcP0Wr;
    dev->rcio.rp_rd = RcRpRd;
    dev->rcio.rp_wr = RcRpWr;
    dev->rcio.cfg_id = RcCfgId;
    dev->rcio.el2_rc = RcEl2Rc;
    dev->rcio.el2_dart = RcEl2Dart;
    dev->rcio.now_us = CmNow;
    dev->rcio.pause_us = CmPause;
    dev->rcio.log = CmLog;
#endif
    ObtbReadHpm(dev);
    while (obtb_seq_next(&dev->seq) < OBTB_STEP_UP) {
        int step = obtb_seq_next(&dev->seq);

        switch (step) {
        case OBTB_STEP_PHY: st = StepPhy(dev); break;
        case OBTB_STEP_DOMAINS: st = ObtbPlatDomains(dev, TRUE); break;
        case OBTB_STEP_PHYUP: st = StepPhyUp(dev); break;
        case OBTB_STEP_EDGE:
            st = ObtbPlatEdge(dev);
            if (NT_SUCCESS(st))
                st = dev->atc.acio_state(dev->atc.ctx, 1); /* the M3 runs above the PHY from here on */
            break;
        case OBTB_STEP_RTKIT: st = StepRtkit(dev); break;
        case OBTB_STEP_M3CTRL: st = StepM3Ctrl(dev); break;
        case OBTB_STEP_FWREADY: st = StepFwReady(dev); break;
        case OBTB_STEP_TUNABLES: st = StepTunables(dev); break;
        case OBTB_STEP_DART: st = StepDart(dev); break;
        case OBTB_STEP_RING0: st = StepRing0(dev); break;
        case OBTB_STEP_READ: st = StepRead(dev); break;
        case OBTB_STEP_LSTX: st = StepLstx(dev); break; /* after READ, as in the hardware runs (obtb_seq.h) */
        case OBTB_STEP_ENUM: st = StepEnum(dev); break;
        default: st = STATUS_INTERNAL_ERROR; break;
        }
        if (NT_SUCCESS(st) && dev->oob)
            st = STATUS_DEVICE_CONFIGURATION_ERROR;
        obtb_seq_result(&dev->seq, NT_SUCCESS(st) ? 0 : (int)st);
    }
    if (dev->seq.step == OBTB_STEP_FAILED) {
        LOG("bring-up FAIL step=%s status=0x%08x oob=%d", obtb_seq_name(dev->seq.fail_step), st, (int)dev->oob);
        ObtbBringDown(dev, FALSE); /* flushes the mirror; synchronous: this runs inside D0Entry */
        return st;
    }
    if (dev->rc_up)
        LogP0Stat(dev, "bring-up");
    LOG("bring-up up port=%lu", dev->port);
#ifdef OBTB_BRINGUP
    ObtbDcpxProbe(dev);
    ObtbLogFlush(dev);
#endif
    return STATUS_SUCCESS;
}

NTSTATUS ObtbUsb3DirectUp(POBTB_DEVICE dev, uint32_t word)
{
    ULONG flip = hpm_plug_orientation(hpm_data_status_normalise(word, 0)) == 2;
    NTSTATUS st = STATUS_NOT_SUPPORTED;

    if (dev->atc.version < OBATC_IF_VERSION_USB3)
        LOG("usb3: obatc interface version %lu does not bring the USB3 lanes up", dev->atc.version);
    else
        st = dev->atc.phy_open(dev->atc.ctx, OBATC_MODE_USB, flip);
    dev->usb3_direct = NT_SUCCESS(st);
    if (!dev->usb3_direct && dev->atc_file) {
        ObDereferenceObject(dev->atc_file);
        dev->atc_file = NULL;
    }
    return st;
}

VOID ObtbUsb3DirectDown(POBTB_DEVICE dev)
{
    if (!dev->usb3_direct)
        return;
    LOG("usb3: obatc phy_close = 0x%08x", dev->atc.phy_close(dev->atc.ctx));
    dev->usb3_direct = FALSE;
    if (dev->atc_file) {
        ObDereferenceObject(dev->atc_file);
        dev->atc_file = NULL;
    }
}

VOID ObtbTeardownAll(POBTB_DEVICE dev)
{
    ULONGLONG nhi = RowPa(dev, OBTB_ROW_ACIO0);
    struct obtb_reg_write w[8];
    int steps[4];
    unsigned n, i, k, bad = 0;
    BOOLEAN keep_phy = FALSE;

    ObtbUsb3DirectDown(dev);
    if (dev->pcie_tun || dev->rc_up || dev->pcie_shown)
        PcieUndo(dev); /* the PCIe side first: PCI1 hidden and its devices removed, then the root complex and the tunnel */
    if (dev->enm)
        DpUndo(dev);
#ifdef OBTB_USB3
    if (dev->enm && (dev->u3_mux || dev->u3.t))
        Usb3Undo(dev); /* mux back first (usbxhci sees the disconnect), then the adapters and paths */
#endif
    if (dev->cm.ev) { /* the event loop's obcm_event context refers to the model and the tunnels: it goes first */
        obcm_ev_destroy(dev->cm.ev);
        dev->cm.ev = NULL;
    }
    if (dev->tun) {
        obcm_tun_destroy(dev->tun); /* both tunnels are closed above */
        dev->tun = NULL;
    }
    if (dev->enm || dev->cm.pol) { /* CM state only: the config writes it made go with the ACIO release */
        obtb_cm_release(&dev->cm, dev->enm);
        dev->enm = NULL;
    }
    n = obtb_seq_teardown(&dev->seq, steps, 4);
    for (i = 0; i < n; i++) {
        switch (steps[i]) {
        case OBTB_STEP_RING0:
            if (nhi_ring_stop(&dev->ops, nhi, 0, 0) != TB_OK)
                bad++;
            if (nhi_ring_stop(&dev->ops, nhi, 1, 0) != TB_OK)
                bad++;
            k = obtb_ring0_clear_plan(w, 8);
            while (k--)
                Wr(dev, nhi + w[k].off, w[k].val);
            break;
        case OBTB_STEP_DART:
            if (DartSidOff(dev, OBTB_DART_SID_TX) != TB_OK)
                bad++;
            if (DartSidOff(dev, OBTB_DART_SID_RX) != TB_OK)
                bad++;
            break;
        case OBTB_STEP_DOMAINS: {
            NTSTATUS rs = ObtbPlatDomains(dev, FALSE);

            /* nothing held at EL2 (ACIO on never requested, no service, port unavailable) answers success above. Any other failure:
             * ACIO may still be on, the PHY stays up */
            if (!NT_SUCCESS(rs) && rs != STATUS_NOT_IMPLEMENTED) {
                bad++;
                keep_phy = TRUE;
            }
            break;
        }
        case OBTB_STEP_PHY:
            if (keep_phy) {
                LOG("teardown: PHY kept, obatc phy_close skipped: the ACIO release failed (%s)", "see step=release");
            } else if (dev->atc_file) {
                (void)dev->atc.acio_state(dev->atc.ctx, 0);
                LOG("teardown: obatc phy_close = 0x%08x", dev->atc.phy_close(dev->atc.ctx));
            }
            break;
        default:
            break;
        }
    }
    if (bad)
        dev->dma_keep = TRUE;
    DmaFree(dev);
    if (dev->atc_file) {
        ObDereferenceObject(dev->atc_file);
        dev->atc_file = NULL;
    }
    LOG("teardown: %u steps, bad=%u", n, bad);
    obtb_seq_init(&dev->seq);
#ifdef OBTB_BRINGUP
    ObtbLogFlush(dev);
#endif
}

/* ---- the deferred teardown (P2e). The eject of PCI1's devices is a PnP action: it runs only after the PnP action that removes this device returns (a disable
 * removes the stack and deletes the WDFDEVICE), so a removal that waited for it here would block for the whole ceiling and then leave the tunnel and PHY
 * up. Instead the removal returns; a driver-level work item asks for the eject (RCON(0) only notifies) and waits for RCST = 0 (PCI1 hidden by its _EJ0:
 * the devices are gone) and then tears down the rest, on the OBTB_DEVICE pool memory that outlives the WDFDEVICE. ---- */
#define OBTB_TD_GONE_US 30000000u /* failure bound of the wait for the dock's devices to go away */
#define OBTB_TD_SLOTS 4

typedef struct _OBTB_TDCTX {
    POBTB_DEVICE dev;
    LONG busy;
} OBTB_TDCTX, *POBTB_TDCTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBTB_TDCTX, ObtTdCtx)

static KSPIN_LOCK g_td_lock;
static KEVENT g_td_done;   /* signalled while no deferred teardown is owed by any instance */
static LONG g_td_count;
static WDFWORKITEM g_td_wi[OBTB_TD_SLOTS];
static EVT_WDF_WORKITEM ObtbTeardownWork;

NTSTATUS ObtbDeferGlobalInit(WDFDRIVER driver)
{
    WDF_WORKITEM_CONFIG wic;
    WDF_OBJECT_ATTRIBUTES wa;
    ULONG i;
    NTSTATUS st;

    KeInitializeSpinLock(&g_td_lock);
    KeInitializeEvent(&g_td_done, NotificationEvent, TRUE);
    g_td_count = 0;
    {   /* a work item needs a device object as an ancestor: an unnamed control device lives as long as the driver */
        static const UNICODE_STRING sddl = RTL_CONSTANT_STRING(L"D:P(A;;GA;;;SY)");
        PWDFDEVICE_INIT ci = WdfControlDeviceInitAllocate(driver, &sddl);
        WDFDEVICE ctrl;

        if (!ci)
            return STATUS_INSUFFICIENT_RESOURCES;
        st = WdfDeviceCreate(&ci, WDF_NO_OBJECT_ATTRIBUTES, &ctrl);
        if (!NT_SUCCESS(st)) {
            WdfDeviceInitFree(ci);
            return st;
        }
        WdfControlFinishInitializing(ctrl);
        g_ctrl = ctrl;
    }
    for (i = 0; i < OBTB_TD_SLOTS; i++) {
        WDF_WORKITEM_CONFIG_INIT(&wic, ObtbTeardownWork);
        wic.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&wa, OBTB_TDCTX);
        wa.ParentObject = g_ctrl;
        st = WdfWorkItemCreate(&wic, &wa, &g_td_wi[i]);
        if (!NT_SUCCESS(st))
            return st;
    }
    return STATUS_SUCCESS;
}

VOID ObtbUnmapRows(POBTB_DEVICE dev)
{
#ifdef OBTB_DPFWD
    ObtbDpFwdUnmap(dev); /* a forwarded tunnel's windows normally went with its teardown */
#endif
    for (ULONG i = 0; i < OBTB_ROW_COUNT; i++) {
        if (dev->map[i].va)
            MmUnmapIoSpace((PVOID)dev->map[i].va, dev->map[i].len);
        dev->map[i].va = NULL;
    }
}

BOOLEAN ObtbHoldMaps(POBTB_DEVICE dev)
{
    KIRQL irql;
    BOOLEAN hold;

    KeAcquireSpinLock(&g_td_lock, &irql);
    hold = dev->td_pending;
    if (hold)
        dev->maps_held = TRUE;
    if (dev->evw.stuck)
        hold = TRUE; /* the worker still runs a step on these rows: they stay mapped */
    KeReleaseSpinLock(&g_td_lock, irql);
    return hold;
}

static VOID ObtbFree(POBTB_DEVICE dev)
{
    if (dev->pdo)
        ObDereferenceObject(dev->pdo);
    ExFreePoolWithTag(dev, OBTB_TAG);
}

VOID ObtbDeviceGone(POBTB_DEVICE dev)
{
    KIRQL irql;
    BOOLEAN pending;

    KeAcquireSpinLock(&g_td_lock, &irql);
    dev->wdf_alive = FALSE;
    pending = dev->td_pending;
    if (pending)
        dev->orphan = TRUE; /* the work item frees it */
    KeReleaseSpinLock(&g_td_lock, irql);
    if (!pending && !dev->evw.stuck) /* a worker that did not stop in time still uses it: kept (a leak until the reboot, not a use after free) */
        ObtbFree(dev);
}

NTSTATUS ObtbWaitTeardown(POBTB_DEVICE dev)
{
    LARGE_INTEGER t;
    NTSTATUS st;

    t.QuadPart = -(LONGLONG)(OBTB_TD_GONE_US + 10000000u) * 10; /* the work item's own ceiling plus its teardown: the failure bound */
    st = KeWaitForSingleObject(&g_td_done, Executive, KernelMode, FALSE, &t);
    if (st != STATUS_SUCCESS) {
        LOG("prepare: a deferred teardown of an earlier instance did not finish (st=0x%08x): refusing to start", st);
        return STATUS_DEVICE_BUSY;
    }
    return STATUS_SUCCESS;
}

static VOID ObtbTeardownWork(WDFWORKITEM item)
{
    POBTB_TDCTX tc = ObtTdCtx(item);
    POBTB_DEVICE dev = tc->dev;
#ifdef OBTB_PCIE
    ULONGLONG end = KeQueryInterruptTime() + (ULONGLONG)OBTB_TD_GONE_US * 10;
    ULONGLONG t0 = KeQueryInterruptTime();
    ULONG v;
#endif
    KIRQL irql;
    BOOLEAN held, orphan;

#ifdef OBTB_PCIE
    /* the request is sent here and not in ObtbBringDown: the ACPI evaluation has no timeout, and the PnP callback that queued this item holds the PnP lock */
    (void)EjectRequest(dev);
    v = WaitEjected(dev, end, FALSE, NULL);
    LOG("teardown: PCI%lu revealed=%lu after %llu ms (0 = the dock's devices are gone)", dev->port - 1, v, (KeQueryInterruptTime() - t0) / 10000);
    if (v == 0) {
        dev->pcie_shown = FALSE;
        ObtbTeardownAll(dev);
    } else {
        /* the dock's devices are still there: nothing is torn down under them (the root complex, DART, tunnel, PHY and ACIO stay up and contained; a reboot clears it) */
        LOG("TBV PCIE DOWN FAIL stage=removal: the bridge is still revealed after the ceiling; nothing is torn down (contained)%s", "");
#ifdef OBTB_BRINGUP
        ObtbLogFlush(dev);
#endif
    }
#else
    ObtbTeardownAll(dev);
#endif
    ObtbAcpiNotifyUnregister(dev); /* the eject wait is over */
    KeAcquireSpinLock(&g_td_lock, &irql);
    held = dev->maps_held;
    orphan = dev->orphan;
    dev->maps_held = FALSE;
    dev->td_pending = FALSE;
    if (--g_td_count == 0)
        KeSetEvent(&g_td_done, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&g_td_lock, irql);
    if (held)
        ObtbUnmapRows(dev);
    tc->dev = NULL;
    KeAcquireSpinLock(&g_td_lock, &irql);
    tc->busy = 0;
    KeReleaseSpinLock(&g_td_lock, irql);
    if (orphan)
        ObtbFree(dev);
}

VOID ObtbBringDown(POBTB_DEVICE dev, BOOLEAN defer)
{
#ifdef OBTB_PCIE
    if (defer && dev->pcie_shown && dev->pdo) {
        KIRQL irql;
        ULONG i;

        for (i = 0; i < OBTB_TD_SLOTS; i++) {
            POBTB_TDCTX tc = ObtTdCtx(g_td_wi[i]);
            BOOLEAN got = FALSE;

            KeAcquireSpinLock(&g_td_lock, &irql);
            if (!tc->busy) {
                tc->busy = 1;
                got = TRUE;
                dev->td_pending = TRUE;
                if (g_td_count++ == 0)
                    KeClearEvent(&g_td_done);
            }
            KeReleaseSpinLock(&g_td_lock, irql);
            if (got) {
                tc->dev = dev;
                LOG("teardown: PCI%lu eject and the rest of the teardown are deferred until the PCIe devices are gone (work item %lu)", dev->port - 1, i);
#ifdef OBTB_BRINGUP
                ObtbLogFlush(dev);
#endif
                WdfWorkItemEnqueue(g_td_wi[i]);
                return;
            }
        }
        LOG("teardown: no free work item slot, synchronous teardown%s", "");
    }
#else
    UNREFERENCED_PARAMETER(defer);
#endif
    ObtbTeardownAll(dev);
    ObtbAcpiNotifyUnregister(dev);
}
