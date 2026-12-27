/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "exception.h"
#include "dbg/dbg_config.h"
#ifdef WLAN_BOOT
#include "wlan_boot.h"
#endif
#include "aic.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mode.h"
#include "dbg/dbg_prepare.h"
#include "el2_vgic.h"
#include "xnuboot.h"
#include "aic_regs.h"
#include "cpu_regs.h"
#include "gxf.h"
#include "iodev.h"
#include "lifeline.h"
#include "memory.h"
#include "psci.h"
#include "sideload_main.h"
#include "smp.h"
#include "uart.h"
#include "utils.h"

#define EL0_STACK_SIZE 0x4000

u8 el0_stack[EL0_STACK_SIZE] ALIGNED(64);
void *el0_stack_base = (void *)(u64)(&el0_stack[EL0_STACK_SIZE]);

extern char _vectors_start[0];
extern char _el1_vectors_start[0];

volatile enum exc_guard_t exc_guard = GUARD_OFF;
volatile int exc_count = 0;

void el0_ret(void);
void el1_ret(void);

static char *m_table[0x10] = {
    [SPSR_M_EL0] = "EL0t",  //
    [SPSR_M_EL1T] = "EL1t", //
    [SPSR_M_EL1H] = "EL1h", //
    [SPSR_M_EL2T] = "EL2t", //
    [SPSR_M_EL2H] = "EL2h", //
    [SPSR_M_EL3T] = "EL3t", //
    [SPSR_M_EL3H] = "EL3h", //
};

static char *gl_m_table[0x10] = {
    [SPSR_M_EL0] = "GL0t",  //
    [SPSR_M_EL1T] = "GL1t", //
    [SPSR_M_EL1H] = "GL1h", //
    [SPSR_M_EL2T] = "GL2t", //
    [SPSR_M_EL2H] = "GL2h", //
};

static char *ec_table[0x40] = {
    [0x00] = "unknown",
    [0x01] = "wf*",
    [0x03] = "c15 mcr/mrc",
    [0x04] = "c15 mcrr/mrrc",
    [0x05] = "c14 mcr/mrc",
    [0x06] = "ldc/stc",
    [0x07] = "FP off",
    [0x08] = "VMRS access",
    [0x09] = "PAC off",
    [0x0a] = "ld/st64b",
    [0x0c] = "c14 mrrc",
    [0x0d] = "branch target",
    [0x0e] = "illegal state",
    [0x11] = "svc in a32",
    [0x12] = "hvc in a32",
    [0x13] = "smc in a32",
    [0x15] = "svc in a64",
    [0x16] = "hvc in a64",
    [0x17] = "smc in a64",
    [0x18] = "other mcr/mrc/sys",
    [0x19] = "SVE off",
    [0x1a] = "eret",
    [0x1c] = "PAC failure",
    [0x20] = "instruction abort (lower)",
    [0x21] = "instruction abort (current)",
    [0x22] = "pc misaligned",
    [0x24] = "data abort (lower)",
    [0x25] = "data abort (current)",
    [0x26] = "sp misaligned",
    [0x28] = "FP exception (a32)",
    [0x2c] = "FP exception (a64)",
    [0x2f] = "SError",
    [0x30] = "BP (lower)",
    [0x31] = "BP (current)",
    [0x32] = "step (lower)",
    [0x33] = "step (current)",
    [0x34] = "watchpoint (lower)",
    [0x35] = "watchpoint (current)",
    [0x38] = "bkpt (a32)",
    [0x3a] = "vector catch (a32)",
    [0x3c] = "brk (a64)",
};

static const char *get_exception_source(u64 spsr)
{
    u64 aspsr = in_gl12() ? mrs(SYS_IMP_APL_ASPSR_GL1) : 0;
    const char *m_desc = NULL;

    if (aspsr & 1)
        m_desc = gl_m_table[spsr & 0xf];
    else
        m_desc = m_table[spsr & 0xf];

    if (!m_desc)
        m_desc = "?";

    return m_desc;
}

static const char *get_exception_level(void)
{
    u64 lvl = mrs(CurrentEL);

    if (in_gl12()) {
        if (lvl == 0x04)
            return "GL1";
        else if (lvl == 0x08)
            return "GL2";
    } else {
        if (lvl == 0x04)
            return "EL1";
        else if (lvl == 0x08)
            return "EL2";
        else if (lvl == 0x0c)
            return "EL3";
    }

    return "?";
}

void exception_initialize(void)
{
    if (in_el3())
        msr(VBAR_EL3, _vectors_start);
    else if (in_el2())
        msr(VBAR_EL2, _vectors_start);
    else
        msr(VBAR_EL1, _vectors_start);

    // Clear FIQ sources
    msr(CNTP_CTL_EL0, 7L);
    msr(CNTV_CTL_EL0, 7L);
    if (in_el2()) {
        msr(CNTP_CTL_EL02, 7L);
        msr(CNTV_CTL_EL02, 7L);
    }
    if (cpu_features->fast_ipi && !sptm_boot) {
        reg_clr(SYS_IMP_APL_PMCR0, PMCR0_IACT | PMCR0_IMODE_MASK);
        msr(SYS_IMP_APL_IPI_SR_EL1, IPI_SR_PENDING);
    }

    if (!sptm_boot)
        switch (cpu_features->uncore_version) {
            case UNCORE_V1:
                reg_clr(SYS_IMP_APL_UPMCR0, UPMCR0_IMODE_T8015);
                break;
            case UNCORE_V2:
                reg_clr(SYS_IMP_APL_UPMCR0, UPMCR0_IMODE_T8020);
                break;
            case UNCORE_NONE: // In boot CPU's EL3 cpu_features is not initialized yet but it is 0 on
                              // machines with EL3 anyways
                break;
        }

    if (is_boot_cpu())
        msr(DAIF, 0 << 6); // Enable SError, IRQ and FIQ
    else
        msr(DAIF, 3 << 6); // Disable IRQ and FIQ

    if (in_el2()) {
        // Set up a sane HCR_EL2
        msr(HCR_EL2, (BIT(41) | // API
                      BIT(40) | // APK
                      BIT(37) | // TEA
                      BIT(34) | // E2H
                      BIT(31) | // RW
                      BIT(27) | // TGE
                      BIT(5) |  // AMO
                      BIT(4) |  // IMO
                      BIT(3));  // FMO
        );
        // Set up exception forwarding from EL1
        msr(VBAR_EL12, _el1_vectors_start);
        sysop("isb");
    }
}

void exception_shutdown(void)
{
    msr(DAIF, 7 << 6); // Disable SError, IRQ and FIQ
}

static u64 exception_spsr(void)
{
    return in_el2() ? mrs(SPSR_EL2) : mrs(SPSR_EL1);
}

static u64 exception_elr(void)
{
    return in_el2() ? mrs(ELR_EL2) : mrs(ELR_EL1);
}

static u64 exception_esr(void)
{
    return in_el2() ? mrs(ESR_EL2) : mrs(ESR_EL1);
}

static u64 exception_far(void)
{
    return in_el2() ? mrs(FAR_EL2) : mrs(FAR_EL1);
}

static void exception_set_spsr(u64 value)
{
    if (in_el2())
        msr(SPSR_EL2, value);
    else
        msr(SPSR_EL1, value);
}

static void exception_set_elr(u64 value)
{
    if (in_el2())
        msr(ELR_EL2, value);
    else
        msr(ELR_EL1, value);
}

void print_regs(u64 *regs, int el12)
{
    bool in_gl;
    u64 sp = ((u64)(regs)) + 256;

    in_gl = in_gl12();
    bool el3 = in_el3();

    u64 spsr = in_gl ? mrs(SYS_IMP_APL_SPSR_GL1)
                     : (el12 ? mrs(SPSR_EL12) : (el3 ? mrs(SPSR_EL3) : exception_spsr()));

    printf("Exception taken from %s\n", get_exception_source(spsr));
    printf("Running in %s\n", get_exception_level());
    printf("MPIDR: 0x%lx\n", mrs(MPIDR_EL1));
    printf("Registers: (@%p)\n", regs);
    printf("  x0-x3: %016lx %016lx %016lx %016lx\n", regs[0], regs[1], regs[2], regs[3]);
    printf("  x4-x7: %016lx %016lx %016lx %016lx\n", regs[4], regs[5], regs[6], regs[7]);
    printf(" x8-x11: %016lx %016lx %016lx %016lx\n", regs[8], regs[9], regs[10], regs[11]);
    printf("x12-x15: %016lx %016lx %016lx %016lx\n", regs[12], regs[13], regs[14], regs[15]);
    printf("x16-x19: %016lx %016lx %016lx %016lx\n", regs[16], regs[17], regs[18], regs[19]);
    printf("x20-x23: %016lx %016lx %016lx %016lx\n", regs[20], regs[21], regs[22], regs[23]);
    printf("x24-x27: %016lx %016lx %016lx %016lx\n", regs[24], regs[25], regs[26], regs[27]);
    printf("x28-x30: %016lx %016lx %016lx\n", regs[28], regs[29], regs[30]);

    u64 elr = in_gl ? mrs(SYS_IMP_APL_ELR_GL1)
                    : (el12 ? mrs(ELR_EL12) : (el3 ? mrs(ELR_EL3) : exception_elr()));
    u64 esr = in_gl ? mrs(SYS_IMP_APL_ESR_GL1)
                    : (el12 ? mrs(ESR_EL12) : (el3 ? mrs(ESR_EL3) : exception_esr()));
    u64 far = in_gl ? mrs(SYS_IMP_APL_FAR_GL1)
                    : (el12 ? mrs(FAR_EL12) : (el3 ? mrs(FAR_EL3) : exception_far()));

    printf("PC:       0x%lx (rel: 0x%lx)\n", elr, elr - (u64)_base);
    printf("SP:       0x%lx\n", sp);
    printf("SPSR:     0x%lx\n", spsr);
    if (in_gl12()) {
        printf("ASPSR:    0x%lx\n", mrs(SYS_IMP_APL_ASPSR_GL1));
    }
    printf("FAR:      0x%lx\n", far);

    const char *ec_desc = ec_table[(esr >> 26) & 0x3f];
    printf("ESR:      0x%lx (%s)\n", esr, ec_desc ? ec_desc : "?");

    u64 sts = mrs(SYS_IMP_APL_L2C_ERR_STS);
    printf("L2C_ERR_STS: 0x%lx\n", sts);
    printf("L2C_ERR_ADR: 0x%lx\n", mrs(SYS_IMP_APL_L2C_ERR_ADR));
    printf("L2C_ERR_INF: 0x%lx\n", mrs(SYS_IMP_APL_L2C_ERR_INF));
    if (cpu_features->apple_sysregs_unlocked) {
        msr(SYS_IMP_APL_L2C_ERR_STS, sts);
    }

    if (is_ecore()) {
        printf("E_LSU_ERR_STS: 0x%lx\n", mrs(SYS_IMP_APL_E_LSU_ERR_STS));
        printf("E_FED_ERR_STS: 0x%lx\n", mrs(SYS_IMP_APL_E_FED_ERR_STS));
        if (cpu_features->fast_ipi)
            printf("E_MMU_ERR_STS: 0x%lx\n", mrs(SYS_IMP_APL_E_MMU_ERR_STS));
    } else {
        printf("LSU_ERR_STS: 0x%lx\n", mrs(SYS_IMP_APL_LSU_ERR_STS));
        printf("FED_ERR_STS: 0x%lx\n", mrs(SYS_IMP_APL_FED_ERR_STS));
        if (cpu_features->fast_ipi)
            printf("MMU_ERR_STS: 0x%lx\n", mrs(SYS_IMP_APL_MMU_ERR_STS));
    }
}

static volatile u32 *g_exc_fb;

static void exc_fb_marker(void)
{
    if (!g_exc_fb)
        g_exc_fb = (volatile u32 *)(uintptr_t)cur_boot_args.video.base;
    /* bright red 256x64 bar at the top: an exception happened post-launch */
    u64 stride = cur_boot_args.video.stride / 4;
    for (u64 y = 0; y < 64; y++)
        for (u64 x = 0; x < 256; x++)
            g_exc_fb[y * stride + x] = 0x3fc00000u;
}

/* DC-16, R12: an unguarded fault on the boot CPU parks the core instead of rebooting, but only when
 * the debug core has its USB link up to report it and to `monitor reboot` (DBG_STATE_RUNNING; STARTED
 * is also the state with no link, and in the inline build). A secondary CPU shares these
 * vectors and must not touch the mailbox: the main core is still running. */
static bool exc_dbg_can_park(void)
{
    return is_boot_cpu() && dbg_mode == DBG_MODE_ON && dbg_region_accepted &&
           dbg_mbox()->dbg_state == DBG_STATE_RUNNING;
}

/* The dump is already in the log ring; the red bar goes up here. */
static void __attribute__((noreturn)) exc_dbg_park(u64 *regs, u64 spsr, u64 elr, u64 esr, u64 far)
{
    struct exc_info *ctx = (struct exc_info *)regs;

    printf("Debug mode: parking this core\n");
    exc_fb_marker();
    ctx->spsr = spsr;
    ctx->elr = elr;
    ctx->esr = esr;
    ctx->far = far;
    dbg_main_fault_park(ctx);
}

void exc_sync(u64 *regs)
{
    if (!(exc_guard & GUARD_SILENT))
        exc_fb_marker(); /* a silent guarded probe (sysregs, dbg_inline) is expected to fault: no red bar */
    u32 insn;
    int el12 = 0;
    bool in_gl = in_gl12();
    bool el3 = in_el3();

    u64 spsr = in_gl ? mrs(SYS_IMP_APL_SPSR_GL1) : (el3 ? mrs(SPSR_EL3) : exception_spsr());
    u64 esr = in_gl ? mrs(SYS_IMP_APL_ESR_GL1) : (el3 ? mrs(ESR_EL3) : exception_esr());
    u64 elr = in_gl ? mrs(SYS_IMP_APL_ELR_GL1) : (el3 ? mrs(ELR_EL3) : exception_elr());

    u32 elsp = spsr & SPSR_M_EL;
    u32 ec = (esr & ESR_EC) >> ESR_EC_SHIFT;
    u32 iss = esr & ESR_ISS;

    /* Insurance: get ELR/ESR into the persistent log even if the console
     * path below wedges (it normally also lands there via print_regs). */
    {
        char crash[112];
        int n = snprintf(crash, sizeof(crash), "\n!!! EXC SYNC cpu=%lx ELR=%lx ESR=%lx FAR=%lx\n",
                         mrs(MPIDR_EL1), elr, esr, exception_far());
        lifeline_log_write(crash, n);
    }

    // check brk instructions
    if (ec == ESR_EC_BRK && iss == 0 && elsp == SPSR_M_EL0) {
        // brk 0
        // On clean EL0 return, let the normal exception return
        // path take us back to the return thunk.
        spsr |= SPSR_D | SPSR_A | SPSR_I | SPSR_F;

        spsr &= ~SPSR_M;
        if (has_el2()) {
            spsr |= SPSR_M_EL2H;
        } else {
            spsr |= SPSR_M_EL1H;
        }

        exception_set_spsr(spsr);

        exception_set_elr((u64)el0_ret);
        return;
    }
    if (ec == ESR_EC_BRK && iss == 1) {
        // brk 1: Capture PSTATE
        regs[0] = spsr;

        elr += 4;
        exception_set_elr(elr);
        return;
    }

    if (ec == ESR_EC_HVC && in_el2() && !in_gl12() && elsp == SPSR_M_EL1H) {
        // Hypercall
        u32 imm = mrs(ESR_EL2) & 0xffff;
        switch (imm) {
            case 0:
                // PSCI conduit (HVC #0 with the function ID in x0). PSCI
                // function IDs live in 0x840000xx/0xC40000xx, which cannot
                // collide with the el1_call return path in practice (that x0
                // is the EL1 thunk's small status value).
                if (psci_is_function_id(regs[0]) && psci_conduit() != PSCI_CONDUIT_NONE) {
                    regs[0] = psci_dispatch((u32)smp_id(), regs[0], regs[1], regs[2], regs[3]);
                    // ELR_EL2 of an hvc is already past it: the caller resumes
                    // there, or in the park loop CPU_OFF redirects ELR_EL2 to.
                    // SYSTEM_RESET/SYSTEM_OFF never come back.
                    return;
                }
                // On clean EL1 return, let the normal exception return
                // path take us back to the return thunk.
                msr(SPSR_EL2, 0x09); // EL2h
                msr(ELR_EL2, el1_ret);
                return;
            case 0x10 ... 0x1f:
                if (!(exc_guard & GUARD_SILENT))
                    printf("EL1 Exception: 0x%x\n", imm);
                // Short-circuit the hypercall and handle the EL1 exception
                el12 = 1;
                msr(SPSR_EL2, mrs(SPSR_EL12));
                elr = mrs(ELR_EL12);
                break;
            default:
                printf("Unknown HVC: 0x%x\n", imm);
                break;
        }
    } else if (ec == ESR_EC_SMC && in_el3()) {
        // Monitor call
        u32 imm = mrs(ESR_EL3) & 0xffff;
        switch (imm) {
            case 42:
                regs[0] = ((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t))regs[0])(
                    regs[1], regs[2], regs[3], regs[4]);
                return;
            default:
                printf("Unknown SMC: 0x%x\n", imm);
                break;
        }
    } else {
        if (!(exc_guard & GUARD_SILENT))
            printf("Exception: SYNC\n");
    }

    sysop("isb");
    sysop("dsb sy");

    /* before the register dump: the console path is what may be wedged in a handover (the debug core has halted its link) */
    if (sideload_stage_now() && (exc_guard & GUARD_TYPE_MASK) == GUARD_OFF)
        sideload_fault_halt(regs, spsr, elr, esr, in_gl ? mrs(SYS_IMP_APL_FAR_GL1) : (el3 ? mrs(FAR_EL3) : exception_far()));
#ifdef OB_FAULT_PANEL
    if ((exc_guard & GUARD_TYPE_MASK) == GUARD_OFF)
        boot_fault_halt(regs, spsr, elr, esr, exception_far());
#endif

    if (!(exc_guard & GUARD_SILENT))
        print_regs(regs, el12);

    if (cpu_features->apple_sysregs_unlocked) {
        u64 l2c_err_sts = mrs(SYS_IMP_APL_L2C_ERR_STS);
        msr(SYS_IMP_APL_L2C_ERR_STS, l2c_err_sts); // Clear the L2C_ERR flag bits
    }

    switch (exc_guard & GUARD_TYPE_MASK) {
        case GUARD_SKIP:
            elr += 4;
            break;
        case GUARD_MARK:
            // Assuming this is a load or store, dest reg is in low bits
            insn = read32(elr);
            regs[insn & 0x1f] = 0xacce5515abad1dea;
            elr += 4;
            break;
        case GUARD_RETURN:
            regs[0] = 0xacce5515abad1dea;
            elr = regs[30];
            exc_guard = GUARD_OFF;
            break;
        case GUARD_OFF:
        default:
            /* a fault inside a `sideload image` handover: a panel that names the stage, then a halt, not a reboot nobody can read (sideload_main.c) */
            if (sideload_stage_now())
                sideload_fault_halt(regs, spsr, elr, esr, in_gl ? mrs(SYS_IMP_APL_FAR_GL1) : (el3 ? mrs(FAR_EL3) : exception_far()));
            if (exc_dbg_can_park())
                exc_dbg_park(regs, spsr, elr, esr,
                             in_gl ? mrs(SYS_IMP_APL_FAR_GL1)
                                   : (el3 ? mrs(FAR_EL3) : exception_far()));
            printf("Unhandled exception, rebooting...\n");
            flush_and_reboot();
    }

    exc_count++;

    if (!(exc_guard & GUARD_SILENT))
        printf("Recovering from exception (ELR=0x%lx)\n", elr);
    if (in_gl)
        msr(SYS_IMP_APL_ELR_GL1, elr);
    else if (el3)
        msr(ELR_EL3, elr);
    else
        exception_set_elr(elr);

    sysop("isb");
    sysop("dsb sy");
}

void exc_irq(u64 *regs)
{
    u64 spsr = in_gl12() ? mrs(SYS_IMP_APL_SPSR_GL1) : exception_spsr();
    u32 reason = aic_ack();

    do {
        /* USBPT=1: a vector of the forwarder table goes to the vGIC and is not printed; with no table installed the hook returns false */
        if (!el2_vgic_usbpt_event(reason)
#ifdef WLAN_BOOT
            && !wlan_boot_irq_event(reason) /* not a USB row: the passed Bluetooth function's MSI */
#endif
        )
            printf("Exception: IRQ (from %s) die: %lu type: %lu num: %lu mpidr: %lx cnt: %lx\n",
                   get_exception_source(spsr), FIELD_GET(AIC_EVENT_DIE, reason),
                   FIELD_GET(AIC_EVENT_TYPE, reason), FIELD_GET(AIC_EVENT_NUM, reason),
                   mrs(MPIDR_EL1), mrs(CNTPCT_EL0));

        reason = aic_ack();
    } while (reason);

    UNUSED(regs);
    // print_regs(regs);
}

void exc_fiq(u64 *regs)
{
    u64 spsr = in_gl12() ? mrs(SYS_IMP_APL_SPSR_GL1) : exception_spsr();
    printf("Exception: FIQ (from %s) cnt: %lx\n", get_exception_source(spsr), mrs(CNTPCT_EL0));

    u64 reg = mrs(CNTP_CTL_EL0);
    if (reg == 0x5) {
        printf("  PHYS timer IRQ, masking\n");
        msr(CNTP_CTL_EL0, 7L);
    }

    reg = mrs(CNTV_CTL_EL0);
    if (reg == 0x5) {
        printf("  VIRT timer IRQ, masking\n");
        msr(CNTV_CTL_EL0, 7L);
    }

    if (in_el2()) {
        reg = mrs(CNTP_CTL_EL02);
        if (reg == 0x5) {
            printf("  PHYS EL02 timer IRQ, masking\n");
            msr(CNTP_CTL_EL02, 7L);
        }
        reg = mrs(CNTV_CTL_EL02);
        if (reg == 0x5) {
            printf("  VIRT EL02 timer IRQ, masking\n");
            msr(CNTV_CTL_EL02, 7L);
        }
    }

    reg = mrs(SYS_IMP_APL_PMCR0);
    if ((reg & (PMCR0_IMODE_MASK | PMCR0_IACT)) == (PMCR0_IMODE_FIQ | PMCR0_IACT)) {
        printf("  PMC IRQ, masking\n");
        reg_clr(SYS_IMP_APL_PMCR0, PMCR0_IACT | PMCR0_IMODE_MASK);
    }

    if (cpu_features->fast_ipi) {
        if (mrs(SYS_IMP_APL_IPI_SR_EL1) & IPI_SR_PENDING) {
            printf("  Fast IPI IRQ, clearing\n");
            msr(SYS_IMP_APL_IPI_SR_EL1, IPI_SR_PENDING);
        }
    }

    if (cpu_features->uncore_version) {
        uint64_t upmcr0_imode = 0;
        switch (cpu_features->uncore_version) {
            case UNCORE_V1:
                upmcr0_imode = UPMCR0_IMODE_T8015;
                break;
            case UNCORE_V2:
                upmcr0_imode = UPMCR0_IMODE_T8020;
                break;
            case UNCORE_NONE:
                __builtin_unreachable();
        }

        reg = mrs(SYS_IMP_APL_UPMCR0);
        if (FIELD_GET(upmcr0_imode, reg) == UPMCR0_IMODE_FIQ &&
            (mrs(SYS_IMP_APL_UPMSR) & UPMSR_IACT)) {
            printf("  UPMC IRQ, masking\n");
            reg_clr(SYS_IMP_APL_UPMCR0, upmcr0_imode);
        }
    }

    UNUSED(regs);
    // print_regs(regs);
}

void exc_serr(u64 *regs)
{
    bool in_gl = in_gl12();
    bool el3 = in_el3();
    u32 insn;

    u64 elr = in_gl ? mrs(SYS_IMP_APL_ELR_GL1) : (el3 ? mrs(ELR_EL3) : exception_elr());
    u64 esr = in_gl ? mrs(SYS_IMP_APL_ESR_GL1) : (el3 ? mrs(ESR_EL3) : exception_esr());

    /* Insurance: record the SError in the persistent log before anything
     * that could itself fault on corrupted state. */
    {
        char crash[112];
        int n = snprintf(crash, sizeof(crash), "\n!!! EXC SERR cpu=%lx ELR=%lx ESR=%lx\n",
                         mrs(MPIDR_EL1), elr, esr);
        lifeline_log_write(crash, n);
    }

#ifdef OB_FAULT_PANEL
    if ((exc_guard & GUARD_TYPE_MASK) == GUARD_OFF)
        boot_fault_halt(regs, in_gl ? mrs(SYS_IMP_APL_SPSR_GL1) : exception_spsr(), elr, esr, exception_far());
#endif
    if (!(exc_guard & GUARD_SILENT))
        printf("Exception: SError\n");

    // SError is normally imprecise/asynchronous: ELR can land arbitrarily far
    // past the instruction that actually caused it, so naive "skip 4 bytes"
    // or "return via LR" recovery is not safe in general - either can re-fault
    // forever or jump into the wrong place and hang.
    //
    // read64()/read32() (utils.h) are followed by an explicit `esb` (Error
    // Synchronization Barrier, ARMv8.2 RAS) right after the load. Per the
    // architecture, an external abort synchronized by an esb is delivered
    // with ELR pointing at that esb instruction itself - so here, ELR-4 is
    // always the load we need to recover from, and ELR+4 is always a safe
    // place to resume (skipping only the barrier, the load already "retired"
    // as far as ELR is concerned). This mirrors exc_sync's GUARD_MARK, just
    // shifted by one instruction because of the esb.
    //
    // This ONLY helps for a *recoverable* asynchronous error. RAS (ARMv8.2)
    // classifies every SError's severity in ESR.AET (bits [12:10], when
    // ESR.IDS==0): 0=Uncontainable, 1=Unrecoverable state, 2=Restartable,
    // 3=Recoverable, 6=Corrected. An Uncontainable error means the PE's
    // internal state may itself be corrupted - the architecture explicitly
    // does not allow software to safely continue after one, regardless of
    // where ELR is set; confirmed on this hardware (T6050) by testing: an
    // MMIO read into an unmapped/power-gated register (e.g. an unimplemented
    // cpu_impl_reg offset, or the CoreSight debug block when the debug power
    // domain is off) reports AET=Uncontainable (observed ESR=0xbe000000) and
    // genuinely cannot be recovered from in software - any attempt to
    // continue just hangs. Only reboot for that case; the skip/mark/return
    // logic below is for everything else.
    u32 ids = (esr >> 24) & 1;
    u32 aet = (esr >> 10) & 7;
    bool uncontainable = (ids == 0) && (aet == 0);

    if (uncontainable && (exc_guard & GUARD_TYPE_MASK) != GUARD_OFF) {
        if (!(exc_guard & GUARD_SILENT))
            printf("SError is Uncontainable (ESR=0x%lx) - not safely recoverable, rebooting...\n",
                   esr);
        flush_and_reboot();
    }

    switch (exc_guard & GUARD_TYPE_MASK) {
        case GUARD_SKIP:
            elr += 4;
            break;
        case GUARD_MARK:
            // Assuming the instruction at ELR-4 is our ldr, dest reg is in
            // the low bits, same decode exc_sync's GUARD_MARK uses.
            insn = read32(elr - 4);
            regs[insn & 0x1f] = 0xacce5515abad1dea;
            elr += 4;
            break;
        case GUARD_RETURN:
            regs[0] = 0xacce5515abad1dea;
            elr = regs[30];
            exc_guard = GUARD_OFF;
            break;
        case GUARD_OFF:
        default:
            if (sideload_stage_now())
                sideload_fault_halt(regs, in_gl ? mrs(SYS_IMP_APL_SPSR_GL1) : exception_spsr(), elr, esr, exception_far());
            if (!(exc_guard & GUARD_SILENT))
                print_regs(regs, 0);
            if (exc_dbg_can_park())
                exc_dbg_park(regs, in_gl ? mrs(SYS_IMP_APL_SPSR_GL1) : exception_spsr(), elr, esr,
                             exception_far());
            printf("Unhandled exception, rebooting...\n");
            flush_and_reboot();
    }

    exc_count++;

    if (!(exc_guard & GUARD_SILENT))
        printf("Recovering from SError (ELR=0x%lx)\n", elr);

    if (in_gl)
        msr(SYS_IMP_APL_ELR_GL1, elr);
    else if (el3)
        msr(ELR_EL3, elr);
    else
        exception_set_elr(elr);

    sysop("isb");
}
