/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 vGIC layer (spec 5.1): the synthetic GICD/GICR window, which stage 2 leaves unmapped, is
 * emulated against the pure model, and the hardware ICH virtual interface is brought up
 * lazily on the first synthetic access. From then on every guest exit folds the hardware List
 * Registers into the model and every entry refills them (el2_vgic_exit/enter). No local ICC
 * access is ever emulated: a one-shot trace (En|TC|TALL1 until the first EC 0x18 ICC trap) proves
 * the first one and lets it re-execute natively; vgic_icc_trap stays 0 while the interface behaves.
 */

#ifndef EL2_VGIC_H
#define EL2_VGIC_H

#include "el2_guest.h" /* struct el2_frame */
#include "el2_guest_cfg.h" /* struct el2_sysreg_iss */
#include "types.h"
#include "vgic.h" /* enum vgic_irq_kind */

/* The synthetic window. GICD is one 64 KiB frame; GICR follows with one 0x20000 frame per vCPU in vCPU order (RD frame at
 * +0x0, SGI frame at +0x10000 of each, matching the MADT discovery range), el2_vgic_gicr_size() bytes in all. The
 * addresses sit above the stage-2 DRAM map, so every access translation-faults to EL2 with a
 * valid HPFAR. */
#define EL2_VGIC_GICD_BASE 0x1F000000000ULL
#define EL2_VGIC_GICD_SIZE 0x10000ULL
#define EL2_VGIC_GICR_BASE (EL2_VGIC_GICD_BASE + EL2_VGIC_GICD_SIZE)

/* The GICR window in bytes: the VM's vCPU count times VGIC_GICR_FRAME_SIZE (zero before el2_vm_prepare). */
u64 el2_vgic_gicr_size(void);

/*
 * The hardware ICH state of one vCPU, which el2_vcpu embeds (the model itself, `struct vgic`, is the VM's). Zero is the state
 * before the lazy activation.
 */
struct el2_vgic_vcpu {
    bool ich_on;
    bool icc_traced; /* the one-shot local-ICC trace has fired since the activation */
    bool host_ich_saved;
    /* The vCPU's ICH state between an exit and the next entry (vgic.h): the transport copy only. */
    struct vgic_ich_shadow ich;
    u32 last_fold;    /* LRs the latest exit fold saw the guest act on */
    u32 timer_lines;  /* el2_timer_lines of the latest resample: the high PPI 30/27 lines */
    u64 entry_misr;   /* ICH_MISR_EL2 right after the latest entry: nonzero re-raises maintenance */
    /* What the host had before the lazy init; el2_vgic_restore_host puts it back for the selftests. */
    struct {
        u64 hcr, vmcr, ap0r0, ap1r0, lr[8], sre, ig;
    } host;
};

/* Any vCPU: sets or clears the level of the SPI `intid` in the model (under the vGIC lock) and wakes the vCPUs held in the WFI wait.
 * The caller may hold vx_lock (vx_lock before vgic_lock); the vGIC never calls back into the xHCI under its lock. */
void el2_vgic_spi_line(u32 intid, bool level);

struct usbpt_irq_table;
/* The AIC-to-vGIC forwarder's rows (EL2-held, translation only): the model's ISENABLER/ICENABLER of a row's SPI then unmask/mask the row's AIC vector
 * (no row, or no table: nothing, as before), and the EOI of a row's level SPI lowers its line before it unmasks the vector. Call once before the
 * first guest entry; the table is immutable afterwards (release store); NULL clears. */
void el2_vgic_set_hw_table(const struct usbpt_irq_table *t);
/* Like el2_vgic_spi_line, but a vCPU in the guest is rung too, not only one in the WFI wait (the forwarder's physical IRQ is taken on any core);
 * counts a raised line in the forward counter. Takes only the vGIC lock. */
void el2_vgic_spi_line_now(u32 intid, bool level);
/* One edge on SPI `intid` (line up then down under the vGIC lock): pending when the guest made it edge-triggered; the routed vCPU is rung. */
void el2_vgic_spi_pulse_now(u32 intid);
/* AIC CONFIG.ENABLE, once (iBoot leaves it clear): what el2_vgic_set_hw_table does, for a forwarder that has no table row. */
void el2_vgic_aic_enable(void);
/* Forwarded lines and software EOIs of all rows. */
void el2_vgic_usbpt_counts(u64 *fwd, u64 *eoi);
/* One AIC event word (the IACK read the caller made) of a forwarded vector: the vector is masked (when the AIC did not do it) and its SPI line raised.
 * True when a table row took the event (the caller prints nothing for it); false for every other event, and always false with no table installed. */
bool el2_vgic_usbpt_event(u32 event);
/* EOI count and ISENABLER state of the row with this INTID; false when the table has no such row. */
bool el2_vgic_usbpt_row_stats(u32 intid, u64 *eoi, bool *enabled);

struct agx_fwd_table;
/* AGX_EXT=1: the GPU rows beside the USBPT table (same mask/EOI contract, second table; see agx_irqfwd.h). The AIC 450 drain row is
 * not part of it. Call once before the first guest entry, from el2_agx_fwd_install; NULL clears. */
void el2_vgic_set_agx_table(struct agx_fwd_table *t);
/* Forwarded lines and software EOIs of the GPU rows (el2_agx_fwd.c's monitor). */
void el2_vgic_agx_counts(u64 *fwd, u64 *eoi);

/* INTIDs the model reports (TYPER ITLinesNumber = count/32 - 1): the full GICv3 space, so
 * IROUTER and the bitmap banks cover every SPI Windows can name. */
#define EL2_VGIC_SPI_COUNT 1024

enum el2_vgic_abort_result {
    EL2_VGIC_NOT_MINE,     /* not a decodable abort of the synthetic window: the caller decides */
    EL2_VGIC_EMULATED,     /* accepted: the model answered and ELR advanced past the access */
    EL2_VGIC_GUEST_FAULT,  /* the guest owns the fault (stage-1 PAR fault or a rejected offset) */
};

/*
 * Handles a lower-EL data abort of the frame. Decodes with el2_mmio_decode, resolves the IPA
 * through HPFAR or an AT S1E1R with PAR preserved, and emulates GICD/GICR accesses against the
 * model: 4/8-byte accesses across the classified registers, plus 1-byte accesses to the
 * byte-addressable IPRIORITYR (aligned-word extract on read, byte RMW on write). Halfwords
 * have no architecturally halfword-addressable register and stay rejected. On success the
 * register is written back and ELR advanced past the one instruction. A stage-1 PAR fault or
 * an unknown in-window offset increments vgic_mmio_reject and returns EL2_VGIC_GUEST_FAULT:
 * the caller forwards the real synchronous exception to the guest; nothing is silently RAZ/WI
 * and ELR is not advanced.
 */
enum el2_vgic_abort_result el2_vgic_handle_dabort(struct el2_frame *f);

/* The IPA of the frame's stage-2 data abort (HPFAR, else AT S1E1R with PAR preserved), shared by the synthetic GIC and the virtual
 * xHCI. False when the stage-1 walk faulted: the guest owns that fault. */
bool el2_abort_ipa(const struct el2_frame *f, u64 *ipa);

/* =================== the one-shot local-ICC trace =================== */

/* True only when the ISS names an ICC_EL1 register: op0 3, op1 0, and PMR (CRn 4, CRm 6), the
 * DIR/SGI block (CRn 12, CRm 11), the active-priority blocks (CRn 12, CRm 8/9) or the
 * IAR/EOIR/CTLR/SRE/IGRPEN block (CRn 12, CRm 12). That space is all ICC at EL1, so the filter
 * is exact: VBAR (CRm 0), the TTBR/CNT registers and the PMU registers (op1 3) stay out. */
static inline bool el2_vgic_iss_is_icc(const struct el2_sysreg_iss *iss)
{
    if (iss->op0 != 3 || iss->op1 != 0)
        return false;
    if (iss->crn == 4)
        return iss->crm == 6; /* ICC_PMR_EL1 */
    if (iss->crn != 12)
        return false;
    return iss->crm == 8 || iss->crm == 9 || iss->crm == 11 || iss->crm == 12;
}

enum el2_vgic_trace {
    EL2_VGIC_TRACE_IGNORE,     /* not an ICC trap: the vbar/pmu filters own the EC 0x18 */
    EL2_VGIC_TRACE_CONSUME,    /* the armed one-shot: record, disarm, re-execute natively */
    EL2_VGIC_TRACE_UNEXPECTED, /* an ICC trap after the one-shot: count vgic_icc_trap, pass on */
    EL2_VGIC_TRACE_SGI,        /* an ICC_SGI1R_EL1 write: traps by architecture (IMO), emulated */
};

/* Pure decision of the one-shot: `traced` is true once the first ICC trap has been consumed. An
 * SGI1R write (op0 3, op1 0, CRn 12, CRm 11, op2 5; ich-sgi-self measured ESR 0x623a3016) is its
 * own class whatever `traced` says: it never consumes the one-shot nor counts in vgic_icc_trap. */
static inline enum el2_vgic_trace el2_vgic_trace_classify(bool traced, const struct el2_sysreg_iss *iss)
{
    if (!el2_vgic_iss_is_icc(iss))
        return EL2_VGIC_TRACE_IGNORE;
    if (!iss->read && iss->crn == 12 && iss->crm == 11 && iss->op2 == 5)
        return EL2_VGIC_TRACE_SGI;
    return traced ? EL2_VGIC_TRACE_UNEXPECTED : EL2_VGIC_TRACE_CONSUME;
}

/*
 * The EC 0x18 hook of the sync dispatch, called only while this layer's ICH is lazily on. While
 * the one-shot is armed (TC|TALL1 set at activation) the first ICC trap is consumed: the raw ESR
 * is stored in vgic_icc_first_esr, vgic_icc_first set, TC/TALL1 cleared with En retained and ELR
 * left alone, so the trapped instruction simply executes again — natively, against the hardware
 * virtual interface; nothing is emulated and no guest register or memory is touched. An ICC trap
 * after the one-shot increments vgic_icc_trap and is passed on; a non-ICC trap is ignored here.
 * An SGI1R write is decoded into the model (vgic_icc_sgi1r_write), counted in vgic_sgi_trap,
 * vgic_sgi_self and vgic_sgi_remote_reject, and ELR advanced past it; a self-SGI reaches the
 * guest through the LR fill of the entry that follows.
 * Safe to call on any EC 0x18: while the layer's ICH is off (probe rows, pre-activation) the
 * trap is not this layer's and is passed on untouched.
 */
bool el2_vgic_trace_sysreg(struct el2_frame *f);

/*
 * The world switch of the hardware LR backend (spec 6.3), no-ops until the lazy activation and
 * after el2_vgic_restore_host (so the probe rows keep owning the ICH). el2_vgic_exit, on every
 * lower-EL exit: snapshot ICH_MISR/ELRSR, clear ICH_HCR.En, read VMCR, AP0R0/AP1R0 and the
 * loaded LRs, fold them into the model. el2_vgic_enter, before every ERET: refill the LRs from
 * the model and write AP0R0, AP1R0, LR0..7, VMCR, then ICH_HCR from the shadow (En last).
 */
void el2_vgic_exit(void);
void el2_vgic_enter(void);

/*
 * The physical IRQ of a launched guest, after the exit fold (spec 6.3; maintenance is a physical
 * EL2 IRQ on the M5). Classifies it with vgic_irq_classify from the exit-time MISR and the MISR
 * the previous entry left, counts each reported cause in vgic_maint_*, resamples the levels, and
 * counts an unknown cause or an uncleared MISR in vgic_maint_unknown with the MISR. The refill
 * is the next entry's. The caller owns irq_ignored and the bound (vgic_irq_streak).
 */
enum vgic_irq_kind el2_vgic_irq(void);
/* Prints the ICH state behind the latest IRQ (MISRs, ELRSR, HCR and VMCR shadow, loaded LRs);
 * for the fatal path only, once EL2 may print. */
void el2_vgic_irq_dump(void);

struct el2_vcpu_regs;
/* The vGIC side of this vCPU's `monitor el2regs` block (call on the vCPU's own core; takes the vGIC lock, prints nothing). */
void el2_vgic_regs_snapshot(struct el2_vcpu_regs *r);

/* The WFI wake test (spec 12.1): resamples the timer lines, then whether the model holds an
 * interrupt the next entry would deliver (vgic_wfi_pending). False before the lazy activation. */
bool el2_vgic_wfi_pending(void);

/* The lock-free gate of the WFI wait: whether the model is worth asking now. Takes (clears) the vCPU's wake hint, and is true when the
 * hint was set, when `force` is, or when a guest timer line differs from the one the model last folded. The idle wait calls it on every
 * pass and el2_vgic_wfi_pending (the vGIC lock and a scan of the model) only when it says true. */
bool el2_vgic_wfi_due(bool force);

/* Forget everything the vCPU's redistributor bank, wake hint and timer lines held (vgic_cpu_reset): CPU_OFF of the calling core's vCPU. Its start has no reset of its own (below). */
void el2_vgic_vcpu_reset(void);
/* The same for vCPU idx, called by the CPU_ON caller (a core other than idx, which is parked) under the vGIC lock, before the vCPU's run state
 * goes ON_PENDING and the start is posted: it drops what an earlier run left or an SGI pended while the vCPU was off, and nothing a later
 * writer pends. A vCPU is never reset after it started, so an SGI sent right after CPU_ON is not lost. */
void el2_vgic_vcpu_reset_for(u32 idx);

/* The guest timers' PPI lines the latest resample left high (EL2_FIQ_GUEST_P for PPI 30,
 * EL2_FIQ_GUEST_V for PPI 27): the entry keeps their VM_TMR bits off (el2_timer_run_mask). */
u32 el2_vgic_timer_lines(void);

/* Resets the VM's model (once, on the first vCPU: el2_vm_prepare), built for `ncpus` vCPUs whose MPIDRs (what the guest reads)
 * are mpidrs[0..ncpus-1], copied into el2_vm.mpidr; the GICR affinity and the SGI targets derive from them. */
void el2_vgic_vm_prepare(u32 ncpus, const u64 *mpidrs);
/* The lazy-ICH state of the calling core's vCPU `vcpu`: vCPU 0 is reset to "not activated" (the first synthetic access
 * activates it); a secondary enables its ICH here, with the shadow vCPU 0 has after its one-shot trace and icc_traced true. */
void el2_vgic_vcpu_prepare(u32 vcpu);
/* Puts the ICH/ICC state saved at the lazy init back; called from el2_guest_restore_host. */
void el2_vgic_restore_host(void);

#endif
