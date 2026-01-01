// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_asc_mbox.h"

/* Poll reg until (reg & mask) != 0 equals want_set, or timeout_us has elapsed. */
static agx_status wait_bits(agx_dev *dev, uint32_t reg, uint32_t mask, bool want_set, uint32_t timeout_us)
{
    for (uint32_t waited = 0;; waited += AGX_MBOX_POLL_US) {
        bool set = (agx_rd32(dev->os, dev->asc_base + reg) & mask) != 0;

        if (set == want_set)
            return AGX_OK;
        if (waited >= timeout_us)
            return AGX_ETIMEDOUT;
        agx_udelay(dev->os, AGX_MBOX_POLL_US);
    }
}

agx_status agx_mbox_try_send_locked(agx_dev *dev, uint64_t msg0, uint64_t msg1)
{
    /* macOS gates on EMPTY once per eight sends through a credit counter ; gating every
     * send on FULL being clear is the conservative form of the same wait. */
    if (agx_rd32(dev->os, dev->asc_base + AGX_ASC_INBOX0_CTRL) & AGX_ASC_INBOX0_CTRL_FULL)
        return AGX_EAGAIN;
    /* _inbox: word0 then word1, no control register touched , V6:238 [PROVEN] */
    agx_wr64(dev->os, dev->asc_base + AGX_ASC_INBOX0_DATA0, msg0);
    agx_wr64(dev->os, dev->asc_base + AGX_ASC_INBOX0_DATA1, msg1);
    return AGX_OK;
}

agx_status agx_mbox_send(agx_dev *dev, uint64_t msg0, uint64_t msg1, uint32_t timeout_us)
{
    for (uint32_t waited = 0;; waited += AGX_MBOX_POLL_US) {
        agx_status st;

        agx_tx_lock(dev->os);
        st = agx_mbox_try_send_locked(dev, msg0, msg1);
        agx_tx_unlock(dev->os); /* the delay below runs without the lock */
        if (st == AGX_OK)
            return AGX_OK;
        if (waited >= timeout_us) {
            agx_log(dev->os, "agx mbox: inbox full for %u us\n", timeout_us);
            return AGX_ETIMEDOUT;
        }
        agx_udelay(dev->os, AGX_MBOX_POLL_US);
    }
}

bool agx_mbox_rx_ready(agx_dev *dev)
{
    /* getMailboxBulk: (ctrl & 0xf00000) == 0 means nothing pending [PROVEN] */
    return (agx_rd32(dev->os, dev->asc_base + AGX_ASC_OUTBOX0_CTRL) & AGX_ASC_OUTBOX0_CTRL_PENDING) != 0;
}

agx_status agx_mbox_recv(agx_dev *dev, uint64_t *msg0, uint64_t *msg1, uint32_t timeout_us)
{
    agx_status st = wait_bits(dev, AGX_ASC_OUTBOX0_CTRL, AGX_ASC_OUTBOX0_CTRL_PENDING, true, timeout_us);

    if (st != AGX_OK)
        return st;
    /* RECV0 (0x8830) first, then RECV1 (0x8838): m1n1's order. Hardware run gpu-real-m1 (2026-11-17, gfx-asc on the M5 Pro) settled
     * conflict C1: with macOS's analysed order (RECV1 first) the firmware's first word after RUN read back 0 and the FIFO
     * showed one word produced and consumed (OUTBOX0_CTRL 0x00021100), i.e. the RECV1 read took the entry and RECV0 was empty. The
     * same RECV0-then-RECV1 order runs the PMP ASC on this SoC (openboot/src/asc.c). */
    *msg0 = agx_rd64(dev->os, dev->asc_base + AGX_ASC_OUTBOX0_DATA0);
    *msg1 = agx_rd64(dev->os, dev->asc_base + AGX_ASC_OUTBOX0_DATA1);
    return AGX_OK;
}

void agx_asc_outbox_gate(agx_dev *dev, bool on)
{
    uint32_t v = agx_rd32(dev->os, dev->asc_base + AGX_ASC_OUTBOX0_CTRL);

    /* _enableOutbox: *(u32 *)(regs + 0x8114) = (old & 0xfffffffe) | param [PROVEN] */
    agx_wr32(dev->os, dev->asc_base + AGX_ASC_OUTBOX0_CTRL,
             (v & ~AGX_ASC_OUTBOX0_CTRL_ENABLE) | (on ? AGX_ASC_OUTBOX0_CTRL_ENABLE : 0u));
}

agx_status agx_asc_state_read(agx_dev *dev, struct agx_asc_state *out)
{
    if (dev == NULL || out == NULL)
        return AGX_EINVAL;
    out->cpu_control = agx_rd32(dev->os, dev->asc_base + AGX_ASC_CPU_CONTROL);
    out->idle_status = agx_rd32(dev->os, dev->asc_base + AGX_ASC_IDLE_STATUS);
    out->outbox_ctrl = agx_rd32(dev->os, dev->asc_base + AGX_ASC_OUTBOX0_CTRL);
    out->rvbar = agx_rd64(dev->os, dev->gfx_base + agx_asc_rvbar_off(dev));
    return AGX_OK;
}

uint32_t agx_asc_rvbar_off(const agx_dev *dev)
{
    return dev->asc_rvbar_off ? dev->asc_rvbar_off : AGX_OFF_ASC_GFX_RVBAR;
}

agx_status agx_asc_start(agx_dev *dev)
{
    uint64_t base = dev->asc_base;
    uint64_t rvbar = agx_rd64(dev->os, dev->gfx_base + agx_asc_rvbar_off(dev));
    uint32_t v;

    /* precondition (design 8.6): iBoot loaded the image; bit 0 of RVBAR, G17X 18.4 _mapFirmware [PROVEN code]; RVBAR at offset 0 of reg[1] INFERRED-strong (U18-a); value HWQ-A6 [UNRESOLVED] */
    if (!(rvbar & AGX_ASC_RVBAR_LOADED)) {
        agx_log(dev->os, "agx: fw-not-loaded rvbar=0x%llx\n", (unsigned long long)rvbar);
        return AGX_EUNRESOLVED;
    }
    /* startCPUWithOptions, device writes in order [PROVEN order]. The
     * interrupt enables of step 6 are no-ops on V6 (V6:73); _mapFirmware takes the iBoot
     * branch on gfx-asc (pre-loaded) and does not write RVBAR .
     * _enableOutbox(1) comes before _runCPU, i.e. before the RTKit handshake, on macOS ( [PROVEN]); whether the
     * polled FIFO status needs the bit is not in the observation, so macOS order is the default. dev->asc_outbox_late keeps the line
     * gated off until the hand-off (agx_rtkit_gfx_init) instead. */
    agx_asc_outbox_gate(dev, !dev->asc_outbox_late);
    v = agx_rd32(dev->os, base + AGX_ASC_CPU_CONTROL);
    if (!(v & AGX_ASC_CPU_CONTROL_RUN)) { /* design step 2: RUN only if not running */
        agx_wr32(dev->os, base + AGX_ASC_CPU_CONTROL, v | AGX_ASC_CPU_CONTROL_RUN); /* _runCPU(true), the last device write , V6:222 */
        agx_log(dev->os, "agx: asc RUN cpu_control 0x%x -> 0x%x\n", v, v | AGX_ASC_CPU_CONTROL_RUN);
    } else {
        agx_log(dev->os, "agx: asc already running cpu_control 0x%x\n", v);
    }
    dev->asc_started = 1;
    return AGX_OK;
}
