// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* A fake DWC3 core for the driver tests: a register file at FAKE_DWC3_BASE behind fake_mem's MMIO
 * hook, where DEPCMD, DCTL, DGCMD and the event ring behave like the hardware, and the DMA window the
 * driver puts the event ring and its TRBs in. Every MMIO read advances fake_now by tick_per_read.
 *
 * The same fake plays the host. It follows the TRBs the driver armed, by IOVA, the way the core does:
 * StartXfer gives it the first TRB, a link TRB owned by hardware (HWO) is followed, a TRB whose HWO is
 * clear stops the transfer (the host is NAKed). A finished TRB gets HWO cleared and the residue in its
 * size word; LST ends the transfer, and IOC raises XferComplete (with LST) or XferInProgress, if the
 * endpoint's last SETEPCONFIG enabled that event. TRBs are read when the host acts; StartXfer only looks
 * at the first one, to count startxfer_unowned.
 * DCTL.CSFTRST empties the event ring and resets every endpoint, as the soft reset does.
 * ep arguments are USB endpoint addresses: 0x01 is bulk OUT 1 (physical 2), 0x81 bulk IN 1 (physical 3), 0x82 bulk IN 2 (physical 5). */
#ifndef FAKE_DWC3_H
#define FAKE_DWC3_H

#include "types.h"

struct dbg_dwc3;

#define FAKE_DWC3_BASE 0x40000000ULL

struct fake_dwc3 {
    u32 regs[0x10000 / 4];
    int cmdact_reads;            /* CMDACT is already set on stuck_ep (or on any ep if stuck_ep < 0) before the driver writes; clears after this many reads; <0 = stuck forever */
    int post_cmdact_reads;       /* CMDACT raised by a DEPCMD write clears after this many reads (default 1); <0 = stuck forever */
    int depcmd_while_cmdact;     /* count of DEPCMD writes that arrived while CMDACT was set (a guard bug) */
    u64 t_depcmd_write;          /* fake_now at the last DEPCMD write */
    bool csftrst_stuck;          /* DCTL.CSFTRST never self-clears */
    int stuck_ep;                /* -1 none */
    bool startxfer_fail;
    int startxfer_unowned;       /* StartXfer whose first TRB (if inside the DMA window) had HWO clear */
    bool run_stop_clear_allowed; /* else any DCTL write clearing RUN_STOP fails the test */
    int run_stop_sets;           /* DCTL writes that took RUN_STOP from clear to set */
    bool halt_stuck;             /* DSTS.DEVCTRLHLT does not set when RUN_STOP is cleared */
    int endxfer_halted;          /* EndTransfer commands that arrived with RUN_STOP clear */
    u32 cmdlog[256][4]; int ncmd;  /* ep, cmd word, par0, par1 per DEPCMD issue; ncmd keeps counting past 256 */
    u64 tick_per_read;           /* fake_now += this on each MMIO read (default 10 = 10 us) */
};
extern struct fake_dwc3 fdw;

/* Back to the power-on state, with dma[0..dma_size) at iova_base as the controller sees it. */
void fake_dwc3_reset(void *dma, u64 iova_base, u32 dma_size);
/* One event into the ring the driver programmed, and GEVNTCOUNT up by 4. */
void fake_dwc3_push_event(u32 ev);
/* dwc3_poll(d, fake_now) polls times. */
void fake_dwc3_drive(struct dbg_dwc3 *d, u32 polls);

/* The driver that fake_dwc3_setup polls: call it after dwc3_init, the generic setup() has no d. */
void fake_dwc3_attach(struct dbg_dwc3 *d);
/* A control transfer from the host: SETUP into EP0's SETUP TRB, an IN data stage into in_data (at most
 * min(wLength, in_max) bytes), the status stage, with the driver polled after every step and XferNotReady
 * raised where the core would. The first call on a fake that never saw a bus reset does one. The driver
 * must have a CONTROL_SETUP TRB armed and, per stage, a TRB of the right type (the fake fails the test
 * if not). Returns the IN bytes (0 for a no-data request) or -1 if the driver stalled EP0. A SETUP
 * clears the stall. An OUT data stage (bmRequestType bit 7 clear, wLength > 0) sends min(wLength, in_max) bytes of in_data after raising XferNotReady(data) and returns 0. */
int  fake_dwc3_setup(const u8 setup[8], u8 *in_data, u32 in_max);
/* The host writes len bytes to a bulk OUT endpoint: filled into the armed TRBs in order, the last one
 * touched completes short unless it was full (a zero-length write completes one TRB with nothing in
 * it). Returns the bytes taken; less than len means the TRBs ran out (the host would be NAKed). 0 on a
 * halted endpoint or a disconnected bus. */
u32  fake_dwc3_host_out(u8 ep, const void *data, u32 len);
/* The host reads a bulk IN endpoint: every armed TRB that still fits in max is sent whole, in order.
 * Returns the bytes; *zlps is set to the zero-length TRBs sent. */
u32  fake_dwc3_host_in(u8 ep, void *buf, u32 max, u32 *zlps);
/* The host resets the bus: USBRST, then CONNECTDONE (high speed), if DEVTEN enables them. */
void fake_dwc3_bus_reset(void);
/* The cable is pulled: DISCONN, and no transfer moves until the next bus reset. */
void fake_dwc3_disconnect(void);
/* TRBs with HWO set that the core would reach from where it is, a link TRB followed, up to the end of
 * the transfer (LST): what is armed. */
u32  fake_dwc3_armed(u8 ep);

#endif
