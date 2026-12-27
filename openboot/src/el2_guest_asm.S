/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Vectors, entry and exit of the EL2 layer under a guest at EL1 (spec 5.5). While a guest runs
 * VBAR_EL2 points at el2_guest_vectors: a fault in the EL2 runtime itself still takes the old
 * dump-and-park paths of exception_asm.S, a lower-EL exception saves the guest into the frame of the
 * core's vCPU and calls el2_guest_sync/fiq/irq/serr (the AArch32 entries: el2_guest_aarch32),
 * bracketed by the world switch el2_guest_world_exit/enter. The vCPU is el2_vcpu_ptr[TPIDR_EL2] and
 * the frame is its first member, so that pointer addresses the frame.
 */

#include "el2_guest.h"
#include "el2_pmu_fast.h"

.extern _v_sp0_sync
.extern _v_sp0_irq
.extern _v_sp0_fiq
.extern _v_sp0_serr

.macro current_el_vec target
    b \target
    .balign 0x80
.endm

/* \dst = this core's struct el2_vcpu (el2_vcpu_ptr[TPIDR_EL2]); \tmp is clobbered, and may not be \dst. */
.macro this_vcpu dst, tmp
    mrs \dst, tpidr_el2
    adrp \tmp, el2_vcpu_ptr
    add \tmp, \tmp, :lo12:el2_vcpu_ptr
    ldr \dst, [\tmp, \dst, lsl #3]
.endm

.macro lower_el_vec handler
    msr pan, #0
    stp x0, x1, [sp, #-16]!
    adrp x1, \handler
    add x1, x1, :lo12:\handler
    b el2_guest_trap
    .balign 0x80
.endm

/* The synchronous lower-EL vector: the PMU fast path first, everything it does not complete takes the common entry unchanged. */
.macro lower_el_sync_vec
    msr pan, #0
    stp x0, x1, [sp, #-16]!
    b el2_guest_sync_fast
    .balign 0x80
.endm

/* The entry of every fast path: it enters here with x0, x1 on the stack. Not launched (selftests, probes, host): the full path. Else x2, x3 are pushed and x0 = the
 * vCPU. The time bound: past the vCPU's deadline the exit takes the full path, whose tail does what rides on exits (the NVMe completion poll, the vGIC refill). */
.macro fast_gate
    adrp x1, el2_pmu_fast_on
    ldrb w1, [x1, :lo12:el2_pmu_fast_on]
    cbz w1, .Lpmu_miss
    stp x2, x3, [sp, #-16]!
    this_vcpu x0, x1
    ldr x1, [x0, #EL2_VCPU_FAST_DEADLINE]
    mrs x2, cntpct_el0
    cmp x2, x1
    b.hs .Lfast_forced
    str wzr, [x0, #EL2_VCPU_IRQ_STREAK] // a sync exit ends a run of unexpected IRQs
.endm

.text
.balign 0x800
.globl el2_guest_vectors
el2_guest_vectors:
    current_el_vec _v_sp0_sync      // current EL, SP0
    current_el_vec _v_sp0_irq
    current_el_vec _v_sp0_fiq
    current_el_vec _v_sp0_serr

    current_el_vec _v_sp0_sync      // current EL, SPx
    current_el_vec _v_sp0_irq
    current_el_vec _v_sp0_fiq
    current_el_vec _v_sp0_serr

    lower_el_sync_vec               // lower EL, AArch64, synchronous: el2_guest_sync_fast, then el2_guest_sync
    lower_el_vec el2_guest_irq
    lower_el_vec el2_guest_fiq
    lower_el_vec el2_guest_serr

    lower_el_vec el2_guest_aarch32  // lower EL, AArch32: none exists, el2_fatal
    lower_el_vec el2_guest_aarch32
    lower_el_vec el2_guest_aarch32
    lower_el_vec el2_guest_aarch32

/*
 * The PMU fast path. Windows reads PMCCNTR_EL0 in its exception
 * entries and the M5 has no PMU: the read UNDEFs into the guest's own vector, whose first word is an `hvc #0x10 + slot` of ours
 * (proxy_arm). Here, before anything of the guest is saved, that HVC is completed when it is the proxy of a sync vector, the guest's
 * UNDEF (ESR_EL12.EC 0) read a PMU register (el2_pmu_fast_decode is the model of the decode below): the register gets what the
 * slow path gives it (el2_insn_pmu_emulate), the guest resumes after the instruction with the PSTATE of the UNDEF
 * (ELR_EL12 + 4, SPSR_EL12), and nothing else of it is touched. Anything else — including a failed translation, an address outside
 * DRAM, or no launched guest — goes to el2_guest_sync with x0, x1 on the stack and x1 the handler, exactly as lower_el_vec leaves them.
 * The instruction is fetched through AT S1E1R like guest_ipa(): it reports a failure in PAR_EL1.F and never faults; the guest's
 * PAR_EL1 is put back. x0, x1 are on the stack on entry; x2, x3 are pushed behind them. DAIF is masked on entry and stays so.
 * Counters: el2_exit_* does not see these exits; status.pmu_fast counts them and irq_streak is cleared as a sync exit clears it.
 */
.type el2_guest_sync_fast, @function
el2_guest_sync_fast:
    mrs x0, esr_el2
    lsr x1, x0, #26
    cmp x1, #EL2_FAST_EC_ERET
    b.eq .Leret
    mov x1, #(EL2_PMU_FAST_ESR_HVC_HI << 16)
    eor x1, x1, x0                      // zero above the immediate: EC HVC, IL 1, no ISS bits 24:16
    lsr x0, x1, #16
    cbnz x0, .Lpmu_miss
    sub x1, x1, #EL2_PMU_FAST_HVC_BASE
    cmp x1, #12                         // vector slot 0, 4, 8 or 12: the sync entries
    b.hi .Lpmu_miss
    tst x1, #3
    b.ne .Lpmu_miss
    fast_gate
    mrs x0, s3_5_c5_c2_0                // ESR_EL12
    ubfx x0, x0, #26, #6
    cbnz x0, .Lbounce                   // not an UNKNOWN-class exception
    mrs x0, s3_5_c4_c0_1                // ELR_EL12: the guest's instruction
    mov x1, x0                          // its IPA when the guest MMU is off
    mrs x2, s3_5_c1_c0_0                // SCTLR_EL12
    tbz x2, #0, 1f
    mrs x2, par_el1                     // the guest's, put back below
    at s1e1r, x0
    isb
    mrs x3, par_el1
    msr par_el1, x2
    tbnz x3, #0, .Lpmu_miss_pushed      // PAR_EL1.F: no mapping, or a stage-2 fault
    and x3, x3, #0x0000fffffffff000     // el2_par_to_ipa: GENMASK(47, 12) | (va & 0xfff)
    and x1, x0, #0xfff
    orr x1, x1, x3
1:  movz x2, #EL2_PMU_FAST_DRAM_BASE_HI, lsl #32
    cmp x1, x2
    b.lo .Lpmu_miss_pushed              // el2_s2_in_dram
    adrp x2, el2_pmu_fast_dram_end
    ldr x2, [x2, :lo12:el2_pmu_fast_dram_end]
    cmp x1, x2
    b.hs .Lpmu_miss_pushed
    ldr w3, [x1]                        // the instruction word, as vector_pmu_undef reads it
    and w2, w3, #31                     // x2 = the register to write, 31 for none: a write (L = 0) completes without one
    tbnz w3, #21, 2f
    mov w2, #31
2:  ubfx w0, w3, #20, #12
    orr w0, w0, #2
    cmp w0, #EL2_PMU_FAST_MOVE_HI12
    b.ne .Lpmu_miss_pushed
    tbz w3, #19, .Lpmu_miss_pushed      // op0 2: debug registers
    ubfx w0, w3, #12, #8                // o0 | op1 | CRn
    ubfx w1, w3, #8, #4                 // CRm
    cmp w0, #EL2_PMU_FAST_KEY_PMU_EL0
    b.eq 3f
    cmp w0, #EL2_PMU_FAST_KEY_PMU_EL1
    b.eq 4f
    cmp w0, #EL2_PMU_FAST_KEY_PMEV
    b.ne .Lpmu_miss_pushed
    cmp w1, #8
    b.lo .Lpmu_miss_pushed
    b .Lpmu_zero
4:  cmp w1, #14
    b.ne .Lpmu_miss_pushed
    ubfx w0, w3, #5, #3
    cmp w0, #1
    b.eq .Lpmu_zero
    cmp w0, #2
    b.eq .Lpmu_zero
    cmp w0, #6
    b.ne .Lpmu_miss_pushed
    b .Lpmu_zero
3:  sub w0, w1, #12                     // CRm 12..14
    cmp w0, #2
    b.hi .Lpmu_miss_pushed
    ubfx w0, w3, #5, #3
    cbnz w0, .Lpmu_zero                 // only op2 0 is PMCR_EL0 / PMCCNTR_EL0
    cmp w1, #13
    b.eq 5f
    cmp w1, #12
    b.ne .Lpmu_zero
    mov x3, #EL2_PMU_FAST_PMCR
    b .Lpmu_done
5:  mrs x3, cntpct_el0                  // PMCCNTR_EL0 reads the counter the slow path reads
    b .Lpmu_done
.Lpmu_zero:
    mov x3, #0
.Lpmu_done:
    mrs x0, s3_5_c4_c0_1                // ELR_EL12 + 4, SPSR_EL12: the guest resumes after the instruction, in the PSTATE of the UNDEF
    add x0, x0, #4
    msr elr_el2, x0
    mrs x0, s3_5_c4_c0_0
    msr spsr_el2, x0
    this_vcpu x0, x1
    ldr x1, [x0, #EL2_VCPU_PMU_FAST]
    add x1, x1, #1
    str x1, [x0, #EL2_VCPU_PMU_FAST]
    adr x1, .Lpmu_write
    add x1, x1, x2, lsl #3              // 8 bytes per register: x3 into it, then .Lpmu_ret
    br x1
.balign 8
.Lpmu_write:                            // x0..x3 of the guest are on the stack: those four are written there, the rest directly
    str x3, [sp, #16]
    b .Lpmu_ret
    str x3, [sp, #24]
    b .Lpmu_ret
    str x3, [sp, #0]
    b .Lpmu_ret
    str x3, [sp, #8]
    b .Lpmu_ret
.irp n, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30
    mov x\n, x3
    b .Lpmu_ret
.endr
    b .Lpmu_ret                         // 31: xzr, or a write
    nop
/*
 * A proxy HVC for an exception that is neither a PMU read nor a breakpoint: the guest's own vector is entered the way proxy_enter_vector enters it.
 * The HVC is the first word of the guest's slot; the guest resumes after that word (ELR_EL2 = the record's PC), the word having been performed
 * here (a register written, SP_EL1 lowered, or a branch taken: el2_fast_slot_apply is the model). SPSR_EL2 stays as the HVC left it: EL1h with
 * the PSTATE the guest's exception entry made. The table must be the armed one, VBAR_EL12 the tracked one, and the HVC the one of that slot.
 * x2, x3 are pushed; x0 = ESR_EL12.EC.
 */
.Lbounce:
    cmp x0, #EL2_FAST_EC_BRK
    b.eq .Lpmu_miss_pushed
    adrp x1, el2_fast_vectors
    add x1, x1, :lo12:el2_fast_vectors
    ldar x0, [x1]                       // on: the table behind it is complete
    cbz x0, .Lpmu_miss_pushed
    mrs x0, esr_el2
    and x0, x0, #0xff
    sub x0, x0, #EL2_PMU_FAST_HVC_BASE  // the slot: 0, 4, 8, 12
    ldr x2, [x1, #EL2_FV_VBAR]
    mrs x3, s3_5_c12_c0_0               // VBAR_EL12
    cmp x3, x2
    b.ne .Lpmu_miss_pushed
    add x2, x2, x0, lsl #7              // + slot * 0x80: the HVC's address; ELR_EL2 is the word behind it
    add x2, x2, #4
    mrs x3, elr_el2
    cmp x3, x2
    b.ne .Lpmu_miss_pushed
    add x1, x1, x0, lsl #2              // the slot's record: 16 bytes
    this_vcpu x2, x3
    ldr x3, [x2, #EL2_VCPU_SYNC_FAST]
    add x3, x3, #1
    str x3, [x2, #EL2_VCPU_SYNC_FAST]
    ldr x0, [x1, #(EL2_FV_SLOT + EL2_FV_SLOT_PC)]
    ldr w2, [x1, #(EL2_FV_SLOT + EL2_FV_SLOT_KIND)]
    ldr w3, [x1, #(EL2_FV_SLOT + EL2_FV_SLOT_ARG)]
    msr elr_el2, x0
    cmp w2, #EL2_FAST_KIND_MRS
    b.ne 1f
    mov w2, w3                          // mrs Xarg, sp_el0: the table of the PMU path writes x3 into register x2
    mrs x3, sp_el0
    adr x1, .Lpmu_write
    add x1, x1, x2, lsl #3
    br x1
1:  cmp w2, #EL2_FAST_KIND_SUB
    b.ne .Lpmu_ret                      // a branch: ELR_EL2 is its target
    mrs x1, sp_el1
    sub x1, x1, x3
    msr sp_el1, x1
.Lpmu_ret:
    ldp x2, x3, [sp], #16
    ldp x0, x1, [sp], #16
    eret
/*
 * A trapped ERET (HFGITR_EL2.ERET, set at the launch): the slow path (el2_guest_sync) copies ELR_EL12 and SPSR_EL12 into ELR_EL2 and SPSR_EL2 and calls
 * proxy_arm, which does nothing while the proxy is armed. So with the proxy table published (on: armed, all four sync slots decoded) this is that copy
 * and the return; with it not armed the full path tries to arm it, as before. ERETAA/ERETAB (ESR bit 1) are not handled here either.
 */
.Leret:
    tbnz x0, #1, .Lpmu_miss
    fast_gate
    adrp x1, el2_fast_vectors
    add x1, x1, :lo12:el2_fast_vectors
    ldar x1, [x1]
    cbz x1, .Lpmu_miss_pushed
    ldr x1, [x0, #EL2_VCPU_ERET_FAST]
    add x1, x1, #1
    str x1, [x0, #EL2_VCPU_ERET_FAST]
    mrs x0, s3_5_c4_c0_1                // ELR_EL12
    msr elr_el2, x0
    mrs x0, s3_5_c4_c0_0                // SPSR_EL12
    msr spsr_el2, x0
    b .Lpmu_ret
.Lfast_forced:                          // x0 = the vCPU
    ldr x1, [x0, #EL2_VCPU_FAST_FORCED]
    add x1, x1, #1
    str x1, [x0, #EL2_VCPU_FAST_FORCED]
.Lpmu_miss_pushed:
    ldp x2, x3, [sp], #16
.Lpmu_miss:
    adrp x1, el2_guest_sync
    add x1, x1, :lo12:el2_guest_sync
    b el2_guest_trap

/*
 * x0, x1 are on the stack and x1 is the handler. Both are free to use until the guest's x0, x1 leave the stack for the
 * frame, and the lookup of the vCPU needs both: the handler waits on the stack for it (16 bytes, SP stays aligned).
 */
.type el2_guest_trap, @function
el2_guest_trap:
    str x1, [sp, #-16]!
    this_vcpu x0, x1
    ldr x1, [sp], #16
    stp x2, x3, [x0, #16]
    stp x4, x5, [x0, #32]
    stp x6, x7, [x0, #48]
    stp x8, x9, [x0, #64]
    stp x10, x11, [x0, #80]
    stp x12, x13, [x0, #96]
    stp x14, x15, [x0, #112]
    stp x16, x17, [x0, #128]
    stp x18, x19, [x0, #144]
    stp x20, x21, [x0, #160]
    stp x22, x23, [x0, #176]
    stp x24, x25, [x0, #192]
    stp x26, x27, [x0, #208]
    stp x28, x29, [x0, #224]
    str x30, [x0, #240]
    ldp x2, x3, [sp], #16
    stp x2, x3, [x0, #0]
    mrs x2, elr_el2
    mrs x3, spsr_el2
    stp x2, x3, [x0, #EL2_FRAME_ELR]
    mrs x2, esr_el2
    mrs x3, far_el2
    stp x2, x3, [x0, #(EL2_FRAME_ELR + 16)]
    mov x19, x1                     // the handler: the guest's x19 is already in the frame
    bl el2_guest_world_exit
    this_vcpu x0, x1                // x1 is the guest's, and in the frame
    blr x19

/* Restores the guest from the frame of this core's vCPU (whatever the handler changed) and enters it. */
.type el2_guest_eret, @function
el2_guest_eret:
    bl el2_guest_world_enter        // every register below comes from the frame
    this_vcpu x0, x1                // x1 is loaded from the frame below
    ldp x2, x3, [x0, #EL2_FRAME_ELR]
    msr elr_el2, x2
    msr spsr_el2, x3
    ldp x2, x3, [x0, #16]
    ldp x4, x5, [x0, #32]
    ldp x6, x7, [x0, #48]
    ldp x8, x9, [x0, #64]
    ldp x10, x11, [x0, #80]
    ldp x12, x13, [x0, #96]
    ldp x14, x15, [x0, #112]
    ldp x16, x17, [x0, #128]
    ldp x18, x19, [x0, #144]
    ldp x20, x21, [x0, #160]
    ldp x22, x23, [x0, #176]
    ldp x24, x25, [x0, #192]
    ldp x26, x27, [x0, #208]
    ldp x28, x29, [x0, #224]
    ldr x30, [x0, #240]
    ldr x1, [x0, #8]
    ldr x0, [x0, #0]
    eret

/* u64 el2_guest_run(void): the caller's SP and x19..x30 wait in the vCPU for the hvc #0xE1. */
.globl el2_guest_run
.type el2_guest_run, @function
el2_guest_run:
    this_vcpu x9, x10
    add x9, x9, #EL2_STATE_HOST_SP
    mov x10, sp
    str x10, [x9]
    stp x19, x20, [x9, #8]
    stp x21, x22, [x9, #24]
    stp x23, x24, [x9, #40]
    stp x25, x26, [x9, #56]
    stp x27, x28, [x9, #72]
    stp x29, x30, [x9, #88]
    b el2_guest_go

/* void el2_guest_enter(void): no way back, host_sp 0 says so. */
.globl el2_guest_enter
.type el2_guest_enter, @function
el2_guest_enter:
    this_vcpu x9, x10
    str xzr, [x9, #EL2_STATE_HOST_SP]

el2_guest_go:
    this_vcpu x9, x10
    // the stack top lies past the status page and the PC sampler: no single add immediate reaches it
    mov x10, #(EL2_STATE_STACK_TOP & 0xffff)
    movk x10, #((EL2_STATE_STACK_TOP >> 16) & 0xffff), lsl #16
    add x9, x9, x10
    mov sp, x9
    b el2_guest_eret

/* void el2_guest_return(u64 ret): back to the caller of el2_guest_run with x0 = ret. */
.globl el2_guest_return
.type el2_guest_return, @function
el2_guest_return:
    this_vcpu x9, x10
    add x9, x9, #EL2_STATE_HOST_SP
    ldr x10, [x9]
    str xzr, [x9]
    ldp x19, x20, [x9, #8]
    ldp x21, x22, [x9, #24]
    ldp x23, x24, [x9, #40]
    ldp x25, x26, [x9, #56]
    ldp x27, x28, [x9, #72]
    ldp x29, x30, [x9, #88]
    mov sp, x10
    ret

/*
 * The guests of "monitor el1probe": el2_selftest_stub first, then one stub per probe row, in one
 * section that el1_probe cleans to PoC as a whole because a guest fetches with its MMU off. The
 * stubs touch no memory (data accesses with the MMU off are Device memory) and use x0..x4 only; x0
 * is the length of a spin in CNTPCT ticks. Each ends in `hvc #0xE1`, which hands x0 back to the
 * host, unless the row wants the guest to fault or to trap first.
 */
.section .text.el2_selftest, "ax", @progbits
.balign 64
.globl el2_selftest_stub
.type el2_selftest_stub, @function
el2_selftest_stub:
    mrs x0, CurrentEL
    hvc #0xE1
    b .

.macro stub name
    .balign 128
    .globl \name
    .type \name, @function
\name:
.endm

/* A stub is one 128-byte block. */
.macro stub_end name
    .if . - \name > 128
    .error "probe stub longer than 128 bytes"
    .endif
.endm

/* Spins x0 ticks of CNTPCT. */
.macro spin
    mrs x3, CNTPCT_EL0
    add x3, x3, x0
1:  mrs x4, CNTPCT_EL0
    cmp x4, x3
    b.lo 1b
.endm

/* cntpct-trap-0, cntpct-0xf03: the counter and both timer controls; the first MRS traps with CNTHCTL 0 */
stub el1_stub_counter
    mrs x0, CNTPCT_EL0
    mrs x1, CNTVCT_EL0
    mov x2, #2                      // IMASK: the timers stay off
    msr CNTP_CTL_EL0, x2
    msr CNTV_CTL_EL0, x2
    hvc #0xE1
    b .
stub_end el1_stub_counter

/* sprr-config-guest: SPRR_CONFIG_EL1 as the guest reads it; an UNDEF here goes to the EL1 vectors */
stub el1_stub_sprr
    mrs x0, s3_6_c15_c1_0
    hvc #0xE1
    b .
stub_end el1_stub_sprr

/* midr-mpidr: MIDR in x0, MPIDR in x1 */
stub el1_stub_ids
    mrs x0, MIDR_EL1
    mrs x1, MPIDR_EL1
    hvc #0xE1
    b .
stub_end el1_stub_ids

/* vmtmr-0x5: the EL1 physical timer fires at once and spins, then the EL1 virtual timer does */
stub el1_stub_timers
    mrs x1, CNTPCT_EL0
    msr CNTP_CVAL_EL0, x1
    mov x2, #1                      // ENABLE
    msr CNTP_CTL_EL0, x2
    spin
    mov x2, #2
    msr CNTP_CTL_EL0, x2
el1_stub_cntv:                      // fmo0-cntv starts here: the virtual timer only
    .globl el1_stub_cntv
    mrs x1, CNTVCT_EL0
    msr CNTV_CVAL_EL0, x1
    mov x2, #1
    msr CNTV_CTL_EL0, x2
    spin
    mov x0, xzr
    hvc #0xE1
    b .
stub_end el1_stub_timers

/* cnthp-under-guest */
stub el1_stub_spin
    spin
    mov x0, xzr
    hvc #0xE1
    b .
stub_end el1_stub_spin

/* hacr-*-pmccntr */
stub el1_stub_pmccntr
    mrs x0, PMCCNTR_EL0
    hvc #0xE1
    b .
stub_end el1_stub_pmccntr

/* hacr-56-pmcr-w */
stub el1_stub_pmcr_w
    msr PMCR_EL0, xzr
    hvc #0xE1
    b .
stub_end el1_stub_pmcr_w

/* reset-hvc: PSCI SYSTEM_RESET; only a reset that failed leaves the stub spinning in `b .` */
stub el1_stub_reset
    movz x0, #0x0009
    movk x0, #0x8400, lsl #16
    hvc #0
    b .
stub_end el1_stub_reset

/*
 * s2-pmu: the guest installs a vector table of its own and reads the PMU registers; EL2 completes each
 * UNDEF from the HVC proxy and the real vector must not run. The udf at the end is no PMU access and
 * has to reach the real vector, whose hvc #0xE3 is the marker. At the marker x0 and x1 are the two PMCCNTR reads, x2 PMCR.
 */
stub el1_stub_s2_pmu
    adr x4, el1_s2_vectors
    msr VBAR_EL1, x4
    isb
    hvc #0xE2                       // EL2 records the real VBAR and installs the HVC proxy
    mrs x0, PMCCNTR_EL0
    mrs x1, PMCCNTR_EL0
    mrs x2, PMCR_EL0
    msr PMCR_EL0, x2
    udf #0
    hvc #0xE1
    b .
stub_end el1_stub_s2_pmu

/*
 * The guests of "monitor ichprobe" (spec 7), same block and rules as the el1probe stubs above. The
 * ICC stubs keep SRE (already 1 on this machine), make sure SRE=1 and IGRPEN1=1, then perform only
 * the named access before hvc #0xE1: iar returns ICC_IAR1 in x0, eoi acknowledges and returns the
 * INTID, pmr writes and reads back 0xf0, sgi writes the precomputed ICC_SGI1R value from x0 (x0=0
 * on return means the write did not trap), cntp fires the physical timer at once and spins x0 ticks
 * inside the CNTHP bound.
 */
stub el1_stub_ich_iar
    mrs x2, ICC_SRE_EL1
    orr x2, x2, #1
    msr ICC_SRE_EL1, x2
    isb
    mov x2, #1
    msr ICC_IGRPEN1_EL1, x2
    isb
    mrs x0, ICC_IAR1_EL1            // masked: an exception-model delivery cannot preempt this
    msr daifclr, #3                 // then unmask IRQ+FIQ: what the IAR did not ack would fire here
    isb
    hvc #0xE1
    b .
stub_end el1_stub_ich_iar

stub el1_stub_ich_eoi
    mrs x2, ICC_SRE_EL1
    orr x2, x2, #1
    msr ICC_SRE_EL1, x2
    isb
    mov x2, #1
    msr ICC_IGRPEN1_EL1, x2
    isb
    mrs x1, ICC_IAR1_EL1
    msr ICC_EOIR1_EL1, x1
    mov x0, x1
    hvc #0xE1
    b .
stub_end el1_stub_ich_eoi

stub el1_stub_ich_pmr
    mrs x2, ICC_SRE_EL1
    orr x2, x2, #1
    msr ICC_SRE_EL1, x2
    isb
    mov x2, #1
    msr ICC_IGRPEN1_EL1, x2
    isb
    mov x2, #0xf0
    msr ICC_PMR_EL1, x2
    isb
    mrs x0, ICC_PMR_EL1
    hvc #0xE1
    b .
stub_end el1_stub_ich_pmr

stub el1_stub_ich_sgi
    mrs x2, ICC_SRE_EL1
    orr x2, x2, #1
    msr ICC_SRE_EL1, x2
    isb
    mov x2, #1
    msr ICC_IGRPEN1_EL1, x2
    isb
    msr ICC_SGI1R_EL1, x0
    mov x0, xzr                     // no trap: say so with x0 = 0
    hvc #0xE1
    b .
stub_end el1_stub_ich_sgi

stub el1_stub_ich_cntp
    mrs x1, CNTPCT_EL0
    msr CNTP_CVAL_EL0, x1
    mov x2, #1                      // ENABLE
    msr CNTP_CTL_EL0, x2
    spin
    mov x2, #2                      // IMASK
    msr CNTP_CTL_EL0, x2
    mov x0, xzr
    hvc #0xE1
    b .
stub_end el1_stub_ich_cntp

/* ich-tall1-iar: IAR1 alone — under HCR 0x3c01 (TC) the SRE/IGRPEN1 writes of the preamble stubs
 * trap first, and the harness has already enabled both through the EL12 aliases. */
stub el1_stub_ich_tall1
    mrs x0, ICC_IAR1_EL1
    hvc #0xE1
    b .
stub_end el1_stub_ich_tall1

/*
 * The guest of the two-core fast-IPI rows: hvc #0xE4 publishes *ready from EL2 once
 * the guest is really running, then WFI. No IPI at all must bound out at the CNTHP bound; the
 * doorbell FIQ must end the wait, after which x0 = ICH_PROBE_WFI_MARKER is the forward-progress
 * evidence and hvc #0xE1 returns it. WFI wakes on the pending FIQ regardless of the guest's DAIF.
 */
stub el1_stub_ich_wfi
    hvc #0xE4                       // EL2 publishes *ready, then resumes here
    wfi
    mov x0, #ICH_PROBE_WFI_MARKER
    hvc #0xE1
    b .
stub_end el1_stub_ich_wfi

/* The table of s2-pmu has a 4 KiB page of its own: the stub must not run from the page that is execute-never. */
.balign 0x1000
el1_s2_vectors:
    .skip 0x200                     // current EL with SPx, synchronous
    hvc #0xE3
    b .
.balign 0x1000

.balign 128
.globl el1_stubs_end
el1_stubs_end:
