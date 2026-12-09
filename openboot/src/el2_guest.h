/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 layer under a guest at EL1: vectors, entry and the frame of the last guest exception
 * (spec 5.1, 5.4, 5.5). el2_guest.c is the runtime, el2_guest_asm.S the vectors and the entry.
 */

#ifndef EL2_GUEST_H
#define EL2_GUEST_H

/*
 * Offsets into struct el2_vcpu (el2_vcpu.h) and el2_frame used by el2_guest_asm.S; el2_guest.c checks them. The frame is at
 * offset 0 and host_sp right behind it, so both are small immediates; the stack top is far out (the status page and the PC
 * sampler lie before the stack) and the assembly builds it with mov/movk instead of one add immediate.
 */
#define EL2_FRAME_ELR       248
#define EL2_STATE_HOST_SP   280
#define EL2_STATE_STACK_TOP 70624 /* the H2 TSO fields grew struct el2_vcpu; el2_guest.c's static_assert pins it */
/* struct el2_vcpu: irq_streak (u32) and status.pmu_fast (u64), both written by the PMU fast path of the sync vector; el2_guest.c checks them */
#define EL2_VCPU_IRQ_STREAK 640
#define EL2_VCPU_PMU_FAST   4400
/* struct el2_vcpu: the time (CNTPCT) from which the sync vector takes the slow path (fast_deadline), and status.sync_fast / status.fast_forced */
#define EL2_VCPU_FAST_DEADLINE 648
#define EL2_VCPU_SYNC_FAST     4408
#define EL2_VCPU_FAST_FORCED   4416
#define EL2_VCPU_ERET_FAST     4424

#define EL2_TICK_MS 10 /* the CNTHP period: the runtime re-arms it by this much, the launch arms it first */

/* The guest of the two-core fast-IPI rows: hvc #0xE4 (ready), WFI, then hvc #0xE1 with x0 =
 * ICH_PROBE_WFI_MARKER — the forward-progress evidence and the doorbell row's expected return. */
#define ICH_PROBE_WFI_MARKER 0x51

/* el2_status.policy and the launch line: the one switch of the runtime. */
#define EL2_POLICY_PMU_TRAP  BIT(0) /* HACR_EL2 bit 56 traps the PMU to EL2 */
#define EL2_POLICY_PMU_CATCH BIT(1) /* HVC proxy vectors: EL2 completes a PMU UNDEF and forwards other exceptions */
/* No PMU trap register on the M5 (G1, HACR/MDCR probes): the proxy vector is the PMU handler of the guest. */
#define EL2_GUEST_POLICY EL2_POLICY_PMU_CATCH

#ifndef __ASSEMBLER__

#define OPENBOOT_PC_SAMPLER_STANDALONE
#include "../../uefi/OpenBootPkg/Include/OpenBootPcSampler.h"
#include "el2_guest_cfg.h"
#include "el2_status.h"
#include "types.h"

struct el2_frame {
    u64 x[31];
    u64 elr, spsr, esr, far;
};

/* struct el2_vcpu and struct el2_vm are in el2_vcpu.h; the boot core's vCPU is the global `el2_state`. */

/*
 * The vector table while a guest runs, and the stubs el1_probe runs as a guest: el2_selftest_stub
 * to el1_stubs_end is one block of code, cleaned to PoC as a whole.
 */
extern char el2_guest_vectors[], el2_selftest_stub[], el1_stubs_end[];
extern char el1_stub_counter[], el1_stub_ids[], el1_stub_timers[], el1_stub_cntv[], el1_stub_spin[];
extern char el1_stub_pmccntr[], el1_stub_pmcr_w[], el1_stub_reset[], el1_stub_sprr[], el1_stub_s2_pmu[];
/* The guests of "monitor ichprobe": one bounded ICC/timer access each (ich_probe_hw.h). */
extern char el1_stub_ich_iar[], el1_stub_ich_eoi[], el1_stub_ich_pmr[], el1_stub_ich_sgi[],
    el1_stub_ich_cntp[], el1_stub_ich_tall1[];
/* The guest of the two-core fast-IPI rows: ready-HVC, WFI, return-HVC (el2_guest.h above). */
extern char el1_stub_ich_wfi[];
/* The EL1 vector table that turns an exception into `hvc #0x1n` (exception_asm.S). */
extern char _el1_vectors_start[];
#define EL1_VECTORS_SIZE 0x800

/*
 * el2_guest_run returns the guest's x0 from `hvc #0xE1`, or EL2_RUN_ERR | code when the guest took
 * an exception first:
 *   EL2_RUN_ERR_EL1_EXC(n): `hvc #0x10 + n` from _el1_vectors_start, ESR/ELR/FAR_EL12 in status
 *   EL2_RUN_ERR_UNEXPECTED: anything else taken at EL2, ESR/ELR/FAR_EL2 in status
 *   EL2_RUN_ERR_BOUND: el1probe only, see el1_probe_fiq
 */
#define EL2_RUN_ERR            0xE12E000000000000ULL
#define EL2_RUN_ERR_EL1_EXC(n) (EL2_RUN_ERR | (n))
#define EL2_RUN_ERR_UNEXPECTED (EL2_RUN_ERR | 0x100)
#define EL2_RUN_ERR_BOUND      (EL2_RUN_ERR | 0x101) /* el1probe: the row ran past its bound */
#define EL2_RUN_FAILED(ret)    (((ret) >> 48) == (EL2_RUN_ERR >> 48))

/*
 * The only writer of the guest's registers, in two parts. el2_vm_prepare is the VM's, once, on the first vCPU: it builds the
 * stage-2 map (r->vttbr is replaced by its root), builds the vGIC model for `cpus` vCPUs (the selftests pass 1) and keeps the
 * registers as the snapshot every vCPU copies; hw_mpidr[i] (MPIDR_EL1 & 0xFFFFFF of the core of vCPU i, NULL for the selftests) gives each
 * vCPU the MPIDR it reads. el2_vcpu_prepare is the calling core's: its EL2 registers from the snapshot with its own MIDR (el2_vcpu_regs_for),
 * its EL1 registers from e; it saves the host's HCR, CNTHCTL, HACR, VBAR_EL2, HFGWTR, HFGITR and SPRR_CONFIG_EL1, which it
 * sets to 0 before the guest's TLB is invalidated.
 */
void el2_vm_prepare(const struct el2_guest_regs *r, u32 cpus, const u64 *hw_mpidr);
void el2_vcpu_prepare(const struct el1_entry_regs *e);
/* Both on the calling core, which becomes the owner of the global `el2_state` (the selftests and ichprobe's harness). */
void el2_guest_prepare(const struct el2_guest_regs *r, const struct el1_entry_regs *e);
/* After el2_guest_prepare: turns the PMU catch on for this guest (a launched guest gets it from EL2_GUEST_POLICY). */
void el2_guest_catch_vectors(void);
/* Arms this core's CNTHP tick, first deadline one period out. */
void el2_guest_arm_tick(void);
#ifdef OB_PROF
/* The IPA of a guest VA through the current vCPU's stage 1 (AT S1E1R, PAR_EL1 put back); 0 when it does not translate. el2_prof.c only. */
u64 el2_guest_va_to_ipa(u64 va);
#endif
/* Park (DAIF masked, no print) if the fatal latch's owner has halted this vCPU; for a core about to enter the guest. */
void el2_halt_park_if_halted(void);
/* SYSTEM_OFF (psci_plat.c): halts the guest's other vCPUs and marks this one dead, as a fatal does, so that nothing else draws. */
void el2_guest_stop_others(void);
/* Puts back what el2_guest_prepare saved (selftest); VM_TMR_FIQ_ENA_EL2 goes to 0 as on a guest exit. */
void el2_guest_restore_host(void);
/* Selftest: erets into the prepared guest and comes back on its `hvc #0xE1`. */
u64 el2_guest_run(void);
/* UEFI: erets into the prepared guest, never returns. */
void __attribute__((noreturn)) el2_guest_enter(void);
/*
 * Starts UEFI at EL1h: SEC at entry with the handoff in x0 and the stack top as SP_EL1, MMU off, the
 * DAIF bits masked, the EL2 runtime resident and ticking. The caller has cleaned the FD, the handoff
 * and the log ring to PoC. wb_size != 0 turns HCR_EL2.FWB on and stage 2 forces [wb_base, wb_base +
 * wb_size) Normal write-back (the GOP shadow; the caller checked the core has FEAT_S2FWB). Never returns.
 *
 * zc, when not NULL, is the zero-copy GOP: stage 2 makes [fb_base, fb_base + fb_size) Normal non-cacheable (fb_size 0
 * leaves it to wb_base, the write-back A/B) and takes [pool_base, pool_base + pool_size), the DCP's pool, away from
 * the guest altogether. All of them whole 2 MiB blocks (uefi_launch checked). The pool must never be guest-writable:
 * when stage 2 refuses either change the launch stops with a console line and the core parks.
 */
struct el2_guest_zc {
    u64 fb_base, fb_size;
    u64 pool_base, pool_size;
};

/*
 * Reserves the pool of tables that stage-2 splits take after the static ones, sized from the RAM window
 * [win_base, win_base + win_size) the guest is given (el2_s2_pool_tables_for), 4 KiB aligned, from the heap. The block
 * must lie in DRAM below the window, clear of the image and of the heap holes (the allocator itself never fails softly and
 * can place a block past a hole); otherwise -ENOMEM and a console line with the size and the address, and the launch must
 * not go on. Calling it again keeps the pool when it is big enough, else frees it and reserves a bigger one.
 * el2_guest_s2_pool_print says where it is.
 */
int el2_guest_s2_pool_reserve(u64 win_base, u64 win_size);
/*
 * Reserves the heap block of the vCPU structs for a guest of up to `cpus` vCPUs whose boot core is `boot` (all but the boot
 * core's), the way the split pool is reserved: 16 KiB aligned, range-checked against the window and the image and not moved by a
 * heap hole, refused with -ENOMEM before anything irreversible (a refused block is given back). A block kept from an earlier
 * prepare is reused when it is big enough and still clear of the window. Nothing is allocated for one vCPU. The launch only
 * fills the vCPU table from this block, so it allocates nothing after the window check.
 */
int el2_guest_vcpus_reserve(u32 cpus, u32 boot, u64 win_base);
/* The split pool and the vCPU block lie in the heap: EL2 runs from them, so el2_owned_ranges lists them. false when none is reserved. */
bool el2_guest_s2_pool_range(u64 *base, u64 *size);
bool el2_guest_vcpus_range(u64 *base, u64 *size);
/* Whether the reserved block holds the structs a guest of `cpus` vCPUs on `boot` needs. */
bool el2_guest_vcpus_cover(u32 cpus, u32 boot);
void el2_guest_s2_pool_print(void);

#ifdef OB_DCPX
/* OB_DCPX=1: what stage 2 takes from the guest because a dcpext session's DMA or registers reach it (dcpx_el2_hide_prepare: pools, every table
 * page of the sessions' DARTs, their register pages). A launch without a plan that holds every latched session does not run: the core parks. */
struct dcpx_hide_plan;
struct el2_guest_hide {
    const struct dcpx_hide_plan *plan;
};
#endif

void __attribute__((noreturn)) el2_guest_launch_uefi(u64 entry, u64 handoff, u64 stack_top, u64 wb_base,
                                                     u64 wb_size, const struct el2_guest_zc *zc
#ifdef OB_DCPX
                                                     , const struct el2_guest_hide *hide
#endif
                                                     );

/* Abandons the EL2 stack and returns ret from the el2_guest_run that entered the guest. */
void __attribute__((noreturn)) el2_guest_return(u64 ret);

/* Called by the lower-EL vectors with the frame of this core's vCPU, which is restored from when they return. */
/* NVME_MED builds only: guest data accesses to the unmapped real ANS and SART pages so far. */
u64 el2_guest_real_ans_touch(void);

void el2_guest_sync(struct el2_frame *f);
void el2_guest_fiq(struct el2_frame *f);
void el2_guest_irq(struct el2_frame *f);
void el2_guest_serr(struct el2_frame *f);
void el2_guest_aarch32(struct el2_frame *f); /* the four AArch32 entries */

/* The world switch of the vectors (spec 6.3): exit after the frame is saved and before the
 * handler (the vector passes the frame and the handler it is about to call), enter before the
 * frame is restored for the ERET, the first entry included. */
void el2_guest_world_exit(struct el2_frame *f, void (*handler)(struct el2_frame *f));
void el2_guest_world_enter(void);

/* The first Windows GIC access (the vGIC's lazy activation): the UEFI timer path is retired and
 * both guest timers become vGIC PPIs (spec 6.5). */
void el2_guest_timer_handoff(void);

#endif

#endif
