/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb KMDF glue: the device context. One device per ACIO (TBN1 = port 2, TBN2 = port 3). The glue maps the memory rows of the
 * SSDT node in ADT order and hands tbcore a platform ops table (obtb_ops.c); it holds no register sequence of its own. */
#ifndef OBTB_DRV_H
#define OBTB_DRV_H

#include <ntddk.h>
#include <stdarg.h>
#include <wdf.h>

#include "obtb_if.h"
#include "obatc_if.h"
#include "tbcore_ops.h"
#include "obtb_m3seq.h"
#include "obtb_seq.h"
#include "obtb_el2.h"
#include "obtb_cm.h"
#include "obtb_u3.h"
#include "obtb_pcie.h"
#include "obtb_dp.h"
#include "obtb_rc.h"
#include "obtb_ev.h"
#ifdef OBTB_DPFWD
#include "obtb_dpl.h"
#endif
#ifdef OBTB_BRINGUP
#include "oblog.h"
#endif

#if defined(OBTB_DP) && !(defined(OBTB_USB3) && defined(OBTB_EVENTS))
#error "OBTB_DP needs OBTB_USB3 and OBTB_EVENTS"
#endif
#if defined(OBTB_DPFWD) && !defined(OBTB_DP)
#error "OBTB_DPFWD needs OBTB_DP"
#endif

/* Memory rows of the TbAcpi SSDT _CRS, in order (docs: uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/TbAcpi/README.md). */
enum obtb_row {
    OBTB_ROW_ACIO0 = 0, /* acio rows 0..5 in ADT order; row 1 = firmware state / control block */
    OBTB_ROW_ACIO1,
    OBTB_ROW_ACIO2,
    OBTB_ROW_ACIO3,
    OBTB_ROW_ACIO4,
    OBTB_ROW_ACIO5,
    OBTB_ROW_MAILBOX, /* acio-cpu reg 0 */
    OBTB_ROW_CPUCTL,  /* acio-cpu reg 1 */
    OBTB_ROW_DART,    /* dart-acio row 0 */
    OBTB_ROW_P0,      /* OPTIONAL last row (P2c, EVENTS-PORTS C): the port's root port-config page 0 (apciec1 / apciec2); every access traps to EL2. A node without it has OBTB_ROW_COUNT - 1 rows. */
    OBTB_ROW_COUNT
};

#define OBTB_NIRQ 31 /* 25 + 4 + 1 lines, ADT order, then the HPM event line (EVENTS-PORTS plan A: INTIDs from the type-23 record) */
#define OBTB_IRQ_RX0 0u /* RX ring 0 of the NHI (acio interrupts[0]) */
#define OBTB_IRQ_HPM 30u /* the EL2-raised HPM event line */
#ifdef OBTB_DPFWD
#define OBTB_NIRQ_DP 32 /* the 31 lines + the DP event line (OPENBOOT_ACPI_TB_DP firmware, TBN _CRS index 31, INTID = port block + 40) */
#define OBTB_IRQ_DP 31u /* the EL2-raised DP event line (level, lowered by DPX_EV_ACK in the ISR) */
#endif

/* obtb_irq.c: the two connected lines and their counters (ISR-written counters are LONG) */
struct obtb_irq {
    WDFINTERRUPT rx0, hpm;
    KEVENT rx_ev;
    KEVENT hpm_done_ev;  /* an HPM job at EL2 finished (the HPM line was a completion): the waiter of ObtbHpmOp asks COLLECT */
    volatile LONG hpm_flags; /* what the HPM line was, from EL2's LOWER answer (bit 0 job done, bit 1 chip event), ISR to DPC */
    volatile LONG rx_isr, rx_claimed, rx_none, rx_dpc, hpm_isr;
    volatile ULONG rx_status;
    ULONG hpm_svc, hpm_events, hpm_live, gsiv_rx0, gsiv_hpm;
    ULONG hpm_plugs;     /* events of the last SERVICE drain with the plug bit */
    ULONG hpm_busy;      /* SERVICE / ENABLE answered E_BUSY (EL2 waited its bound for the SPMI bus lock) */
    ULONG hpm_busy_run;  /* consecutive busy SERVICE answers: the event is asked for again up to OBTB_HPM_BUSY_RETRIES */
    LONG64 hpm_svc_st;   /* the last SERVICE status */
    BOOLEAN live, hpm_enabled, nhi_en, lab_keep_hpm;
};

#define OBTB_HPM_BUSY_RETRIES 8u /* a SERVICE / ENABLE that found the SPMI bus busy is called again at once this many times (EL2 already waited its
                                  * bound on each call); then one log line and the event is dropped (the line stays masked at EL2) */

/* obtb_events.c (build switch OBTB_EVENTS): the event loop of the device (EVENTS-PORTS plan B). One worker thread waits with no timeout on
 * {stop, RX ring 0 (the DPC's rx_ev), HPM event, lab control}; every ring-0 access and TB_* hypercall of runtime events runs on it. */
#ifdef OBTB_DPFWD
#define OBTB_EVW_NOBJ 5 /* + the DP event */
#else
#define OBTB_EVW_NOBJ 4
#endif
struct obtb_evw {
    PKTHREAD thread;          /* referenced while running */
    PKTHREAD self;            /* the worker itself (set by it): CmWaitRx waits only there */
    KEVENT stop_ev, hpm_ev;
    KEVENT eject_ev;          /* PCI1 / PCI2's _EJ0 ran (ACPI device notification 0x80 of this node, obtb_events.c): the eject completed, ObtbPciEject waits on it */
    ACPI_INTERFACE_STANDARD2 acpi_ifc; /* the ACPI interface of this node (WdfFdoQueryForInterface); valid while acpi_reg */
    BOOLEAN acpi_reg;                  /* the eject notification is registered */
    KEVENT atc_ev;            /* an obatc device interface arrived (the PnP notification, obtb_events.c): the worker looks for its port's instance again */
    PVOID atc_notify;         /* the registration of that notification (IoRegisterPlugPlayNotification), NULL when not registered */
    PKEVENT lab_ev;           /* the registry-change event of the lab control (LabCtl=1), NULL otherwise */
    HANDLE lab_evh;
    WDFKEY lab_key;
    IO_STATUS_BLOCK lab_iosb;
    KWAIT_BLOCK wb[OBTB_EVW_NOBJ];
    BOOLEAN running, stuck;
    BOOLEAN lab_hpm_force;    /* lab op 6 asked for a forced HPM SERVICE after the command */
    struct obtb_ev_sm sm;
    unsigned settle_seen;     /* sm.n_settle the deadline below belongs to */
    ULONGLONG settle_end;     /* interrupt time at which the USB3 lanes may come up */
    struct obtb_ev_topo topo;
    ULONG wake_rx, wake_hpm, wake_lab, runs, events, rescans, labcmds;
    ULONG hpm_dpc;            /* HPM DPCs that signalled the worker */
#ifdef OBTB_DPFWD
    ULONG wake_dp;            /* wake-ups by the DP event line */
#endif
};

struct obtb_map {
    volatile UCHAR *va;
    ULONGLONG pa;
    SIZE_T len;
};

/* DMA pages of the ring-0 bring-up: 0 = descriptors and frames, 1..3 = DART table levels 0..2. 16 KiB each, non-cached
 * (_CCA 0), physically contiguous, 16 KiB aligned, inside the identity window 1 TiB .. 4 TiB. */
#define OBTB_NDMA 4


#ifdef OBTB_DPFWD
/* W2b: DP port-call forwarding. The DP line's ISR acks it at EL2 (DPX_EV_ACK, no device access), the DPC signals `ev`, the event loop's worker runs
 * ObtbDpWork (PASSIVE_LEVEL: obtb_dpl busy-reads MMIO up to 20 ms and the DP_CLK call sleeps, so never in the ISR / DPC). */
#define OBTB_DPF_NMAP (1u + OBTB_DP_MAX) /* 0 = dpxbar, 1 + k = dpin k; 16 KiB each, mapped at the bind of a forwarded tunnel only */
#define OBTB_DPF_MAP_LEN 0x4000u
/* teardown: wait for the link to go idle, failure bound. EL2's worst case for RELEASING (dcpx_svc_core.h): 2 x DCPX_LINK_POST_US (the displayRelease and
 * the hpd 0 posts) + DCPX_LINK_DEACT_US (the Deactivate window), plus 0.5 s margin for the worker and the forwarded round trips: 6.5 s. */
#define OBTB_DPF_IDLE_CEIL_US 6500000u
#define OBTB_DPF_DRAIN_MAX 32u         /* calls served per display per wake-up; more re-signals the event */
struct obtb_dpf_tun {
    BOOLEAN fwd;           /* bound with FWD: the worker serves its calls */
    unsigned display, k;   /* display pipe (1..4), DP-IN index */
    unsigned stage;        /* the last link stage seen by PROBE (OBTB_EL2_DPX_LK_*) */
    BOOLEAN pass_logged, down_asked;
    ULONG calls, deacts;   /* forwarded calls served, Deactivate calls answered rc 0 after the down request */
    struct obtb_dpl dpl;   /* must not move after obtb_dpl_init */
};
struct obtb_dpf {
    BOOLEAN line;          /* PrepareHardware saw OBTB_NIRQ_DP interrupts */
    BOOLEAN active;        /* line and a valid dp-regs: forwarding is on for this device */
    uint64_t regs[OBTB_DPL_NREGS]; /* dp-regs: dpxbar, dpin0..3 */
    WDFINTERRUPT intr;
    ULONG gsiv;
    struct obtb_el2 el2i;  /* the ISR's own EL2 client: no state shared with the worker's dev->el2 */
    KEVENT ev;             /* the DP DPC: a forwarded call or a link stage change is pending at EL2 */
    /* bit d (1..4): ISR -> worker (the EV_ACK answer). Guarded by the interrupt lock (WdfInterruptAcquireLock), as ObtbDpcHpm's state is, because the worker
     * needs take-and-clear in one step against the ISR and the ISR already runs under that lock. NOT because Interlocked* is unavailable: the first
     * attempt used the `_Interlocked*` intrinsic names, which stayed unresolved at link (no declaration / intrinsic mapping in this build), while the
     * wdm.h Interlocked* functions work on ARM64 /kernel (agxkmd uses InterlockedCompareExchange, agx_wddm.c:686). */
    volatile LONG ev_mask;
    volatile LONG isr, isr_err, isr_spurious, dpc;
    volatile LONG isr_st;
    LONG isr_err_seen;
    struct obtb_map map[OBTB_DPF_NMAP];
    struct obtb_dpl_cb cb;
    struct obtb_dpf_tun s[OBTB_DP_MAX]; /* by tunnel slot */
};
#endif

typedef struct _OBTB_DEVICE {
    struct obtb_map map[OBTB_ROW_COUNT];
    ULONG nirq;
    BOOLEAN oob; /* tbcore asked for an address outside every row; the access was dropped */
    struct tb_ops ops;
    OBTB_IF itf;
    WDFDEVICE wdf;
    ULONG port; /* _DSD "port-number"; the bring-up runs only for 2 or 3 */
    struct obtb_irq irq;
    WDFWORKITEM hpm_wi; /* the HPM event work item (obtb_irq.c), created once */
    BOOLEAN up;         /* the last bring-up ended up */
    /* bring-up (build switch OBTB_BRINGUP) */
    struct obtb_seq seq;
    struct obtb_m3seq m3;
    PUCHAR dma[OBTB_NDMA];
    ULONGLONG dma_pa[OBTB_NDMA];
    BOOLEAN dma_keep; /* a teardown step failed: the device may still reach the pages, never freed */
    OBATC_IF atc;
    PFILE_OBJECT atc_file;
    BOOLEAN usb3_direct;      /* phy_open(USB) of obatc succeeded: the direct USB3 lanes are up */
    struct obtb_el2 el2; /* TB_PWR client (domains, edge, LSTX at EL2) */
    unsigned lstx_prev;  /* LSTX state QUERY reported before the bring-up: picks rc+0x0c (3, or 2 after a low hold) */
    BOOLEAN acio_requested; /* the ACIO on request went to EL2 in this bring-up: the teardown owes RELEASE_PORT */
    /* P2b: PHYUP (obatc phy_up) and ENUM (core/obtb_cm.c), both only with the port controller's data status word from the service
     * Parameters value HpmDataStatus (the raw 0x5f word); without it they are skipped and the P2a sequence is unchanged */
    BOOLEAN have_hpm, phyup_ran;
    ULONG hpm_raw;
    BOOLEAN hpm_have, hpm_force; /* hpm_have: a word was read (any state: hpm_word); hpm_force: the event loop's word replaces the EL2 snapshot */
    ULONG hpm_word, hpm_force_word;
    struct obtb_evw evw;
    struct obtb_cm cm;
    struct obtb_cm_io cmio;
    struct obcm_enum *enm; /* the enumeration context after H7 PASS; destroyed by the teardown */
    struct obcm_host_static hs;
    struct obcm_tun *tun; /* the one tunnel model of this enumeration (both tunnels use it: the credit negotiation and HopID allocation are per model) */
    struct obtb_u3 u3;   /* the USB3 tunnel (OBTB_USB3 builds): paths and adapter enables; the PIPE mux is obatc's */
    BOOLEAN u3_mux;     /* obatc u3_mux(1) ran: the teardown owes u3_mux(0) */
#ifdef OBTB_DP
    struct obtb_dp dp;  /* the DP tunnels (OBTB_DP builds, W2): the paths and adapter enables of core/obtb_dp.c, bound to EL2 display pipes (tun[].display) */
#endif
#ifdef OBTB_DPFWD
    struct obtb_dpf dpf; /* W2b: the DP event line, dp-regs, the forwarded tunnels */
#endif
    /* P2c step (a), OBTB_PCIE builds, a port with the page-0 row only: the PCIe tunnel, the root complex (core/obtb_rc.c) and the reveal of PCI1 / PCI2 */
    struct obtb_pcie pcie;
    struct obtb_rc rc;
    struct obtb_rc_io rcio;
    struct obtb_el2 el2d, el2r; /* TB_DART and TB_RC clients (share the hypercall and clocks of el2) */
    volatile UCHAR *ecam;       /* ECAM buses 0 and 1 while the root complex comes up (PCI1 is hidden then); NULL otherwise */
    BOOLEAN pcie_tun, rc_up, pcie_shown; /* the teardown owes: tunnel close / obtb_rc_down / RCON(0) */
    /* P2e: the dock's devices go away only after the PnP action that removes this device returns (the eject request is a PnP action queued behind it), and
     * a disable removes the whole device stack (the WDFDEVICE is deleted). A removal that finds PCI1 revealed therefore asks for the eject (RCON(0), no
     * wait) and hands the rest of the teardown to a driver-level work item, on this structure, which is NOT the framework's device context (it is allocated
     * by DeviceAdd and freed by whichever of cleanup / the work item comes last). The work item waits for the real signal (RCST = 0: PCI1 hidden by its
     * _EJ0) with a ceiling as the failure bound, then tears down the rest and unmaps the rows. The next PrepareHardware waits for it. */
    PDEVICE_OBJECT pdo;     /* referenced; the ACPI device of this node: the RCON / RCST IRPs and the registry key outlive the WDFDEVICE */
    BOOLEAN wdf_alive;      /* the WDFDEVICE exists (cleared by its cleanup callback), under the global lock */
    BOOLEAN td_pending;     /* a deferred teardown is owed (under the global lock) */
    BOOLEAN maps_held;      /* ReleaseHardware found td_pending and left the rows mapped: the work item unmaps them (under the global lock) */
    BOOLEAN orphan;         /* the WDFDEVICE is gone while td_pending: the work item frees this structure */
    uint32_t hs_portmap[OBCM_ENUM_MAX_ADAPTERS], hs_defaults[OBCM_ENUM_MAX_ADAPTERS];
    uint8_t hs_drom[OBCM_DROM_MAX];
#ifdef OBTB_BRINGUP
    KSPIN_LOCK log_lock;
    struct oblog log; /* mirror of every log line, written to the hardware key value ObLog (ObtbLogFlush) */
#endif
} OBTB_DEVICE, *POBTB_DEVICE;

typedef struct _OBTB_CTX {
    POBTB_DEVICE dev; /* pool memory, not the framework's context: see OBTB_DEVICE.orphan */
} OBTB_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBTB_CTX, ObtCtx)
#define ObtGetDevice(d) (ObtCtx(d)->dev)

void ObtbOpsInit(POBTB_DEVICE dev);
ULONG64 ObtbRead64(POBTB_DEVICE dev, uint64_t addr);
void ObtbWrite64(POBTB_DEVICE dev, uint64_t addr, ULONG64 val);

/* obtb_irq.c */
NTSTATUS ObtbIrqPrepare(POBTB_DEVICE dev, WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated);
VOID ObtbIrqDsd(POBTB_DEVICE dev, const UCHAR *dsd, ULONG got);
VOID ObtbIrqStart(POBTB_DEVICE dev);
VOID ObtbIrqStop(POBTB_DEVICE dev);
VOID ObtbIrqArm(POBTB_DEVICE dev);    /* ring 0 is up: the ISR may read the NHI, RX0 enable bit set, RX0 probe */
VOID ObtbIrqDisarm(POBTB_DEVICE dev); /* before ACIO goes: RX0 enable bit cleared, the ISR stops reading */
/* SERVICE (the SPMI side at EL2), then every queued HPM event released with ACK; *word = the newest event's data status word. Returns the
 * number of events (0: none, the line was spurious or the event was the controller's own) */
ULONG ObtbHpmService(POBTB_DEVICE dev, ULONG force, ULONG *word); /* force 1 = the lab read of the chip's event register without a controller event */
VOID ObtbAcpiNotifyRegister(POBTB_DEVICE dev);   /* the ACPI eject notification of this node (device notification 0x80, TbAcpi.asl _EJ0) */
VOID ObtbAcpiNotifyUnregister(POBTB_DEVICE dev);
NTSTATUS ObtbAtcFind(POBTB_DEVICE dev);                  /* the obatc instance of this port: kept in dev->atc / dev->atc_file; STATUS_NOT_FOUND until it exists */
BOOLEAN ObtbHpmBusyRetry(POBTB_DEVICE dev);

/* obtb_events.c */
VOID ObtbEvStart(POBTB_DEVICE dev); /* D0EntryPostInterruptsEnabled: the worker (bring-up when a CIO cable is reported, else WAIT_CABLE) */
VOID ObtbEvStop(POBTB_DEVICE dev);  /* D0ExitPreInterruptsDisabled: stop and join the worker (ceiling); the port state stays for D0Exit */
BOOLEAN ObtbEvRunning(POBTB_DEVICE dev);
VOID ObtbEvHpmSignal(POBTB_DEVICE dev); /* HPM DPC */

/* obtb_bringup.c */
NTSTATUS ObtbBringUp(POBTB_DEVICE dev);
NTSTATUS ObtbUsb3DirectUp(POBTB_DEVICE dev, uint32_t word); /* the direct USB3 lanes for the plug of this data status word; the obatc reference is held */
VOID ObtbUsb3DirectDown(POBTB_DEVICE dev);                 /* idempotent; releases the obatc reference */
VOID ObtbBringDown(POBTB_DEVICE dev, BOOLEAN defer);
VOID ObtbReadHpm(POBTB_DEVICE dev);                        /* have_hpm / hpm_raw (connected), hpm_have / hpm_word (any word), or the forced word */
VOID ObtbTeardownAll(POBTB_DEVICE dev);                    /* synchronous teardown of what the bring-up reached */
#ifdef OBTB_DP
VOID ObtbDpScan(POBTB_DEVICE dev);                         /* OBTB_DP: new DP tunnels (bounded by the free display pipes) and their EL2 bind; worker only */
VOID ObtbDpDown(POBTB_DEVICE dev, unsigned displays);      /* OBTB_DP: DPX_TUNNEL down for the displays (bit d) whose tunnel the invalidate hook dropped */
#endif
#ifdef OBTB_DPFWD
VOID ObtbDpWork(POBTB_DEVICE dev);                         /* OBTB_DPFWD: serve the forwarded calls of the displays the DP line named; PASSIVE, the event loop's worker only */
VOID ObtbDpFwdStop(POBTB_DEVICE dev);                      /* OBTB_DPFWD: before the interrupts go: every forwarded tunnel down (served until idle), HW released, unmapped */
VOID ObtbDpFwdReset(POBTB_DEVICE dev);                     /* OBTB_DPFWD: bring-up start: forget the per-tunnel state (all unmapped by then) */
VOID ObtbDpFwdUnmap(POBTB_DEVICE dev);                     /* OBTB_DPFWD: unmap whatever is still mapped (ReleaseHardware) */
volatile UCHAR *ObtbDpfVa(POBTB_DEVICE dev, uint64_t addr, SIZE_T n); /* obtb_ops.c: the dp-regs windows */
VOID ObtbDpfDsd(POBTB_DEVICE dev, const UCHAR *dsd, ULONG got);       /* PrepareHardware: "dp-regs" */
#endif
VOID ObtbBuildTunnels(POBTB_DEVICE dev);                   /* the USB3 and PCIe tunnels of the enumeration (lab switches LabNoUsb3 / LabNoPcie) */
ULONG ObtbRcon(POBTB_DEVICE dev, ULONG arg);               /* TBNn.RCON(arg); ~0 when the evaluation failed */
BOOLEAN ObtbPciEject(POBTB_DEVICE dev, ULONG ceiling_us);  /* RCON(0) and RCST = 0 within the ceiling */
NTSTATUS ObtbDeferGlobalInit(WDFDRIVER driver);            /* DriverEntry: the work items and the event of the deferred teardowns */
NTSTATUS ObtbWaitTeardown(POBTB_DEVICE dev);               /* PrepareHardware: wait (ceiling) for deferred teardowns of earlier instances */
BOOLEAN ObtbHoldMaps(POBTB_DEVICE dev);                    /* ReleaseHardware: TRUE = a deferred teardown still needs the rows, do not unmap */
VOID ObtbUnmapRows(POBTB_DEVICE dev);
VOID ObtbDeviceGone(POBTB_DEVICE dev);                     /* the WDFDEVICE's cleanup: free dev now, or leave that to the work item */
VOID ObtbStaleRelease(POBTB_DEVICE dev);
ULONG ObtbEvalDsd(POBTB_DEVICE dev, PUCHAR out, ULONG cap);
#ifdef OBTB_BRINGUP
/* one log line: DbgPrintEx and the oblog mirror; ObtbLogFlush writes the mirror as REG_MULTI_SZ "ObLog" under the device's hardware key
 * (PASSIVE_LEVEL; read with reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\OBTB0001\<n>\Device Parameters" /v ObLog) */
VOID ObtbLogV(POBTB_DEVICE dev, const char *fmt, va_list ap);
VOID ObtbLogLine(POBTB_DEVICE dev, const char *fmt, ...);
VOID ObtbLogFlush(POBTB_DEVICE dev);
ULONG ObtbLabValue(PCWSTR name, ULONG def);
#define OBTB_DLOG(dev, fmt, ...) ObtbLogLine((dev), "obtb: " fmt, __VA_ARGS__)
#else
#define OBTB_DLOG(dev, fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "obtb: " fmt "\n", __VA_ARGS__)
#endif

#endif
