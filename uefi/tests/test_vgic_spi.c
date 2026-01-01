// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host tests of the SPI paths of the virtual GICv3 model through the list registers (openboot/src/vgic.c): the ways an SPI was lost or
// left stuck before 2026-11-17. Each test drives the model the way the EL2 layer does: device edge, fill at the entry, the guest's
// change of the LR, fold at the exit.
//
//  1. An edge that arrives after the guest took the loaded one, before the next exit, must fire again (it was erased by the fold).
//  2. An SPI moved (IROUTER) while a vCPU holds it active stays that vCPU's until its EOI (it stayed active for ever).
//  3. The same for a level SPI, and for one moved while it is pending in an LR.

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vgic.h>

#define NCPU 4
static const u32 vectors[NCPU] = { 69, 72, 75, 78 };
static const u64 mpidrs[NCPU] = { 0x80040000, 0x80040001, 0x80040002, 0x80040003 };

static void nop1(void *c) { (void)c; }
static void nop2(void *c, u32 v) { (void)c; (void)v; }
static void nop_route(void *c, u32 v, u8 t) { (void)c; (void)v; (void)t; }
static void nop_sgi(void *c, u32 t, u32 s) { (void)c; (void)t; (void)s; }

static const struct vgic_aic_backend backend = { NULL, nop1, nop2, nop2, nop_route, nop_sgi, NULL };
static struct vgic g;

#define SPI 161u // the Wi-Fi function's MSI in run wifi7-a2
#define PRIO 0x60u
#define LR(state, level) ((state) | ICH_LR_GROUP | ((level) ? ICH_LR_EOI : 0) | ((u64)PRIO << ICH_LR_PRIORITY_SHIFT) | SPI)
#define GUEST(lr, state) (((lr) & ~ICH_LR_STATE) | (state))

static void route(u32 intid, u32 cpu)
{
    assert(vgic_gicd_write64(&g, VGIC_GICD_IROUTER_BASE + 8 * intid, (u32)(mpidrs[cpu] & 0xffffff)));
}

static void setup(bool edge)
{
    static const struct vgic_config cfg = { NCPU, 3104, 1024, 0, vectors, mpidrs };

    assert(vgic_init(&g, &cfg, &backend));
    assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, 0x12));
    assert(vgic_gicd_ipriority_write8(&g, VGIC_GICD_IPRIORITYR_BASE + SPI, PRIO));
    assert(vgic_gicd_write32(&g, VGIC_GICD_ICFGR_BASE + 4 * (SPI / 16), edge ? 2u << (2 * (SPI % 16)) : 0));
    route(SPI, 1);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ISENABLER_BASE + 4 * (SPI / 32), 1u << (SPI % 32)));
}

static struct vgic_spi_state *spi(void)
{
    return &g.spi[SPI - VGIC_INTID_SPI_BASE];
}

// 1a: MSI 1 is loaded, the guest takes it, MSI 2 arrives (from another core) before the vCPU's next exit.
static void edge_after_the_take_fires_again(void)
{
    u64 lr[VGIC_NR_LR];

    setup(true);
    vgic_spi_pulse(&g, SPI);
    assert(vgic_wfi_pending(&g, 1));
    assert(vgic_lr_fill(&g, 1, lr) == 1 && lr[0] == LR(ICH_LR_STATE_PENDING, false));
    assert(vgic_loaded_cpus(&g, SPI) == 2);
    lr[0] = GUEST(lr[0], ICH_LR_STATE_ACTIVE); // taken, in its handler
    vgic_spi_pulse(&g, SPI);                   // the second MSI: its doorbell is what ends the guest run
    assert(g.diag.repend == 1);
    assert(vgic_lr_fold(&g, 1, lr, 0) == 1);
    assert(spi()->active && spi()->latched && g.diag.kept == 1); // the old fold erased the latch here
    assert(vgic_lr_fill(&g, 1, lr) == 1 && lr[0] == LR(ICH_LR_STATE_ACTIVE | ICH_LR_STATE_PENDING, false));
    lr[0] = GUEST(lr[0], ICH_LR_STATE_ACTIVE); // EOI, taken again
    assert(vgic_lr_fold(&g, 1, lr, 0) == 1);
    assert(spi()->active && !spi()->latched);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    assert(vgic_lr_fold(&g, 1, lr, 1) == 1); // EOI: the LR is free
    assert(!spi()->active && !spi()->latched && !vgic_wfi_pending(&g, 1));
    assert(spi()->n_raise == 2 && spi()->n_taken == 2);
}

// 1b: the same, the guest has already completed MSI 1 (EOI, LR free) when MSI 2 arrives.
static void edge_after_the_eoi_fires_again(void)
{
    u64 lr[VGIC_NR_LR];

    setup(true);
    vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fold(&g, 1, lr, 1) == 0); // ELRSR: taken and completed; pending before and after
    assert(!spi()->active && spi()->latched);
    assert(vgic_wfi_pending(&g, 1));
    assert(vgic_lr_fill(&g, 1, lr) == 1 && lr[0] == LR(ICH_LR_STATE_PENDING, false));
}

// 1c: two edges before the guest takes anything are one interrupt (architectural), whether or not the first is in an LR.
static void edges_before_the_take_merge(void)
{
    u64 lr[VGIC_NR_LR];

    setup(true);
    vgic_spi_pulse(&g, SPI);
    vgic_spi_pulse(&g, SPI);
    assert(g.diag.merged == 1 && g.diag.repend == 0);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    vgic_spi_pulse(&g, SPI); // in an LR, not taken
    assert(vgic_lr_fold(&g, 1, lr, 0) == 0);
    assert(spi()->latched && !spi()->repend); // still pending in the LR: merged
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    assert(vgic_lr_fold(&g, 1, lr, 1) == 1);
    assert(!spi()->latched && !vgic_wfi_pending(&g, 1)); // one delivery, nothing left
}

// 1d: no second edge, no second interrupt; ICPENDR drops a kept one.
static void one_edge_one_interrupt(void)
{
    u64 lr[VGIC_NR_LR];

    setup(true);
    vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    assert(vgic_lr_fold(&g, 1, lr, 1) == 1);
    assert(!spi()->latched && vgic_lr_fill(&g, 1, lr) == 0);

    vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    vgic_spi_pulse(&g, SPI);
    assert(spi()->repend);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ICPENDR_BASE + 4 * (SPI / 32), 1u << (SPI % 32)));
    assert(!spi()->repend && !spi()->latched);
    // ISPENDR while loaded is a second pend like an edge
    vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ISPENDR_BASE + 4 * (SPI / 32), 1u << (SPI % 32)));
    assert(vgic_lr_fold(&g, 1, lr, 1) == 0);
    assert(vgic_wfi_pending(&g, 1));
}

// 2: Windows moves the SPI to vCPU 2 while vCPU 1 runs its handler. vCPU 1 keeps the active LR until its EOI; vCPU 2 gets the next edge.
static void retarget_while_active(bool edge)
{
    u64 lr[VGIC_NR_LR], lr2[VGIC_NR_LR];

    setup(edge);
    if (edge)
        vgic_spi_pulse(&g, SPI);
    else
        vgic_spi_set_line(&g, SPI, true);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    lr[0] = GUEST(lr[0], ICH_LR_STATE_ACTIVE);
    assert(vgic_lr_fold(&g, 1, lr, 0) == 1);
    assert(spi()->active && spi()->active_cpu == 1);
    route(SPI, 2);
    assert(g.diag.retarget_busy == 1);
    // the acknowledging vCPU still carries it (the old fill dropped the LR: its EOI then found nothing and the SPI stayed active for ever)
    assert(vgic_lr_fill(&g, 1, lr) == 1 && lr[0] == LR(ICH_LR_STATE_ACTIVE, !edge));
    assert(g.diag.active_foreign == 1);
    // the new target holds nothing of it while it is active elsewhere, not even with a new edge or the line still high
    if (edge)
        vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fill(&g, 2, lr2) == 0);
    assert(!vgic_wfi_pending(&g, 2));
    // the EOI on vCPU 1: the LR is free
    assert(vgic_lr_fold(&g, 1, lr, 1) == 1);
    assert(g.diag.fold_foreign == 1);
    assert(!spi()->active && spi()->active_cpu == 0xff);
    assert(vgic_lr_fill(&g, 1, lr) == 0);
    // now the pending state (the new edge, or the level still high) is vCPU 2's
    assert(vgic_wfi_pending(&g, 2));
    assert(vgic_lr_fill(&g, 2, lr2) == 1 && lr2[0] == LR(ICH_LR_STATE_PENDING, !edge));
    assert(vgic_lr_fold(&g, 2, lr2, 1) == (edge ? 1u : 0u)); // a level still high is as pending after the EOI as before
    if (!edge)
        vgic_spi_set_line(&g, SPI, false); // the forwarder's EOI step (usbpt_fold_eoi)
    assert(!spi()->active && !vgic_wfi_pending(&g, 2) && !vgic_wfi_pending(&g, 1));
}

// 3: moved while pending in vCPU 1's LR, and vCPU 1's guest takes it before its next exit: the fold must see it (it skipped an SPI
// routed elsewhere, the fill dropped the LR, and the EOI went to EOIcount with nothing to complete).
static void retarget_while_loaded(void)
{
    u64 lr[VGIC_NR_LR];

    setup(true);
    vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    route(SPI, 2);
    assert(g.diag.retarget_busy == 1);
    lr[0] = GUEST(lr[0], ICH_LR_STATE_ACTIVE);
    assert(vgic_lr_fold(&g, 1, lr, 0) == 1);
    assert(spi()->active && spi()->active_cpu == 1 && !spi()->latched);
    assert(vgic_lr_fill(&g, 1, lr) == 1 && lr[0] == LR(ICH_LR_STATE_ACTIVE, false));
    assert(vgic_eoicount_fold(&g, 2, lr, 1) == 0 && spi()->active); // another vCPU's EOIcount is not its EOI
    assert(g.diag.eoicount_miss == 1);
    assert(vgic_lr_fold(&g, 1, lr, 1) == 1);
    assert(!spi()->active);

    // not taken on vCPU 1: it leaves vCPU 1's LRs at the next fill and vCPU 2 delivers it
    setup(true);
    vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    route(SPI, 2);
    assert(vgic_lr_fold(&g, 1, lr, 0) == 0);
    assert(vgic_lr_fill(&g, 1, lr) == 0);
    assert(vgic_lr_fill(&g, 2, lr) == 1 && lr[0] == LR(ICH_LR_STATE_PENDING, false));
}

// A vCPU that goes away (CPU_OFF) cannot keep an SPI active; a pulse on a level-configured or unrouted SPI is counted.
static void leftovers(void)
{
    u64 lr[VGIC_NR_LR];

    setup(true);
    vgic_spi_pulse(&g, SPI);
    assert(vgic_lr_fill(&g, 1, lr) == 1);
    lr[0] = GUEST(lr[0], ICH_LR_STATE_ACTIVE);
    assert(vgic_lr_fold(&g, 1, lr, 0) == 1 && spi()->active);
    vgic_cpu_reset(&g, 1);
    assert(!spi()->active && spi()->active_cpu == 0xff);

    setup(false);
    vgic_spi_pulse(&g, SPI);
    assert(g.diag.level_pulse == 1 && !vgic_wfi_pending(&g, 1));
    setup(true);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ICENABLER_BASE + 4 * (SPI / 32), 1u << (SPI % 32)));
    vgic_spi_pulse(&g, SPI);
    assert(g.diag.unrouted == 1 && g.diag.edges == 1 && !vgic_wfi_pending(&g, 1));
    assert(vgic_gicd_write32(&g, VGIC_GICD_ISENABLER_BASE + 4 * (SPI / 32), 1u << (SPI % 32)));
    assert(vgic_wfi_pending(&g, 1)); // latched while disabled, delivered at the enable
}

int main(void)
{
    edge_after_the_take_fires_again();
    edge_after_the_eoi_fires_again();
    edges_before_the_take_merge();
    one_edge_one_interrupt();
    retarget_while_active(true);
    retarget_while_active(false);
    retarget_while_loaded();
    leftovers();
    puts("virtual GICv3 SPI list-register tests OK");
    return 0;
}
