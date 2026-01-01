/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef VGIC_H
#define VGIC_H

// Virtual GICv3 register/translation model over Apple AIC v3 (T6050).
//
// Prototype; linked into the firmware unconditionally and driven
// from the EL2 MMIO dispatch of el2_vgic.c. The model has no MMIO
// dependencies: every hardware effect is delivered through
// struct vgic_aic_backend callbacks, so the whole guest-visible behaviour is
// host-testable. See uefi/notes/vgic.md for the design and documented
// simplifications; all AIC offsets/semantics referenced there are documented.

#include "arm_cpu_regs.h" // ICH_LR_* field layout of the hardware backend
#include "types.h"

#define VGIC_MAX_CPUS 32
#define VGIC_NR_SGI   16
#define VGIC_NR_PPI   16
#define VGIC_MAX_SPIS 992 // INTIDs 32..1023

#define VGIC_INTID_SPI_BASE 32
#define VGIC_SPURIOUS_INTID 1023

#define VGIC_MAX_ACTIVE 16

// GICD offsets (GICv3 architecture; values, not AIC addresses).
#define VGIC_GICD_CTLR          0x0000
#define VGIC_GICD_TYPER         0x0004
#define VGIC_GICD_IIDR          0x0008
#define VGIC_GICD_IGROUPR_BASE  0x0080
#define VGIC_GICD_ISENABLER_BASE 0x0100
#define VGIC_GICD_ICENABLER_BASE 0x0180
#define VGIC_GICD_ISPENDR_BASE  0x0200
#define VGIC_GICD_ICPENDR_BASE  0x0280
#define VGIC_GICD_ISACTIVER_BASE 0x0300 // active bitmap banks, word n = INTIDs 32n..
#define VGIC_GICD_ICACTIVER_BASE 0x0380 // write-only companion: write-1 clears active
#define VGIC_GICD_IPRIORITYR_BASE 0x0400
#define VGIC_GICD_ICFGR_BASE    0x0C00 // ICFGRn at 0xC00+4n, 16 INTIDs per register
#define VGIC_GICD_IROUTER_BASE  0x6000 // IROUTERn at 0x6000+8n, n = INTID
#define VGIC_GICD_PIDR4         0xFFD0 // CoreLink ID banks (QEMU gicv3_idreg layout)
#define VGIC_GICD_PIDR0         0xFFE0
#define VGIC_GICD_CIDR0         0xFFF0

// GICR redistributor frame offsets (per-CPU redistributor view).
#define VGIC_GICR_RD_CTLR       0x00000 // RD frame
#define VGIC_GICR_IIDR          0x00004
#define VGIC_GICR_TYPER         0x00008
#define VGIC_GICR_WAKER         0x00014
#define VGIC_GICR_PROPBASER     0x00070
#define VGIC_GICR_PENDBASER     0x00078
#define VGIC_GICR_PIDR4         0x0FFD0
#define VGIC_GICR_PIDR0         0x0FFE0
#define VGIC_GICR_CIDR0         0x0FFF0

#define VGIC_GICR_FRAME_SIZE    0x20000 // one vCPU's redistributor: RD frame, then SGI frame
#define VGIC_GICR_SGI_FRAME     0x10000 // SGI frame starts here
#define VGIC_GICR_CTLR          0x10000
#define VGIC_GICR_IGROUPR0      0x10080
#define VGIC_GICR_ISENABLER0    0x10100
#define VGIC_GICR_ICENABLER0    0x10180
#define VGIC_GICR_ISPENDR0      0x10200
#define VGIC_GICR_ICPENDR0      0x10280
#define VGIC_GICR_ISACTIVER0    0x10300 // SGI+PPI active bitmap, read-only
#define VGIC_GICR_ICACTIVER0    0x10380 // write-only companion: write-1 clears
#define VGIC_GICR_IPRIORITYR0   0x10400
#define VGIC_GICR_ICFGR0        0x10C00 // SGIs 0..15, fixed edge: reads 0xAAAAAAAA, WI
#define VGIC_GICR_ICFGR1        0x10C04 // PPIs 16..31, reset 0 (level)
#define VGIC_GICR_SGI_PIDR4     0x1FFD0
#define VGIC_GICR_SGI_PIDR0     0x1FFE0
#define VGIC_GICR_SGI_CIDR0     0x1FFF0

// AIC effects the EL2 backend must implement (observation AppleInterruptControllerV3
// §5/§13.6 offsets; the backend maps the flat vector to die/inDie).
struct vgic_aic_backend {
    void *ctx;
    // aicglbcfg (0x280400014) |= 1, emitted on each 0->1 GICD_CTLR Group-1
    // enable transition (the |= 1 itself is idempotent on hardware).
    void (*global_enable)(void *ctx);
    // MaskSet (0x280414400 + die*0x4a00 + (inDie>>5)*4, bit inDie&31): disable.
    void (*mask_set)(void *ctx, u32 vector);
    // MaskClr (0x280414600 + ...): enable, and the AIC EOI (vendor driver interrupt path).
    void (*mask_clear)(void *ctx, u32 vector);
    // ExtIntrCfg low byte (0x280410000 + die*0x4a00 + inDie*4); semantics
    // UNRESOLVED (observation) — prototype carries the target CPU index.
    void (*route)(void *ctx, u32 vector, u8 target);
    // SGI: no AIC register exists (no-aic-ipi-required); the EL2 layer uses
    // the fast-IPI system-register path (IPI_RR_GLOBAL_EL1).
    void (*sgi_raise)(void *ctx, u32 target_cpu, u32 sgi);
    // Optional (NULL: 0): a timestamp for the SGI rings below, the counter the EL2 layer reads.
    u64 (*now)(void *ctx);
};

#define VGIC_SGI_RING 8

// One SGI event: meta packs the fields, time is the backend's clock at the event.
struct vgic_sgi_rec {
    u64 meta;
    u64 time;
};

// meta of a send: bits 0-3 INTID, bit 8 IRM, bits 16-31 the target list.
static inline u64 vgic_sgi_tx_meta(u32 intid, bool irm, u32 list)
{
    return (u64)(intid & 0xf) | (irm ? BIT(8) : 0) | ((u64)(list & 0xffff) << 16);
}

// meta of a fold event: bits 0-3 INTID, bits 8-9 the LR state the fold saw (ICH_LR_STATE >> 62), bit 16 the fill had loaded it pending
// (consumed), bit 17 the model held it pending (before the fold).
static inline u64 vgic_sgi_fold_meta(u32 intid, u64 lr_state, bool loaded_pending, bool model_pending)
{
    return (u64)(intid & 0xf) | ((lr_state >> 62) << 8) | (loaded_pending ? BIT(16) : 0) | (model_pending ? BIT(17) : 0);
}

struct vgic_config {
    u32 num_cpus;    // 1..VGIC_MAX_CPUS
    u32 irqs_per_die; // AIC P (CAP0[15:0] per kext; conflict open, see notes)
    u32 spi_count;   // total INTIDs including 0..31; multiple of 32, 32..1024
    u32 spi_vector_base; // first AIC flat vector allocated to SPIs
    const u32 *cpu_vectors; // per-CPU AIC vector (OPENBOOT_EXT_AIC.Vectors)
    const u64 *cpu_mpidrs;  // per-CPU MPIDR_EL1; GICR affinity and SGI/
                            // IROUTER target mapping derive from these
};

struct vgic_spi_state {
    u8  priority;   // lower value = higher priority (GIC semantics)
    u8  enabled;
    u8  group;      // IGROUPR (stored only; single security state)
    u8  line;       // device line level
    u8  sw_pending; // ISPENDR-set software pending
    u8  active;     // acknowledged, not yet EOIR'd
    u8  target;     // resolved vCPU index, 0xff = IROUTER affinity unmatched
    u8  edge;       // ICFGR bit[2n+1]: edge-triggered (level follows the line when clear)
    u8  latched;    // edge-triggered pending, set by a rising line, cleared by IAR/ICPENDR
    u8  active_cpu; // the vCPU that acknowledged it: its LRs carry the active state until its EOI, wherever IROUTER points by then
    u8  repend;     // pended again (edge, ISPENDR) while the pending state was already in an LR: the fold that sees that LR taken keeps it pending
    u32 route_aff;  // architectural IROUTER affinity value (readback)
    u32 n_raise;    // diagnostics: rising edges of the line (an edge SPI: MSIs forwarded; a level SPI: assertions)
    u32 n_taken;    // diagnostics: acknowledgements a fold found (LR loaded pending, pending no more)
};

// Diagnostics of the SPI paths (`monitor vgic stats`), counted under the caller's lock. None is an error by itself; each names a case
// in which an interrupt was once lost or stuck.
struct vgic_spi_diag {
    u64 edges;        // rising edges latched on edge SPIs
    u64 merged;       // of them: the latch was already set and in no LR (two edges, one interrupt: architectural)
    u64 repend;       // of them: the latch was set and already in an LR (kept for a second delivery)
    u64 kept;         // folds that kept such a latch (the LR had been taken)
    u64 level_pulse;  // vgic_spi_pulse on a level-configured SPI: nothing latched, the pulse is gone
    u64 unrouted;     // rising edges on an SPI that is disabled or has no target vCPU (stays latched)
    u64 retarget_busy; // IROUTER writes that moved an SPI while it was active or in an LR
    u64 fold_foreign; // LRs folded on a vCPU the SPI is no longer routed to
    u64 active_foreign; // fills that kept an active SPI on the vCPU that acknowledged it although it is routed elsewhere
    u64 eoicount_miss; // EOIcount completions with no active interrupt outside the LRs to give them to
    u64 lr_overflow;  // candidates a fill had no LR for
};

#define VGIC_LOADED_WORDS 32 // 1024 INTIDs

struct vgic_cpu_state {
    u32 pmr; // ICC_PMR low 8 bits; 0 masks everything, 0xff allows all
    bool igrpen1;
    u8 sgi_priority[VGIC_NR_SGI];
    u8 ppi_priority[VGIC_NR_PPI];
    u32 sgi_pending; // bit s = SGI s pending
    // bit n of loaded[n/32] = INTID n went into an LR as pending at the last fill (rebuilt by every fill, cleared per INTID by the fold
    // that sees the LR leave pending). Only such an LR may consume the pending latch: one loaded active only never carried it.
    u32 loaded[VGIC_LOADED_WORDS];
    u32 sgi_repend;  // bit s = SGI s was sent again while its bit was set and loaded: the fold must not consume it
    u32 sgi_active;  // bit s = SGI s active (hardware LR backend; the fallback uses the stack)
    u32 ppi_enabled;
    u32 ppi_group;     // stored only
    u32 ppi_line;      // device line level
    u32 ppi_sw_pending;
    u32 ppi_latched;   // edge-triggered pending (ICFGR1), set by a rising line
    u32 ppi_active; // acknowledged PPIs
    u16 active_intids[VGIC_MAX_ACTIVE];
    u8 active_prios[VGIC_MAX_ACTIVE];
    u32 active_count;
    u32 sgi_edge;  // ICFGR0 map, reset all-edge (0xffff)
    u32 ppi_edge;  // ICFGR1 map, reset level (0)
    u64 propbaser; // RD frame, stored only (no LPI/ITS in the model)
    u64 pendbaser; // RD frame, stored only
};

struct vgic {
    struct vgic_config cfg;
    struct vgic_aic_backend backend;
    bool gicd_enabled;
    u32 gicd_ctlr; // GICD_CTLR written control bits; RWP (bit 31) reads 0
    struct vgic_spi_state spi[VGIC_MAX_SPIS];
    struct vgic_cpu_state cpu[VGIC_MAX_CPUS];
    // Diagnostics per vCPU, kept outside vgic_cpu_state so vgic_cpu_reset (CPU_OFF) does not clear them: SGIs loaded into an LR as
    // pending (vgic_lr_fill, once per fill, so an unacknowledged SGI counts again at each refill) and SGIs the guest acknowledged
    // (vgic_lr_fold: LR no longer pending while the model had it pending, once per delivery).
    u64 sgi_lr[VGIC_MAX_CPUS];
    u64 sgi_taken[VGIC_MAX_CPUS];
    // SGIs a fold found pending on an LR that was loaded active only and left pending (the second send during the handler: the old fold
    // erased these). Counts the defect pattern, not a loss.
    u64 sgi_kept[VGIC_MAX_CPUS];
    // The last VGIC_SGI_RING SGI events per vCPU, oldest overwritten (G3 diagnostics, read by the vCPU's own core under the vGIC lock).
    // sgi_tx: an SGI1R write by that vCPU (vgic_sgi_tx_meta: intid, IRM, target list; time). sgi_fold: an SGI the vCPU's fold found
    // consumed (loaded pending, LR no longer pending) or kept (not loaded pending, latch set) (vgic_sgi_fold_meta). *_n counts all events.
    struct vgic_sgi_rec sgi_tx[VGIC_MAX_CPUS][VGIC_SGI_RING];
    struct vgic_sgi_rec sgi_fold[VGIC_MAX_CPUS][VGIC_SGI_RING];
    u64 sgi_tx_n[VGIC_MAX_CPUS];
    u64 sgi_fold_n[VGIC_MAX_CPUS];
    struct vgic_spi_diag diag;
};

bool vgic_init(struct vgic *g, const struct vgic_config *cfg, const struct vgic_aic_backend *backend);

// Distributor and redistributor MMIO model. read32 returns 0 for
// unimplemented offsets; write32 returns false for unimplemented offsets.
// read64/write64 cover the 64-bit registers (GICD IROUTER; GICR
// TYPER/PROPBASER/PENDBASER). RAZ/WI subranges (e.g. GICD bitmap word 0,
// private INTIDs 0..31, ICFGR words 0..1) read 0 and accept writes with no
// effect. ICFGR bit[2n+1] selects edge triggering for INTID n (SGI word
// resets all-edge); a rising edge of an edge-triggered line latches pending
// until IAR or ICPENDR, a level line re-pends after EOI while asserted.
// GICR window offset -> (vCPU, offset in its VGIC_GICR_FRAME_SIZE frame): the frames are contiguous, one per vCPU,
// in vCPU order (GICR_TYPER.Last is on the final one). False beyond num_cpus frames.
bool vgic_gicr_frame(u32 off, u32 num_cpus, u32 *cpu, u32 *frame_off);
u32 vgic_gicd_read32(struct vgic *g, u32 offset);
bool vgic_gicd_write32(struct vgic *g, u32 offset, u32 val);
/*
 * Byte accesses to the priority registers (IPRIORITYR is byte-addressable per
 * GICv3; Windows programs it with byte stores). The aligned word is read and
 * the addressed byte extracted; a write read-modifies-writes only that byte.
 * Offsets outside the IPRIORITYR byte range read 0 / fail closed. There are no
 * halfword accessors: where the architecture permits only word accesses the
 * EL2 layer rejects 2-byte aborts before reaching the model.
 */
u8 vgic_gicd_ipriority_read8(struct vgic *g, u32 offset);
bool vgic_gicd_ipriority_write8(struct vgic *g, u32 offset, u8 val);
u8 vgic_gicr_ipriority_read8(struct vgic *g, u32 cpu, u32 offset);
bool vgic_gicr_ipriority_write8(struct vgic *g, u32 cpu, u32 offset, u8 val);
u64 vgic_gicd_read64(struct vgic *g, u32 offset);
bool vgic_gicd_write64(struct vgic *g, u32 offset, u64 val);
u32 vgic_gicr_read32(struct vgic *g, u32 cpu, u32 offset);
bool vgic_gicr_write32(struct vgic *g, u32 cpu, u32 offset, u32 val);
u64 vgic_gicr_read64(struct vgic *g, u32 cpu, u32 offset);
bool vgic_gicr_write64(struct vgic *g, u32 cpu, u32 offset, u64 val);

// CPU interface (ICC_* system register semantics). Software fallback only:
// the production EL2 path services local ICC accesses with the hardware ICH
// and must never call these.
u32 vgic_icc_iar1(struct vgic *g, u32 cpu);
void vgic_icc_eoir1(struct vgic *g, u32 cpu, u32 intid);
u32 vgic_icc_hppir1(struct vgic *g, u32 cpu);
u32 vgic_icc_rpr(struct vgic *g, u32 cpu);
void vgic_icc_pmr_write(struct vgic *g, u32 cpu, u32 val);
void vgic_icc_igrpen1_write(struct vgic *g, u32 cpu, bool enable);
// ICC_SGI1R_EL1 architectural decode: INTID[27:24], TargetList[15:0]
// (Aff0 bits), Aff1[23:16], Aff2[39:32], Aff3[55:48], IRM[40]. Targets are
// the vCPUs whose MPIDR-derived affinity matches; Aff3 is rejected (T6050
// ICH_VTR.A3V=0). Every target's SGI pends; only a target other than the
// sender gets the sgi_raise doorbell, a self-SGI reaches the guest through
// the sender's next LR fill (spec 6.4). Unlike the ICC functions above this
// one is the production path: SGI1R writes trap to EL2 architecturally.
// Returns what the write reached, as VGIC_SGI_* bits.
#define VGIC_SGI_SELF      BIT(0) // the sender's own vCPU was a target
#define VGIC_SGI_UNMATCHED BIT(1) // the write named a PE that is no vCPU (a TargetList bit or
                                  // affinity no vCPU carries, IRM with no other vCPU, Aff3)
u32 vgic_icc_sgi1r_write(struct vgic *g, u32 cpu, u64 val);

// Device side: level-triggered source lines into the emulator.
void vgic_spi_set_line(struct vgic *g, u32 spi, bool level);
// One MSI: the line up and down again. An edge SPI latches it; on a level-configured one nothing stays (counted in diag.level_pulse).
void vgic_spi_pulse(struct vgic *g, u32 spi);
// Bit c set: vCPU c's latest fill put the INTID into an LR as pending and no fold has seen it leave that state yet.
u32 vgic_loaded_cpus(const struct vgic *g, u32 intid);
// True iff the SPI is enabled, the distributor is enabled and the SPI is routed to a vCPU; *cpu is that vCPU, the one vgic_lr_fill loads it for.
bool vgic_spi_target_cpu(const struct vgic *g, u32 spi, u32 *cpu);
void vgic_ppi_set_line(struct vgic *g, u32 cpu, u32 ppi, bool level);

//
// Hardware List Register backend (spec 5.1, 6.3). The model keeps the
// per-interrupt enable/pending/active/priority state; the hardware ICH owns
// VMCR (PMR, BPR, group enables), the active priorities and the LRs. Nothing
// here reads or writes the software ICC state above (pmr, igrpen1, the active
// stack). LRs are purely virtual (no HW bit) and always Group 1.
//

#define VGIC_NR_LR 8

// Transport copy of one vCPU's ICH state across a world switch: the exit
// stores it, the entry writes it back. Never an input of the model or of any
// eligibility decision. An lr[] entry of 0 is an empty LR (every loaded LR
// has the Group bit set).
struct vgic_ich_shadow {
    u64 hcr; // ICH_HCR_EL2 while the guest runs; the exit runs with En clear
    u64 vmcr, ap0r0, ap1r0;
    u64 misr, elrsr; // exit-time snapshots, taken before En is cleared
    u64 lr[VGIC_NR_LR];
};

// Per-interrupt state as the LR fold sees it. set_active touches only the
// interrupt's active bit. set_pending(true) sets the software-pending latch;
// set_pending(false) consumes the software and edge latches, while a level
// line keeps the interrupt pending for as long as it is asserted.
void vgic_irq_set_active(struct vgic *g, u32 cpu, u32 intid, bool active);
void vgic_irq_set_pending(struct vgic *g, u32 cpu, u32 intid, bool pending);
// Pending, not active, enabled, targeting `cpu`, Group 1 enabled in the
// distributor, and its priority strictly below `priority` (a PMR-style mask).
bool vgic_irq_eligible(struct vgic *g, u32 cpu, u32 intid, u8 priority);
// The WFI wake test of `cpu` (spec 12.1): some interrupt is eligible below
// the idle priority 0xff, deliverable by the same definition vgic_lr_fill
// loads pending LRs by. The guest's priority mask lives in the hardware
// VMCR/APRs and is not consulted: a masked interrupt ends the wait early (a
// WFI may complete spuriously), never late.
bool vgic_wfi_pending(struct vgic *g, u32 cpu);

// A vCPU that stops (PSCI CPU_OFF) or starts: its redistributor bank back to the reset state, so a pended SGI, a latched PPI or an
// enable of the previous run cannot reach the next one. The distributor and the other banks stay.
void vgic_cpu_reset(struct vgic *g, u32 cpu);

// Folds the LRs read at a guest exit into the model; an LR whose ELRSR bit is
// set holds no interrupt any more, whatever its state bits say. Returns the
// number of LRs whose interrupt the guest acknowledged or completed.
u32 vgic_lr_fold(struct vgic *g, u32 cpu, const u64 lr[VGIC_NR_LR], u64 elrsr);
// Rebuilds all LRs from the model for the next guest entry: active interrupts
// first, then pending ones, each by priority and then INTID; level-triggered
// interrupts carry the EOI maintenance bit. Returns the number loaded.
u32 vgic_lr_fill(struct vgic *g, u32 cpu, u64 lr[VGIC_NR_LR]);

// The ICH registers a guest entry writes, in write order (spec 6.3): AP0R0,
// AP1R0, LR0..7, VMCR, then ICH_HCR from the shadow — En last.
enum vgic_ich_reg {
    VGIC_ICH_AP0R0,
    VGIC_ICH_AP1R0,
    VGIC_ICH_LR0,
    VGIC_ICH_VMCR = VGIC_ICH_LR0 + VGIC_NR_LR,
    VGIC_ICH_HCR,
    VGIC_ICH_ENTER_WRITES
};

struct vgic_ich_write {
    u32 reg; // enum vgic_ich_reg
    u64 val;
};

void vgic_ich_enter_writes(const struct vgic_ich_shadow *s, struct vgic_ich_write w[VGIC_ICH_ENTER_WRITES]);

// Folds ICH_HCR_EL2.EOIcount: the guest completed `count` interrupts that held
// no LR. EOImode 0 completes in priority order, so the highest-priority active
// interrupts not in lr[] are deactivated, ties by INTID. Returns how many were.
u32 vgic_eoicount_fold(struct vgic *g, u32 cpu, const u64 lr[VGIC_NR_LR], u32 count);

//
// Maintenance service (spec 6.3). On the M5 maintenance is a physical EL2 IRQ
// (P0, docs-src/m5/hardware-results.md). Every exit folds the LRs and every entry refills them,
// so each known cause is serviced the same way: fold, resample, refill.
//

// The ICH_MISR_EL2 causes the service knows: EOI, underflow, LR entry not
// present, no pending.
#define VGIC_MAINT_CAUSES (ICH_MISR_EOI | ICH_MISR_U | ICH_MISR_LRENP | ICH_MISR_NP)

// How many of each known cause an exit-time ICH_MISR_EL2 reports: 1 for every
// cause bit it carries (a combined MISR counts each of them), 0 for the rest.
// A bit outside VGIC_MAINT_CAUSES counts nowhere: vgic_irq_classify reports it.
struct vgic_maint_cnt {
    u8 eoi, uie, lrenpie, npie;
};
struct vgic_maint_cnt vgic_maint_decode(u64 misr);

enum vgic_irq_kind {
    VGIC_IRQ_MAINT,         // maintenance with known causes only
    VGIC_IRQ_MAINT_UNKNOWN, // maintenance with a cause outside VGIC_MAINT_CAUSES
    VGIC_IRQ_UNCLEARED,     // MISR was still set after the previous entry's refill
    VGIC_IRQ_OTHER,         // not maintenance: the ICH is off or MISR is clear
};

// One physical IRQ: `misr` is the exit-time ICH_MISR_EL2, `entry_misr` the
// value read right after the previous entry's ICH_HCR write.
enum vgic_irq_kind vgic_irq_classify(bool ich_on, u64 misr, u64 entry_misr);

// After this many physical IRQs in a row that were not expected maintenance,
// with no synchronous exit between them, EL2 stops loudly instead of
// livelocking (spec 6.7 storm guard, spec 10).
#define VGIC_IRQ_STREAK_BOUND 64

// Counts one physical IRQ into *streak. Expected maintenance resets it to 0,
// any other kind adds one. True when *streak reaches VGIC_IRQ_STREAK_BOUND.
bool vgic_irq_streak(u32 *streak, enum vgic_irq_kind kind);

#endif
