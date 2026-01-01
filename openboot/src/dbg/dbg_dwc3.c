/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include <string.h>

#include "dbg/dbg_config.h"
#include "dbg/dbg_desc.h"
#include "dbg/dbg_dwc3.h"

/* Automatic link recovery is off in images (hw 2026-11-13 with c8f1f44 installed: the debug device left the bus 1 s after enumerating and the
 * re-init did not bring it back); the host tests build with it on. `usb reset` in the monitor still restarts the core by hand. */
#ifndef DBG_USB_AUTORECOVER
#define DBG_USB_AUTORECOVER 0
#endif
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_util.h"

#define DMA_PAGE        0x4000 /* DART page: every DMA allocation is a multiple of it */
#define SCRATCHPAD_SIZE 0x4000
#define RESTART_RETRY_MS 1000 /* a restart whose bring-up failed is tried again this long after */
#define RESET_SETTLE_MS 100 /* usb_dwc3.c:1123-1290 waits this long after each reset step */
#define SNPSID_DWC_USB31 0x33310000
#define BULK_OUT 2 /* physical endpoints of the bulk pair, USB addresses 0x01 and 0x81 */
#define BULK_IN  3
/* K32, answered by observation (hardware gate M1.2a): the host also reads bulk IN 0x82, the KIS push
 * endpoint, which carries its own IN queue beside the 0x81 reply queue. Physical 4 (0x02 OUT) is
 * unused, never started, and only sits inside the loop bounds below. */
#define BULK_PUSH 5
#define BULK_MPS 512 /* high speed, as the configuration descriptor says */
/* K9: StartNewConfig takes parameter 0 at init (usb_dwc3.c:1123-1290) and 2 on every
 * SET_CONFIGURATION (observed behaviour of AppleUSBXDCI "cmd 9 StartNewConfig", audit B6; with 0 on the M5
 * EP0's transfer resources were reassigned, hardware gate M1.1) */
#define STARTNEWCONFIG(param) (DWC3_DEPCMD_DEPSTARTCFG | DWC3_DEPCMD_PARAM(param))
/*
 * Bulk TRB control words against the observed behaviour's (guide 3.1; the bit names are INFERRED):
 *   0x41d  HWO|CHN|CSP|NORMAL|ISP_IMI  chained to the next TRB, no event
 *   0xc19  HWO|CSP|NORMAL|ISP_IMI|IOC  a plain TRB with an event
 *   0xc03  HWO|LST|ISP_IMI|IOC         ends the transfer (TRBCTL field 0)
 * Every ring TRB here is 0xc19, the IN ones and a ZLP included. Each one is its own TD, so 0x41d has
 * no use, and none ends the transfer, so neither has 0xc03: a ring runs until EndXfer, and its IOC
 * raises XferInProgress, which is why the bulk DEPCFG enables that event.
 */
#define BULK_TRB_CTRL                                                                        \
    (DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_CSP | DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_ISP_IMI | \
     DWC3_TRB_CTRL_IOC)

/*
 * K11: whether the controller's DMA is IO-coherent is open. It is assumed to be (WB, barriers only);
 * DBG_DMA_NONCOHERENT cleans and invalidates each range the CPU and the controller hand to each
 * other: after the CPU writes it, and before the CPU reads what the controller wrote.
 */
#ifdef DBG_DMA_NONCOHERENT
static void dma_sync(const void *p, u64 n)
{
    dbg_dc_civac(p, n);
    dbg_dsb();
}
#else
#define dma_sync(p, n) ((void)(p), (void)(n))
#endif

static u32 rd(const struct dbg_dwc3 *d, u32 off)
{
    return dbg_rd32(d->regs + off);
}

static void wr(const struct dbg_dwc3 *d, u32 off, u32 v)
{
    dbg_wr32(d->regs + off, v);
}

static void rmw(const struct dbg_dwc3 *d, u32 off, u32 clear, u32 set)
{
    wr(d, off, (rd(d, off) & ~clear) | set);
}

/* Reads off until bit is clear or ms have passed: true if it cleared, with the last value in
 * *val. At least one read, however short the bound. */
static bool wait_clear(const struct dbg_dwc3 *d, u32 off, u32 bit, u32 ms, u32 *val)
{
    u64 end = dbg_now() + (u64)ms * dbg_ticks_per_ms();

    for (;;) {
        *val = rd(d, off);
        if (!(*val & bit))
            return true;
        if (dbg_now() >= end)
            return false;
    }
}

/* Paced by register reads, which are also what advances the clock on the host. */
static void settle(const struct dbg_dwc3 *d, u32 ms)
{
    u64 end = dbg_now() + (u64)ms * dbg_ticks_per_ms();

    while (dbg_now() < end)
        rd(d, DWC3_GSTS);
}

/* The core sets DSTS.DEVCTRLHLT once RUN_STOP is clear and it has stopped (observation AppleUSBXDCI
 * stopDeviceController: waits for bit 22 set). False if it did not within tun->cmd_wait_ms. */
static bool wait_halted(const struct dbg_dwc3 *d)
{
    u64 end = dbg_now() + (u64)d->tun->cmd_wait_ms * dbg_ticks_per_ms();

    while (!(rd(d, DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT)) {
        if (dbg_now() >= end)
            return false;
    }
    return true;
}

/* Time since then in ticks; 0 for a stamp ahead of the clock (a watchdog now that was read before the poll stamped it). */
static u64 elapsed(u64 now, u64 then)
{
    return now > then ? now - then : 0;
}

/* One record in the event log for the main core's screen (dbg_usb_evlog.h); the clock is read only when a log is kept. */
static void note(const struct dbg_dwc3 *d, u32 kind, u32 a, u32 b, u32 c, u32 n, u32 arg)
{
    if (d->evlog)
        dwc3_evlog_push(d->evlog, dbg_now(), kind, a, b, c, n, arg);
}

int dwc3_depcmd(struct dbg_dwc3 *d, u32 phys_ep, u32 cmd, u32 p0, u32 p1, u32 p2)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    u32 code = cmd & 0xf;
    u32 v;

    /* guide 3.4: no DEPCMD write while the previous command is still active, except for
     * SETEPCONFIG and DEPSTARTCFG */
    if (code != DWC3_DEPCMD_SETEPCONFIG && code != DWC3_DEPCMD_DEPSTARTCFG &&
        !wait_clear(d, DWC3_DEPCMD(phys_ep), DWC3_DEPCMD_CMDACT, d->tun->cmd_wait_ms, &v))
        goto timeout;

    wr(d, DWC3_DEPCMDPAR0(phys_ep), p0);
    wr(d, DWC3_DEPCMDPAR1(phys_ep), p1);
    wr(d, DWC3_DEPCMDPAR2(phys_ep), p2);
    dbg_dmb();
    /* observed behaviour of AppleUSBXDCI: UpdateXfer and EndXfer carry the index StartXfer returned in bits 22:16 */
    if (code == DWC3_DEPCMD_ENDTRANSFER)
        cmd |= DWC3_DEPCMD_HIPRI_FORCERM | DWC3_DEPCMD_PARAM(ep->rsc_idx);
    else if (code == DWC3_DEPCMD_UPDATETRANSFER)
        cmd |= DWC3_DEPCMD_PARAM(ep->rsc_idx);
    wr(d, DWC3_DEPCMD(phys_ep), cmd | DWC3_DEPCMD_CMDACT);
    dbg_dmb();

    if (!wait_clear(d, DWC3_DEPCMD(phys_ep), DWC3_DEPCMD_CMDACT, d->tun->cmd_wait_ms, &v))
        goto timeout;
    d->cmd_fail = 0; /* the controller answered, with a status or not */
    ep->tmo_row = 0;
    ep->last_cmd = code;
    ep->last_status = DWC3_DEPCMD_STATUS(v);
    if (DWC3_DEPCMD_STATUS(v)) {
        ep->n_cmd_err++;
        dbg_trace("dwc3: ep%u cmd %x status %x", phys_ep, cmd, DWC3_DEPCMD_STATUS(v));
        d->stats.cmd_errors++;
        note(d, DWC3_EV_CMD_FAIL, phys_ep, 0, DWC3_DEPCMD_STATUS(v), d->stats.cmd_errors, cmd);
        return DWC3_EIO;
    }
    if (code == DWC3_DEPCMD_STARTTRANSFER) {
        ep->rsc_idx = DWC3_DEPCMD_GET_RSC_IDX(v);
        ep->started = true;
    } else if (code == DWC3_DEPCMD_ENDTRANSFER) {
        ep->started = false;
    }
    return 0;

timeout:
    ep->last_cmd = code;
    ep->last_status = DWC3_CMD_ST_TIMEOUT;
    ep->started = false;
    ep->cmd_flagged = true;
    ep->tmo_row++;
    d->stats.cmd_timeouts++;
    d->cmd_fail++;
    note(d, DWC3_EV_CMD_FAIL, phys_ep, 1, 0, d->stats.cmd_timeouts, cmd);
    dbg_trace("dwc3: ep%u cmd %x timed out", phys_ep, cmd);
    return DWC3_ETIMEDOUT;
}

static int dgcmd(const struct dbg_dwc3 *d, u32 cmd, u32 par)
{
    u32 v;

    wr(d, DWC3_DGCMDPAR, par);
    wr(d, DWC3_DGCMD, cmd | DWC3_DGCMD_CMDACT);
    if (!wait_clear(d, DWC3_DGCMD, DWC3_DGCMD_CMDACT, d->tun->cmd_wait_ms, &v)) {
        dbg_trace("dwc3: dgcmd %x timed out", cmd);
        return DWC3_ETIMEDOUT;
    }
    return DWC3_DGCMD_STATUS(v) ? DWC3_EIO : 0;
}

/* The next whole DART pages of the DMA window; their IOVA goes to *iova. NULL if it is full. */
static void *dma_alloc(struct dbg_dwc3 *d, u32 size, u64 *iova)
{
    void *p = d->dma + d->dma_used;

    size = (size + DMA_PAGE - 1) & ~(u32)(DMA_PAGE - 1);
    if (d->dma_size - d->dma_used < size)
        return NULL;
    *iova = d->iova + d->dma_used;
    d->dma_used += size;
    return p;
}

static int ep_config(struct dbg_dwc3 *d, u32 phys_ep, u32 type, u32 mps, u64 now)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    u32 p0 = DWC3_DEPCFG_EP_TYPE(type) | DWC3_DEPCFG_MAX_PACKET_SIZE(mps);
    u32 p1 = DWC3_DEPCFG_XFER_COMPLETE_EN | DWC3_DEPCFG_XFER_NOT_READY_EN | DWC3_DEPCFG_EP_NUMBER(phys_ep);
    int ret;

    if (type != DWC3_DEPCMD_TYPE_CONTROL) {
        p0 |= DWC3_DEPCFG_FIFO_NUMBER(phys_ep);
        p1 |= DWC3_DEPCFG_XFER_IN_PROGRESS_EN;
    }
    if (type == DWC3_DEPCMD_TYPE_INTR)
        p1 |= DWC3_DEPCFG_BINTERVAL_M1(10); /* bInterval 11 - 1 */
    ret = dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_SETEPCONFIG, p0, p1, 0);
    if (!ret)
        ret = dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_SETTRANSFRESOURCE, 1, 0, 0);
    if (ret)
        return ret;
    ep->num = phys_ep >> 1;
    ep->dir = phys_ep & 1;
    ep->type = type;
    ep->mps = mps;
    ep->last_progress = now;
    return 0;
}

/* EP0's TRBs and buffers; the OUT ring's TRBs follow it in the same DMA allocation. */
struct dwc3_ctl_dma {
    /* [0] EP0 OUT: SETUP, then an OUT status; [1] EP0 IN: the data stage, then an IN status */
    struct dwc3_trb trb[2];
    u8 setup[8];
    u8 data[256]; /* the IN data stage (the CDC configuration descriptor is 67 bytes); status TRBs point here too, with length 0 */
} __attribute__((aligned(16)));

static u64 iova_of(const struct dbg_dwc3 *d, const void *p)
{
    return d->iova + ((const u8 *)p - d->dma);
}

static u16 le16(const u8 *p)
{
    return p[0] | p[1] << 8;
}

static u32 trb_next(const struct dbg_dwc3_ep *ep, u32 i)
{
    return i + 1 == ep->nring - 1 ? 0 : i + 1;
}

/* A ring's last TRB links back to its first. */
static void ring_link(const struct dbg_dwc3 *d, struct dbg_dwc3_ep *ep)
{
    u64 ring = iova_of(d, ep->ring);

    ep->ring[ep->nring - 1].bpl = (u32)ring;
    ep->ring[ep->nring - 1].bph = ring >> 32;
    ep->ring[ep->nring - 1].ctrl = DWC3_TRBCTL_LINK_TRB | DWC3_TRB_CTRL_HWO;
}

/* The control allocation with the three rings' TRBs behind it, and the OUT, IN and push buffers. The
 * OUT TRBs get their buffer addresses here, once; arm_out_ring does the rest. */
static int alloc_ctl(struct dbg_dwc3 *d)
{
    struct dbg_dwc3_ep *out = &d->ep[BULK_OUT], *in = &d->ep[BULK_IN], *push = &d->ep[BULK_PUSH];
    u32 n = d->tun->out_trbs, q = d->tun->in_queue;
    u32 size = sizeof *d->ctl + (n + 1 + 2 * (2 * q + 1)) * sizeof(struct dwc3_trb);
    u64 ctl_iova, out_iova;

    d->ctl = dma_alloc(d, size, &ctl_iova);
    d->out_buf = dma_alloc(d, n * d->tun->out_trb_size, &out_iova);
    d->in.slot_size = DWC3_IN_MAX_LEN;
    d->in.buf = dma_alloc(d, q * d->in.slot_size, &d->in.iova);
    d->push.slot_size = DWC3_PUSH_MAX_LEN;
    d->push.buf = dma_alloc(d, q * d->push.slot_size, &d->push.iova);
    if (!d->ctl || !d->out_buf || !d->in.buf || !d->push.buf)
        return DWC3_EIO;
    memset(d->ctl, 0, size);
    out->ring = (struct dwc3_trb *)(d->ctl + 1);
    out->nring = n + 1;
    in->ring = out->ring + out->nring;
    in->nring = 2 * q + 1; /* a data TRB and a ZLP TRB per slot at most */
    push->ring = in->ring + in->nring;
    push->nring = 2 * q + 1;
    for (u32 i = 0; i < n; i++) {
        u64 a = out_iova + (u64)i * d->tun->out_trb_size;

        out->ring[i].bpl = (u32)a;
        out->ring[i].bph = a >> 32;
    }
    ring_link(d, out);
    ring_link(d, in);
    ring_link(d, push);
    dma_sync(d->ctl, size);
    return 0;
}

/* The OUT ring: out_trbs TRBs, all owned by the hardware, and one StartXfer. */
static int arm_out_ring(struct dbg_dwc3 *d)
{
    struct dbg_dwc3_ep *ep = &d->ep[BULK_OUT];
    u32 n = d->tun->out_trbs;
    u64 ring = iova_of(d, ep->ring);

#if DWC3_OUT_CHAIN
    ep->armed_chain = d->out_chain;
    if (d->out_chain) {
    for (u32 i = 0; i < n; i++) {
        ep->ring[i].size = d->tun->out_trb_size;
        ep->ring[i].ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_CSP | DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_ISP_IMI |
                           (i + 1 == n ? DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC : DWC3_TRB_CTRL_CHN);
    }
    ep->enq = ep->deq = 0;
    ep->armed = n;
    ep->xc = false;
    ep->posted_at = dbg_now();
    dma_sync(ep->ring, n * sizeof *ep->ring);
    dbg_dmb();
    return dwc3_depcmd(d, BULK_OUT, DWC3_DEPCMD_STARTTRANSFER, ring >> 32, (u32)ring, 0);
    }
#endif
#if DWC3_OUT_SIMPLE
    ep->ring[0].size = DWC3_OUT_SIMPLE_SIZE;
    dbg_dmb();
    ep->ring[0].ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_LST | DWC3_TRBCTL_NORMAL;
    ep->enq = ep->deq = 0;
    ep->armed = 1;
    ep->xc = false;
    ep->posted_at = dbg_now();
    dma_sync(ep->ring, sizeof *ep->ring);
    dbg_dmb();
    return dwc3_depcmd(d, BULK_OUT, DWC3_DEPCMD_STARTTRANSFER, ring >> 32, (u32)ring, 0);
#endif
    for (u32 i = 0; i < n; i++) {
        ep->ring[i].size = d->tun->out_trb_size;
        ep->ring[i].ctrl = BULK_TRB_CTRL;
    }
    ep->enq = ep->deq = 0;
    ep->armed = n;
    dma_sync(ep->ring, ep->nring * sizeof *ep->ring);
    dbg_dmb();
    return dwc3_depcmd(d, BULK_OUT, DWC3_DEPCMD_STARTTRANSFER, ring >> 32, (u32)ring, 0);
}

/* EndXfer on an endpoint that has a transfer, or may have one (a command on it timed out). Any
 * answer leaves the endpoint idle, a status error included (no transfer was running); only a
 * timeout is a failure. */
static int end_xfer(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    bool may_run = ep->started || ep->cmd_flagged;
    int ret = 0;

    ep->cmd_flagged = false;
    if (may_run)
        ret = dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_ENDTRANSFER, 0, 0, 0);
    ep->started = false;
    return ret == DWC3_ETIMEDOUT ? ret : 0;
}

/* Gives every OUT TRB the hardware has finished to rx, in order, and back to the hardware, in the
 * same pass: rx first, since the data is still in the buffer. The TRBs say what is done, not the
 * events, so a lost event costs nothing. */
static void out_reap(struct dbg_dwc3 *d)
{
    struct dbg_dwc3_ep *ep = &d->ep[BULK_OUT];
    u32 size = d->tun->out_trb_size, done = ep->n_complete;

#if DWC3_OUT_CHAIN
    if (ep->armed_chain) {
    /* the chain: every TRB the hardware gave back since the last pass, oldest first; when the last one is back and its XferComplete came, the next chain */
    while (d->configured && ep->started && ep->deq < d->tun->out_trbs) {
        struct dwc3_trb *t = &ep->ring[ep->deq];
        u32 residue;

        dma_sync(t, sizeof *t);
        if (t->ctrl & DWC3_TRB_CTRL_HWO)
            return;
        dbg_dmb();
        residue = DWC3_TRB_SIZE_LENGTH(t->size);
        if (residue > size)
            residue = size;
        ep->n_complete++;
        ep->n_short += residue != 0;
        ep->last_len = size - residue;
        ep->n_bytes += ep->last_len;
        ep->n_zero += ep->last_len == 0;
        if (ep->last_len > ep->max_len)
            ep->max_len = ep->last_len;
        if (size != residue) {
            dma_sync(d->out_buf + (u64)ep->deq * size, size - residue);
            if (d->rx)
                d->rx(d->rx_ctx, d->out_buf + (u64)ep->deq * size, size - residue, residue != 0);
        }
        ep->deq++;
        d->out_at = dbg_now();
        d->host_talked = true;
        d->futile = 0;
        if (ep->deq == d->tun->out_trbs)
            ep->posted_at = d->out_at; /* the last one is back: its XferComplete is due now */
    }
    if (d->configured && ep->started && ep->deq == d->tun->out_trbs) {
        if (!ep->xc) {
            if (elapsed(dbg_now(), ep->posted_at) / dbg_ticks_per_ms() < 50)
                return;
            ep->n_xcfb++;
        }
        ep->started = false;
        ep->xc = false;
        if (arm_out_ring(d)) /* the watchdog starts it again */
            ep->n_rearm_fail++;
    }
    (void)done;
    return;
    }
#endif
#if DWC3_OUT_SIMPLE
    size = DWC3_OUT_SIMPLE_SIZE;
    /* one TRB on ring[0]: done when the hardware gave it back and its XferComplete came (50 ms later without the event); the bytes go to the receiver, then the next one starts */
    while (d->configured && ep->started) {
        struct dwc3_trb *t = &ep->ring[0];
        u32 residue;

        dma_sync(t, sizeof *t);
        if (t->ctrl & DWC3_TRB_CTRL_HWO)
            break;
        if (!ep->xc) {
            if (elapsed(dbg_now(), ep->posted_at) / dbg_ticks_per_ms() < 50)
                break;
            ep->n_xcfb++;
        }
        dbg_dmb();
        residue = DWC3_TRB_SIZE_LENGTH(t->size);
        if (residue > size)
            residue = size;
        ep->started = false;
        ep->xc = false;
        ep->n_complete++;
        ep->n_short += residue != 0;
        ep->last_len = size - residue;
        ep->n_bytes += ep->last_len;
        ep->n_zero += ep->last_len == 0;
        if (ep->last_len > ep->max_len)
            ep->max_len = ep->last_len;
        dma_sync(d->out_buf, size - residue);
        if (d->rx && size != residue)
            d->rx(d->rx_ctx, d->out_buf, size - residue, residue != 0);
        d->out_at = dbg_now();
        d->host_talked = true;
        d->futile = 0;
        if (arm_out_ring(d)) { /* the watchdog starts it again */
            ep->n_rearm_fail++;
            break;
        }
    }
    (void)done;
    return;
#endif
    for (u32 i = 0; d->configured && i < d->tun->out_trbs; i++) {
        struct dwc3_trb *t = &ep->ring[ep->deq];
        u32 residue;

        dma_sync(t, sizeof *t);
        if (t->ctrl & DWC3_TRB_CTRL_HWO)
            break;
        dbg_dmb();
        residue = DWC3_TRB_SIZE_LENGTH(t->size);
        if (residue > size)
            residue = size;
        dma_sync(d->out_buf + (u64)ep->deq * size, size - residue);
        if (d->rx)
            d->rx(d->rx_ctx, d->out_buf + (u64)ep->deq * size, size - residue, residue != 0);
        ep->n_complete++;
        ep->n_short += residue != 0;
        ep->last_len = size - residue;
        if (ep->last_len > ep->max_len)
            ep->max_len = ep->last_len;
        t->size = size;
        dbg_dmb();
        t->ctrl = BULK_TRB_CTRL;
        dma_sync(t, sizeof *t);
        ep->deq = trb_next(ep, ep->deq);
    }
    if (ep->n_complete != done) { /* the host is sending */
        d->out_at = dbg_now();
        d->host_talked = true;
        d->futile = 0;
#if DWC3_OUT_UPDXFER
        /* the TRBs are the hardware's again: tell the controller, as a queue does, instead of waiting for an XferNotReady that a controller with nothing left to
         * run may not send. An answered error is left alone (the watchdog's kick decides); a timeout has already marked the endpoint. */
        if (ep->started && d->configured)
            dwc3_depcmd(d, BULK_OUT, DWC3_DEPCMD_UPDATETRANSFER, 0, 0, 0);
#endif
    }
}

/* Bit i set: the OUT ring's TRB i is the hardware's (HWO). */
static u32 out_hwo_mask(const struct dbg_dwc3 *d)
{
    const struct dbg_dwc3_ep *ep = &d->ep[BULK_OUT];
    u32 m = 0;

    for (u32 i = 0; ep->ring && i < d->tun->out_trbs && i < 32; i++) {
        dma_sync(&ep->ring[i], sizeof ep->ring[i]);
        if (ep->ring[i].ctrl & DWC3_TRB_CTRL_HWO)
            m |= 1u << i;
    }
    return m;
}

/* Bit i set: TRB i of the endpoint's ring is the hardware's (HWO); the link TRB, whose HWO is always set, is not counted. */
static u32 ring_hwo_mask(const struct dbg_dwc3_ep *ep)
{
    u32 m = 0;

    for (u32 i = 0; ep->ring && i + 1 < ep->nring && i < 32; i++) {
        dma_sync(&ep->ring[i], sizeof ep->ring[i]);
        if (ep->ring[i].ctrl & DWC3_TRB_CTRL_HWO)
            m |= 1u << i;
    }
    return m;
}

static void diag_fill_in(struct dbg_dwc3 *d, u32 phys_ep, struct dwc3_diag_in *o, u64 now)
{
    const struct dbg_dwc3_ep *ep = &d->ep[phys_ep];

    o->started = ep->started;
    o->cmd_flagged = ep->cmd_flagged;
    o->used = (phys_ep == BULK_PUSH ? d->push : d->in).used;
    o->n_complete = ep->n_complete;
    o->n_notready = ep->n_notready;
    o->hwo = ring_hwo_mask(ep);
    o->depcmd = rd(d, DWC3_DEPCMD(phys_ep));
    o->last_cmd = ep->last_cmd;
    o->last_status = ep->last_status;
    o->cmd_err = ep->n_cmd_err;
    o->idle_ms = ep->last_cmpl_at ? elapsed(now, ep->last_cmpl_at) / dbg_ticks_per_ms() : DWC3_DIAG_NEVER;
    o->kicks = ep->n_kick;
    o->restarts = ep->n_restart;
    o->recovers = ep->n_recover;
}

void dwc3_diag_fill(struct dbg_dwc3 *d, struct dwc3_diag *out)
{
    const struct dbg_dwc3_ep *ep = &d->ep[BULK_OUT];
    u64 now = dbg_now();

    memset(out, 0, sizeof *out);
    diag_fill_in(d, BULK_IN, &out->in[0], now);
    diag_fill_in(d, BULK_PUSH, &out->in[1], now);
    out->out_idle_ms = d->out_at ? elapsed(now, d->out_at) / dbg_ticks_per_ms() : DWC3_DIAG_NEVER;
    out->configured = d->configured;
    out->k_ebusy = d->stats.in_ebusy;
    out->unhandled = d->stats.unhandled;
    out->last_unhandled = d->last_unhandled;
    out->ep2_started = ep->started;
    out->n_complete = ep->n_complete;
    out->n_notready = ep->n_notready;
    out->hwo = out_hwo_mask(d);
    out->depcmd = rd(d, DWC3_DEPCMD(BULK_OUT));
    out->gevntcount = rd(d, DWC3_GEVNTCOUNT(0));
    out->dsts = rd(d, DWC3_DSTS);
    out->kicks = d->out_kicks;
    out->out_short = ep->n_short;
    out->out_xcfb = ep->n_xcfb;
    out->out_rafail = ep->n_rearm_fail;
    out->out_cerr = ep->n_cmd_err;
    out->out_bytes = ep->n_bytes;
    out->out_zero = ep->n_zero;
    out->out_xci = ep->n_xcidle;
    out->in_xcfb = d->ep[BULK_IN].n_xcfb;
    out->out_last = ep->last_len;
    out->out_max = ep->max_len;
    out->ep0_state = d->ep0_state;
    for (u32 i = 0; i < 5; i++)
        out->ep0_n[i] = d->ep0_n[i];
    out->ep0_last_nrdy = d->ep0_last_nrdy;
    out->ep0_last_ev = d->ep0_last_ev;
    out->setup_ph = d->setup_ph[0] | d->setup_ph[1] << 8 | d->setup_ph[2] << 16 | (u32)d->setup_ph[3] << 24;
    out->setup_n = d->setup_n;
    for (u32 i = 0; i < 4; i++) {
        out->setup_w[2 * i] = d->setup_log[i][0] | d->setup_log[i][1] << 8 | d->setup_log[i][2] << 16 | (u32)d->setup_log[i][3] << 24;
        out->setup_w[2 * i + 1] = d->setup_log[i][4] | d->setup_log[i][5] << 8 | d->setup_log[i][6] << 16 | (u32)d->setup_log[i][7] << 24;
    }
    out->d_resets = d->stats.resets;
    out->d_disc = d->stats.disconnects;
    out->d_ulst = d->stats.ulst;
    out->d_link = DWC3_DSTS_USBLNKST(out->dsts);
    out->d_erratic = d->stats.erratic;
    out->d_halted = d->ep[BULK_OUT].halted | d->ep[BULK_IN].halted << 1;
}

#if DWC3_OUT_UPDXFER
/* Watchdog: the OUT transfer is running but nothing has happened on the endpoint (no completion, no XferNotReady) for DWC3_OUT_KICK_MS, and the hardware owns TRBs:
 * one UpdateTransfer per quiet spell. An error answer means the controller has no transfer there: the endpoint is marked idle and the ring is armed again. */
static void out_kick_check(struct dbg_dwc3 *d, u64 now)
{
    struct dbg_dwc3_ep *ep = &d->ep[BULK_OUT];
    u32 n = ep->n_complete + ep->n_notready, mask;
    int ret;

    if (!d->out_seen_at || n != d->out_seen_n) {
        d->out_seen_n = n;
        d->out_seen_at = now;
        d->out_kicked = false;
        return;
    }
    mask = out_hwo_mask(d);
    if (!dwc3_out_kick_due(ep->started, d->host_talked, mask, elapsed(now, d->out_seen_at) / dbg_ticks_per_ms(), d->out_kicked))
        return;
    d->out_kicked = true;
    d->out_kicks++;
    ret = dwc3_depcmd(d, BULK_OUT, DWC3_DEPCMD_UPDATETRANSFER, 0, 0, 0);
    if (ret == DWC3_EIO)
        ep->started = false;
    note(d, DWC3_EV_OUT_KICK, ret ? 1 : 0, 0, 0, d->out_kicks, mask);
    dbg_trace("dwc3: OUT quiet %u ms, hwo %x: UpdateTransfer %d (#%u)", DWC3_OUT_KICK_MS, mask, ret, d->out_kicks);
}
#endif

static struct dbg_dwc3_inq *inq(struct dbg_dwc3 *d, u32 phys_ep)
{
    return phys_ep == BULK_PUSH ? &d->push : &d->in;
}

static void in_reset(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_inq *q = inq(d, phys_ep);

    q->head = q->used = 0;
    q->posted = 0;
    d->ep[phys_ep].xc = false;
    d->ep[phys_ep].enq = d->ep[phys_ep].deq = 0;
}

/* guide 3.2: an IN transfer that ends on a packet boundary needs a zero-length packet to end. */
static bool in_zlp(const struct dbg_dwc3 *d, u32 phys_ep, u32 len)
{
    return len && len % d->ep[phys_ep].mps == 0;
}

/* One IN TRB at enq, the hardware's as soon as it is written. */
static void in_trb(struct dbg_dwc3 *d, u32 phys_ep, u64 buf, u32 len)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    struct dwc3_trb *t = &ep->ring[ep->enq];

    t->bpl = (u32)buf;
    t->bph = buf >> 32;
    t->size = len;
    dbg_dmb();
    t->ctrl = BULK_TRB_CTRL;
    dma_sync(t, sizeof *t);
    ep->enq = trb_next(ep, ep->enq);
}

/* The TRBs of one slot: its data, and the ZLP when the data needs one. */
static void in_post(struct dbg_dwc3 *d, u32 phys_ep, u32 slot)
{
    struct dbg_dwc3_inq *q = inq(d, phys_ep);
    u64 buf = q->iova + (u64)slot * q->slot_size;

    in_trb(d, phys_ep, buf, q->len[slot]);
    if (in_zlp(d, phys_ep, q->len[slot]))
        in_trb(d, phys_ep, buf, 0);
}

static u32 in_oldest(const struct dbg_dwc3 *d, const struct dbg_dwc3_inq *q)
{
    return (q->head + d->tun->in_queue - q->used) % d->tun->in_queue;
}

#if DWC3_IN_SIMPLE
/* DWC3_IN_SIMPLE, EP 0x81: the oldest slot's data as one TRB on ring[0], HWO|LST|ISP_IMI (usb_dwc3_cdc_start_bulk_in_xfer's), StartTransfer; the slot is free once the TRB is
 * the driver's again and its XferComplete came. A multiple of the packet size gets a second, zero-length transfer. */
static bool in_simple(u32 phys_ep)
{
    return phys_ep == BULK_IN;
}

static int sin_start(struct dbg_dwc3 *d, bool zlp)
{
    struct dbg_dwc3_ep *ep = &d->ep[BULK_IN];
    struct dbg_dwc3_inq *q = &d->in;
    u32 slot = (q->head + d->tun->in_queue - q->used) % d->tun->in_queue;
    u64 buf = q->iova + (u64)slot * q->slot_size, ring = iova_of(d, &ep->ring[0]);
    struct dwc3_trb *t = &ep->ring[0];
    int ret;

    t->bpl = (u32)buf;
    t->bph = buf >> 32;
    t->size = zlp ? 0 : q->len[slot];
    dbg_dmb();
    t->ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_LST | DWC3_TRBCTL_NORMAL;
    dma_sync(t, sizeof *t);
    ep->xc = false;
    ep->posted_at = dbg_now();
    q->posted = zlp ? 2 : 1;
    ret = dwc3_depcmd(d, BULK_IN, DWC3_DEPCMD_STARTTRANSFER, ring >> 32, (u32)ring, 0);
    if (ret) {
        q->posted = 0; /* the watchdog starts it again */
        t->ctrl &= ~DWC3_TRB_CTRL_HWO;
        dma_sync(t, sizeof *t);
    }
    return ret;
}

static void sin_reap(struct dbg_dwc3 *d)
{
    struct dbg_dwc3_ep *ep = &d->ep[BULK_IN];
    struct dbg_dwc3_inq *q = &d->in;
    struct dwc3_trb *t = &ep->ring[0];

    while (d->configured && q->used && q->posted) {
        u32 slot = (q->head + d->tun->in_queue - q->used) % d->tun->in_queue;

        dma_sync(t, sizeof *t);
        if (t->ctrl & DWC3_TRB_CTRL_HWO)
            return;
        if (!ep->xc) {
            /* TRB done, event not seen: the event is only to say the transfer ended, so a missing one is waited for 50 ms */
            if (elapsed(dbg_now(), ep->posted_at) / dbg_ticks_per_ms() < 50)
                return;
            ep->xc = true;
            ep->n_xcfb++;
        }
        ep->started = false;
        ep->xc = false;
        if (q->posted == 1 && in_zlp(d, BULK_IN, q->len[slot])) {
            if (sin_start(d, true))
                return;
            continue;
        }
        q->posted = 0;
        q->used--;
        ep->n_complete++;
        ep->last_progress = dbg_now();
        ep->last_cmpl_at = ep->last_progress;
        if (q->used && sin_start(d, false))
            return;
    }
}
#else
#define in_simple(ep) false
#endif

/* Frees the slots whose TRBs the hardware has finished, oldest first. */
static void in_reap(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    struct dbg_dwc3_inq *q = inq(d, phys_ep);
    u32 done = ep->n_complete;

#if DWC3_IN_SIMPLE
    if (in_simple(phys_ep)) {
        sin_reap(d);
        return;
    }
#endif
    while (d->configured && q->used) {
        u32 last = ep->deq;

        if (in_zlp(d, phys_ep, q->len[in_oldest(d, q)]))
            last = trb_next(ep, last);
        dma_sync(&ep->ring[last], sizeof ep->ring[last]);
        if (ep->ring[last].ctrl & DWC3_TRB_CTRL_HWO)
            break;
        ep->deq = trb_next(ep, last);
        q->used--;
        ep->n_complete++;
    }
    if (ep->n_complete != done) { /* the host read: what still waits, waits from now */
        ep->last_progress = dbg_now();
        ep->last_cmpl_at = ep->last_progress;
    }
}

/* StartXfer at the oldest TRB still in flight; nothing to start when the queue is empty. */
static int in_start(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    u64 ring;

    in_reap(d, phys_ep);
    if (!inq(d, phys_ep)->used)
        return 0;
#if DWC3_IN_SIMPLE
    if (in_simple(phys_ep))
        return inq(d, phys_ep)->posted || ep->started ? 0 : sin_start(d, false);
#endif
    ring = iova_of(d, &ep->ring[ep->deq]);
    return dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_STARTTRANSFER, ring >> 32, (u32)ring, 0);
}

/* The TRBs still in flight written again from the slots, for a transfer that was ended. */
static int in_restart(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    struct dbg_dwc3_inq *q = inq(d, phys_ep);

    in_reap(d, phys_ep);
#if DWC3_IN_SIMPLE
    if (in_simple(phys_ep)) {
        q->posted = 0; /* the oldest slot goes out again from the start */
        return in_start(d, phys_ep);
    }
#endif
    ep->enq = ep->deq;
    for (u32 i = 0; i < q->used; i++)
        in_post(d, phys_ep, (in_oldest(d, q) + i) % d->tun->in_queue);
    return in_start(d, phys_ep);
}

static int in_submit(struct dbg_dwc3 *d, u32 phys_ep, const void *data, u32 len)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    struct dbg_dwc3_inq *q = inq(d, phys_ep);
    u32 slot = q->head;

    if (!d->configured)
        return DWC3_ENOTCONN;
    if (len > q->slot_size)
        return DWC3_EIO;
    /* The controller corrupts a second push TD posted while one is in flight (F3, hw-2026-11-06-m12
     * sessions 21-24; EP 0x81 is not affected). */
    if (phys_ep == BULK_PUSH) {
        in_reap(d, phys_ep);
        if (q->used)
            return DWC3_EBUSY;
    }
    if (q->used == d->tun->in_queue)
        return DWC3_EBUSY;
    if (!q->used) /* nothing waited: this reply's wait starts now (dwc3_in_wait_ms) */
        ep->last_progress = dbg_now();
    memcpy(q->buf + (u64)slot * q->slot_size, data, len);
    dma_sync(q->buf + (u64)slot * q->slot_size, len);
    q->len[slot] = len;
#if DWC3_IN_SIMPLE
    if (in_simple(phys_ep)) {
        q->head = (slot + 1) % d->tun->in_queue;
        q->used++;
        if (!ep->cmd_flagged)
            in_start(d, phys_ep); /* nothing in flight: this one goes now */
        return 0;
    }
#endif
    in_post(d, phys_ep, slot);
    q->head = (slot + 1) % d->tun->in_queue;
    q->used++;
    /* The data is queued whatever happens next: a start that fails is retried by the watchdog, and
     * so is an update, which loses the transfer. */
    if (ep->cmd_flagged)
        return 0;
    if (!ep->started)
        in_start(d, phys_ep);
    else if (dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_UPDATETRANSFER, 0, 0, 0))
        ep->started = false;
    return 0;
}

int dwc3_in_submit(struct dbg_dwc3 *d, const void *data, u32 len)
{
    int ret = in_submit(d, BULK_IN, data, len);

    if (ret == DWC3_EBUSY)
        d->stats.in_ebusy++;
    return ret;
}

u32 dwc3_in_free(const struct dbg_dwc3 *d)
{
    return d->tun->in_queue - d->in.used;
}

u32 dwc3_in_pending(struct dbg_dwc3 *d)
{
    in_reap(d, BULK_IN);
    return d->in.used;
}

int dwc3_push_submit(struct dbg_dwc3 *d, const void *data, u32 len)
{
    return in_submit(d, BULK_PUSH, data, len);
}

u32 dwc3_push_free(const struct dbg_dwc3 *d)
{
    return !d->push.used;
}

void dwc3_ep_recover(struct dbg_dwc3 *d, u32 phys_ep, u64 now)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    int ret;

    if (phys_ep == BULK_OUT)
        out_reap(d); /* what the host sent before the stall is not lost */
    ret = end_xfer(d, phys_ep);
    if (!ret)
        ret = dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_CLEARSTALL, 0, 0, 0);
    if (!ret && d->toggle_reset)
        ret = d->toggle_reset(d, phys_ep);
    if (!ret) {
        ep->halted = false;
        ret = phys_ep == BULK_OUT ? arm_out_ring(d) : in_restart(d, phys_ep);
    }
    ep->cmd_flagged = ret != 0;
    ep->n_recover++;
    ep->last_progress = now;
}

/* The bulk pair is gone: what was queued is dropped and, if the mux was running, it starts over. why: DWC3_END_*, for the event log. */
static void unconfigure(struct dbg_dwc3 *d, u32 why)
{
    bool was_configured = d->configured;

    d->configured = false;
    d->out_at = 0;
    in_reset(d, BULK_IN);
    in_reset(d, BULK_PUSH);
    if (was_configured)
        note(d, DWC3_EV_SESSION_CLOSE, why, 0, 0, d->stats.sessions, 0);
    if (was_configured && d->config_hook)
        d->config_hook(d->config_ctx, false);
}

/* The hardware has nothing to run: it says so with XferNotReady, and an update makes it look at the
 * TRBs again. */
static void bulk_notready(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];

    ep->n_notready++;
    if (in_simple(phys_ep))
        return; /* the one TRB is there or the next start comes with the XferComplete: nothing to update */
#if DWC3_OUT_SIMPLE || DWC3_OUT_CHAIN
    if (phys_ep == BULK_OUT) {
        if (!ep->started && d->configured)
            arm_out_ring(d); /* between a completion and the next start: the next start is now */
        return;
    }
#endif
    if (ep->started && (phys_ep == BULK_OUT || inq(d, phys_ep)->used) &&
        dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_UPDATETRANSFER, 0, 0, 0))
        ep->started = false;
}

/* The IN transfer has ended, but its TRBs still say the hardware owns them: a transfer started at
 * ring[0] would run on through the last session's and send their data. The link TRB stays. */
static void in_disown(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];

    for (u32 i = 0; i < ep->nring - 1; i++)
        ep->ring[i].ctrl &= ~DWC3_TRB_CTRL_HWO;
    dma_sync(ep->ring, ep->nring * sizeof(struct dwc3_trb));
}

/* guide 2 step 4: StartNewConfig, then configure and enable the bulk pair and the push endpoint,
 * then the OUT ring. */
static int set_configuration(struct dbg_dwc3 *d, u64 now)
{
    int ret = 0;

    unconfigure(d, DWC3_END_RECONFIG); /* a second SET_CONFIGURATION starts from nothing */
    for (u32 e = BULK_OUT; e <= BULK_PUSH && !ret; e++)
        if (d->ep[e].started)
            ret = dwc3_depcmd(d, e, DWC3_DEPCMD_ENDTRANSFER, 0, 0, 0);
    if (!ret)
        ret = dwc3_depcmd(d, 0, STARTNEWCONFIG(2), 0, 0, 0);
    if (!ret)
        ret = ep_config(d, BULK_OUT, DWC3_DEPCMD_TYPE_BULK, BULK_MPS, now);
    if (!ret)
        ret = ep_config(d, BULK_IN, DWC3_DEPCMD_TYPE_BULK, BULK_MPS, now);
    if (!ret)
        ret = ep_config(d, BULK_PUSH, DWC3_DEPCMD_TYPE_INTR, 16, now); /* the CDC notification endpoint as the descriptor declares it: interrupt, 16 bytes, bInterval 11 */
    if (ret)
        return ret;
    d->ep[BULK_OUT].halted = d->ep[BULK_IN].halted = false;
    in_disown(d, BULK_IN);
    in_disown(d, BULK_PUSH);
    dbg_dmb();
    wr(d, DWC3_DALEPENA, DWC3_DALEPENA_EP(0) | DWC3_DALEPENA_EP(1) | DWC3_DALEPENA_EP(BULK_OUT) |
                             DWC3_DALEPENA_EP(BULK_IN) | DWC3_DALEPENA_EP(BULK_PUSH));
    ret = arm_out_ring(d);
    if (ret)
        return ret;
    d->configured = true;
    d->reenum_done = true;
    d->cfg_at = now;
    d->stats.sessions++;
    note(d, DWC3_EV_SESSION_OPEN, 0, 0, 0, d->stats.sessions, 0);
    if (d->config_hook)
        d->config_hook(d->config_ctx, true);
    return 0;
}

bool dwc3_configured(const struct dbg_dwc3 *d)
{
    return d->configured;
}

void dwc3_set_config_hook(struct dbg_dwc3 *d, void (*fn)(void *ctx, bool configured), void *ctx)
{
    d->config_hook = fn;
    d->config_ctx = ctx;
}

/* One control stage: the TRB of EP0 physical endpoint ep, then StartXfer. */
static int ep0_xfer(struct dbg_dwc3 *d, u32 ep, u32 type, u64 buf, u32 len)
{
    struct dwc3_trb *t = &d->ctl->trb[ep];
    u64 trb = iova_of(d, t);

    t->bpl = (u32)buf;
    t->bph = buf >> 32;
    t->size = len;
    t->ctrl = type | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_HWO;
    dma_sync(d->ctl, sizeof *d->ctl); /* the TRB, and the IN data or SETUP buffer it points at */
    dbg_dmb();
    return dwc3_depcmd(d, ep, DWC3_DEPCMD_STARTTRANSFER, trb >> 32, (u32)trb, 0);
}

/* The stage change is the progress the watchdog times. */
static void ep0_set(struct dbg_dwc3 *d, enum dwc3_ep0_state state)
{
    d->ep0_state = state;
    d->ep[0].last_progress = dbg_now();
}

static int ep0_arm_setup(struct dbg_dwc3 *d)
{
    ep0_set(d, EP0_SETUP);
    return ep0_xfer(d, 0, DWC3_TRBCTL_CONTROL_SETUP, iova_of(d, d->ctl->setup),
                    sizeof d->ctl->setup);
}

/* Back to SETUP after a status stage or a stall. A SETUP that cannot be armed flags EP0 for the
 * watchdog. */
static void ep0_next_setup(struct dbg_dwc3 *d)
{
    if (ep0_arm_setup(d))
        d->ep[0].cmd_flagged = true;
}

/* A protocol stall of the control pipe, then SETUP armed again at once. */
static void ep0_stall(struct dbg_dwc3 *d)
{
    if (dwc3_depcmd(d, 0, DWC3_DEPCMD_SETSTALL, 0, 0, 0))
        d->ep[0].cmd_flagged = true;
    ep0_next_setup(d);
}

/* SET_FEATURE or CLEAR_FEATURE(ENDPOINT_HALT) on a bulk endpoint: 0, or -1 to stall the request.
 * Clearing runs the whole recovery (guide 3.3) whether or not the endpoint was halted. */
static int bulk_halt(struct dbg_dwc3 *d, u32 phys_ep, bool halt, u64 now)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];

    if (halt) {
        if (dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_SETSTALL, 0, 0, 0))
            return -1;
        ep->halted = true;
        return 0;
    }
    dwc3_ep_recover(d, phys_ep, now);
    return ep->cmd_flagged ? -1 : 0;
}

static int status_word(u8 *out, bool halted)
{
    out[0] = halted;
    out[1] = 0;
    return 2;
}

/* Runs the standard request in the 8 SETUP bytes s. The IN reply goes to ctl->data: its length is
 * the return value, 0 is a request without a data stage, -1 a stall. */
static int ep0_request(struct dbg_dwc3 *d, const u8 *s, u64 now)
{
    u8 *out = d->ctl->data;
    u16 value = le16(s + 2), index = le16(s + 4);

    if (!(s[0] & 0x80) && le16(s + 6))
        return -1; /* no handled request has an OUT data stage */
    switch (s[0] << 8 | s[1]) {
    case 0x0005: /* SET_ADDRESS */
        if (value > 127 || index)
            return -1;
        rmw(d, DWC3_DCFG, DWC3_DCFG_DEVADDR_MASK, DWC3_DCFG_DEVADDR(value));
        return 0;
    case 0x0009: /* SET_CONFIGURATION */
        return value == 1 && !index && !set_configuration(d, now) ? 0 : -1;
    case 0x0201: /* CLEAR_FEATURE */
    case 0x0203: /* SET_FEATURE */
        if (value != 0 /* ENDPOINT_HALT */ || !d->configured || (index != 0x01 && index != 0x81))
            return -1;
        return bulk_halt(d, index == 0x01 ? BULK_OUT : BULK_IN, s[1] == 3, now);
    case 0x010b: /* SET_INTERFACE: both interfaces have the one alternate setting */
        return value == 0 && index <= 1 ? 0 : -1;
    case 0x2122: /* CDC SET_CONTROL_LINE_STATE: DTR/RTS are noted, nothing else depends on them */
        d->dtr = value & 1;
        return index <= 1 ? 0 : -1;
    case 0xa121: /* CDC GET_LINE_CODING: what SET_LINE_CODING stored, as the m1n1 gadget answers */
        if (!d->line_coding[6]) { /* never set: 9600 8N1 */
            d->line_coding[0] = 0x80;
            d->line_coding[1] = 0x25;
            d->line_coding[6] = 8;
        }
        memcpy(out, d->line_coding, sizeof d->line_coding);
        return sizeof d->line_coding;
    case 0x8000: /* GET_STATUS, device */
        return status_word(out, false);
    case 0x8100: /* GET_STATUS, interface */
        return index <= 1 ? status_word(out, false) : -1;
    case 0x8200: /* GET_STATUS, endpoint */
        if (index == 0x00 || index == 0x80)
            return status_word(out, false);
        if (index == 0x01 || index == 0x81)
            return status_word(out, d->ep[index == 0x01 ? BULK_OUT : BULK_IN].halted);
        return -1;
    case 0x8006: { /* GET_DESCRIPTOR */
        u16 len;
        const u8 *p = dbg_desc_get(value >> 8, value & 0xff, &len);

        if (!p || len > sizeof d->ctl->data)
            return -1;
        memcpy(out, p, len);
        return len;
    }
    case 0x8008: /* GET_CONFIGURATION */
        out[0] = d->configured;
        return 1;
    case 0x810a: /* GET_INTERFACE */
        out[0] = 0;
        return index == 0 ? 1 : -1;
    }
    return -1;
}

/* SETUP has arrived: answer it, with a data stage, or wait for the status stage. */
static void ep0_setup_done(struct dbg_dwc3 *d, u64 now)
{
    const u8 *s = d->ctl->setup;
    u16 length = le16(s + 6);
    int n;

    dma_sync(d->ctl, sizeof *d->ctl);
    dbg_dmb();
    for (u32 i = 0; i < 8; i++)
        d->setup_log[d->setup_n % 4][i] = s[i];
    d->setup_ph[d->setup_n % 4] = 1;
    d->setup_n++;
    d->ep0_n[0]++;
    d->ep0_out_data = false;
    if (s[0] == 0x21 && s[1] == 0x20 && length == 7) { /* CDC SET_LINE_CODING: the OUT data stage, as the m1n1 gadget runs it: wait for the host's XferNotReady(data), then the data TRB (ep0_notready) */
        d->ep0_out_data = true;
        ep0_set(d, EP0_DATA_OUT);
        return;
    }
    n = ep0_request(d, s, now);
    if (n < 0) {
        ep0_stall(d);
        return;
    }
    if (n > length)
        n = length;
    if (!n) {
        ep0_set(d, EP0_STATUS_IN);
        return;
    }
    ep0_set(d, EP0_DATA_IN);
    if (ep0_xfer(d, 1, DWC3_TRBCTL_CONTROL_DATA, iova_of(d, d->ctl->data), n))
        ep0_stall(d);
}

/* The physical endpoint of the stage EP0 is in, whose TRB is the one in flight: SETUP and the OUT
 * stages use EP0 OUT, the IN stages EP0 IN. */
static u32 ep0_stage_ep(const struct dbg_dwc3 *d)
{
    return d->ep0_state == EP0_DATA_IN || d->ep0_state == EP0_STATUS_IN;
}

/* Marks a phase reached in the SETUP being served (the newest one in setup_log). */
static void ph_mark(struct dbg_dwc3 *d, u8 bit)
{
    if (d->setup_n)
        d->setup_ph[(d->setup_n - 1) % 4] |= bit;
}

static void ep0_complete(struct dbg_dwc3 *d, u32 ep, u64 now)
{
    /* A completion with no such TRB in flight: a stage that was ended, or a status with none issued
     * (the 1300003 branch of the old driver is not reproduced). */
    if (ep != ep0_stage_ep(d) || !d->ep[ep].started) {
        d->stats.unhandled++;
        return;
    }
    d->ep[ep].started = false;
    switch (d->ep0_state) {
    case EP0_SETUP:
        ep0_setup_done(d, now);
        break;
    case EP0_DATA_IN:
        d->ep0_n[2]++;
        ph_mark(d, 4);
        ep0_set(d, EP0_STATUS_OUT);
        break;
    case EP0_DATA_OUT:
        d->ep0_n[2]++;
        ph_mark(d, 4);
        if (d->ep0_out_data) {
            dma_sync(d->ctl, sizeof *d->ctl);
            dbg_dmb();
            for (u32 i = 0; i < 7; i++)
                d->line_coding[i] = d->ctl->data[i];
        }
        ep0_set(d, EP0_STATUS_IN);
        break;
    case EP0_STATUS_IN:
    case EP0_STATUS_OUT:
        d->ep0_n[4]++;
        ph_mark(d, 16);
        ep0_next_setup(d);
        break;
    }
}

/* The host is ready for the status stage: this is when its TRB is issued. */
static void ep0_notready(struct dbg_dwc3 *d, u32 ep, u32 status)
{
    bool status_stage = d->ep0_state == EP0_STATUS_IN || d->ep0_state == EP0_STATUS_OUT;
    u32 type;

    d->ep0_last_nrdy = ep << 8 | status;
    if (d->ep0_state == EP0_DATA_OUT && status == DEPEVT_STATUS_CONTROL_DATA && ep == 0 && !d->ep[0].started) {
        /* the host is ready to send the OUT data stage: this is when its TRB is issued (a whole max-packet buffer) */
        d->ep0_n[1]++;
        ph_mark(d, 2);
        if (ep0_xfer(d, 0, DWC3_TRBCTL_CONTROL_DATA, iova_of(d, d->ctl->data), 64))
            ep0_stall(d);
        return;
    }
    if (status == DEPEVT_STATUS_CONTROL_STATUS && status_stage)
        d->ep0_n[3]++;
    if (status != DEPEVT_STATUS_CONTROL_STATUS || !status_stage || ep != ep0_stage_ep(d) ||
        d->ep[ep].started) {
        d->stats.unhandled++;
        return;
    }
    /* after IN data the status stage is a three-stage one, after none a two-stage one */
    type = d->ep0_state == EP0_STATUS_OUT || d->ep0_out_data ? DWC3_TRBCTL_CONTROL_STATUS3
                                                              : DWC3_TRBCTL_CONTROL_STATUS2;
    ph_mark(d, 8);
    if (ep0_xfer(d, ep, type, iova_of(d, d->ctl->data), 0))
        ep0_stall(d);
}

static void connect_done(struct dbg_dwc3 *d, u64 now)
{
    d->connect_at = now;
    d->speed = rd(d, DWC3_DSTS) & DWC3_DSTS_CONNECTSPD;
    d->ep[0].mps = d->ep[1].mps = 64;
    dbg_trace("dwc3: connected, speed %u", d->speed);
}

/* The host's side of the link is not expected to move data: suspended (U2 sleep, U3 suspend, early suspend) or resuming. */
static bool link_is_quiet(u32 st)
{
    return st == DWC3_LINK_STATE_U2 || st == DWC3_LINK_STATE_U3 || st == DWC3_LINK_STATE_RX_DET || st == DWC3_LINK_STATE_RESUME;
}

/* A DISCONN has ended a configuration (a pulled cable, the port reset that AppleHPM logs as "No plug detected"): the controller is re-initialised at the
 * next watchdog pass, while the host is away, not before DWC3_RECOVER_HOLDOFF_MS after the last recovery. A DISCONN with no configuration live (the host
 * had not finished enumerating) and every USBRST (the host resets the bus in each enumeration, and a host that resets it and then does not configure is
 * another program's business: test reenum_stops_after_configure) start nothing; bus_reset has already started the session over. */
static void link_lost(struct dbg_dwc3 *d, bool was_configured, bool disconnect, u64 now)
{
    u64 earliest = d->recover_at + (u64)DWC3_RECOVER_HOLDOFF_MS * dbg_ticks_per_ms();

    if (!disconnect || !was_configured)
        return;
    d->pend_cause = DWC3_RC_DISCONNECT;
    d->pend_at = d->stats.recoveries && now < earliest ? earliest : now;
}

/* USBRST and DISCONN (spec 5.3): every transfer ends, the address goes back to 0, the bulk pair is
 * unconfigured and EP0 waits for SETUP again. A stall set by the host goes with the reset. */
static void bus_reset(struct dbg_dwc3 *d, bool disconnect)
{
    for (u32 e = 0; e <= BULK_PUSH; e++)
        end_xfer(d, e);
    for (u32 e = BULK_OUT; e <= BULK_IN; e++) {
        if (d->ep[e].halted && !dwc3_depcmd(d, e, DWC3_DEPCMD_CLEARSTALL, 0, 0, 0))
            d->ep[e].halted = false;
    }
    rmw(d, DWC3_DCFG, DWC3_DCFG_DEVADDR_MASK, 0);
    unconfigure(d, disconnect ? DWC3_END_DISCONNECT : DWC3_END_RESET);
    ep0_next_setup(d);
}

/* EP0 stuck in a stage, or with no SETUP armed (watchdog 3): both directions end, the control pipe
 * stalls, SETUP is armed again. */
static void ep0_recover(struct dbg_dwc3 *d, u64 now)
{
    end_xfer(d, 0);
    end_xfer(d, 1);
    ep0_stall(d);
    d->ep[0].n_recover++;
    d->ep[0].last_progress = now;
}

static void bulk_event(struct dbg_dwc3 *d, u32 phys_ep, u32 event)
{
    if (event == DWC3_DEPEVT_XFERCOMPLETE || event == DWC3_DEPEVT_XFERINPROGRESS) {
        if (phys_ep == BULK_OUT) {
#if DWC3_OUT_SIMPLE || DWC3_OUT_CHAIN
            if (event == DWC3_DEPEVT_XFERCOMPLETE) {
                d->ep[phys_ep].xc = true;
                d->ep[phys_ep].n_xcidle += !d->ep[phys_ep].started;
            }
#endif
            out_reap(d);
        } else {
            if (in_simple(phys_ep) && event == DWC3_DEPEVT_XFERCOMPLETE)
                d->ep[phys_ep].xc = true;
            in_reap(d, phys_ep);
        }
    } else if (event == DWC3_DEPEVT_XFERNOTREADY) {
        bulk_notready(d, phys_ep);
    } else {
        d->stats.unhandled++;
    }
}

static void handle_event(struct dbg_dwc3 *d, u32 raw, u64 now)
{
    union dwc3_event ev = {.raw = raw};
    u32 ep = ev.depevt.endpoint_number, unhandled = d->stats.unhandled;

    if (ev.type.is_devspec) {
        if (ev.devt.type == DWC3_DEVT_CONNECTDONE) {
            connect_done(d, now);
            note(d, DWC3_EV_CONNECT, d->speed, 0, 0, 0, 0);
        } else if (ev.devt.type == DWC3_DEVT_USBRST || ev.devt.type == DWC3_DEVT_DISCONN) {
            bool was_configured = d->configured, disconnect = ev.devt.type == DWC3_DEVT_DISCONN;

            if (!disconnect) {
                d->stats.resets++;
                note(d, DWC3_EV_BUS_RESET, 0, 0, 0, d->stats.resets, 0);
            } else {
                d->stats.disconnects++;
                d->connect_at = 0; /* a pulled cable spends no try; the next CONNECTDONE re-arms */
                note(d, DWC3_EV_DISCONNECT, d->link_state, was_configured, 0, d->stats.disconnects, 0);
            }
            bus_reset(d, disconnect);
            link_lost(d, was_configured, disconnect, now);
        } else if (ev.devt.type == DWC3_DEVT_ULSTCHNG) {
            u32 before = d->link_state;

            d->stats.ulst++;
            d->link_state = ev.devt.event_info & DWC3_LINK_STATE_MASK;
            if (d->link_state != before)
                note(d, DWC3_EV_LINK, before, d->link_state, 0, d->stats.ulst, 0);
        } else if (ev.devt.type == DWC3_DEVT_ERRTICERR) {
            d->stats.erratic++;
            note(d, DWC3_EV_ERRATIC, d->link_state, 0, 0, d->stats.erratic, 0);
            if (d->stats.erratic == 1) /* the first only: the count says the rest */
                dbg_trace("dwc3: erratic error event (link state %u)", d->link_state);
        } else {
            d->stats.unhandled++;
        }
    } else if (ep <= 1 && ev.depevt.endpoint_event == DWC3_DEPEVT_XFERCOMPLETE) {
        d->ep0_last_ev = raw;
        ep0_complete(d, ep, now);
    } else if (ep <= 1 && ev.depevt.endpoint_event == DWC3_DEPEVT_XFERNOTREADY) {
        d->ep0_last_ev = raw;
        ep0_notready(d, ep, ev.depevt.status);
    } else if (ep == BULK_OUT || ep == BULK_IN || ep == BULK_PUSH) {
        bulk_event(d, ep, ev.depevt.endpoint_event);
    } else {
        d->stats.unhandled++;
    }
    if (d->stats.unhandled != unhandled) /* which one: the screen's vital signs show the raw word of the last */
        d->last_unhandled = raw;
}

/* From the soft reset to RUN_STOP, on memory dwc3_init has allocated. */
static int core_start(struct dbg_dwc3 *d, u64 now)
{
    u32 v;
    int ret;

    /* reset the device side of the controller, then soft reset the core and the PHYs */
    rmw(d, DWC3_DCTL, 0, DWC3_DCTL_CSFTRST);
    if (!wait_clear(d, DWC3_DCTL, DWC3_DCTL_CSFTRST, d->tun->cmd_wait_ms, &v)) {
        dbg_trace("dwc3: CSFTRST did not clear");
        return DWC3_ETIMEDOUT;
    }
    rmw(d, DWC3_GCTL, 0, DWC3_GCTL_CORESOFTRESET);
    rmw(d, DWC3_GUSB3PIPECTL(0), 0, DWC3_GUSB3PIPECTL_PHYSOFTRST);
    rmw(d, DWC3_GUSB2PHYCFG(0), 0, DWC3_GUSB2PHYCFG_PHYSOFTRST);
    settle(d, RESET_SETTLE_MS);
    rmw(d, DWC3_GUSB3PIPECTL(0), DWC3_GUSB3PIPECTL_PHYSOFTRST, 0);
    rmw(d, DWC3_GUSB2PHYCFG(0), DWC3_GUSB2PHYCFG_PHYSOFTRST, 0);
    settle(d, RESET_SETTLE_MS);
    rmw(d, DWC3_GCTL, DWC3_GCTL_CORESOFTRESET, 0);
    settle(d, RESET_SETTLE_MS);

    /* device only, high speed */
    rmw(d, DWC3_GCTL, DWC3_GCTL_SCALEDOWN_MASK | DWC3_GCTL_DISSCRAMBLE | DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_OTG),
        DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_DEVICE));
    rmw(d, DWC3_DCFG, DWC3_DCFG_SPEED_MASK, DWC3_DCFG_HIGHSPEED);

    memset(d->scratch, 0, SCRATCHPAD_SIZE);
    memset((void *)d->evt, 0, DWC3_EVENT_BUFFERS_SIZE);
    d->evt_pos = 0;
    dma_sync(d->scratch, SCRATCHPAD_SIZE);
    dma_sync((const void *)d->evt, DWC3_EVENT_BUFFERS_SIZE);
    dbg_dmb();

    ret = dgcmd(d, DWC3_DGCMD_SET_SCRATCHPAD_ADDR_LO, (u32)d->scratch_iova);
    if (!ret)
        ret = dgcmd(d, DWC3_DGCMD_SET_SCRATCHPAD_ADDR_HI, d->scratch_iova >> 32);
    if (ret)
        return ret;

    wr(d, DWC3_GEVNTADRLO(0), (u32)d->evt_iova);
    wr(d, DWC3_GEVNTADRHI(0), d->evt_iova >> 32);
    wr(d, DWC3_GEVNTSIZ(0), DWC3_EVENT_BUFFERS_SIZE);
    wr(d, DWC3_GEVNTCOUNT(0), 0);
    wr(d, DWC3_DEVTEN, DWC3_DEVTEN_DISCONNEVTEN | DWC3_DEVTEN_USBRSTEN | DWC3_DEVTEN_CONNECTDONEEN | DWC3_DEVTEN_ULSTCNGEN |
                           DWC3_DEVTEN_ERRTICERREN);

    ret = dwc3_depcmd(d, 0, STARTNEWCONFIG(0), 0, 0, 0);
    if (!ret)
        ret = ep_config(d, 0, DWC3_DEPCMD_TYPE_CONTROL, 64, now);
    if (!ret)
        ret = ep_config(d, 1, DWC3_DEPCMD_TYPE_CONTROL, 64, now);
    if (ret)
        return ret;
    wr(d, DWC3_DALEPENA, DWC3_DALEPENA_EP(0) | DWC3_DALEPENA_EP(1));
    ret = ep0_arm_setup(d);
    if (ret)
        return ret;

    if (d->clear_susp) { /* dwc3_reconnect: the PHY is not left suspended when the host attaches */
        v = rd(d, DWC3_GUSB2PHYCFG(0));
        d->susp_was = (v & DWC3_GUSB2PHYCFG_SUSPHY) != 0;
        if (d->susp_was)
            rmw(d, DWC3_GUSB2PHYCFG(0), DWC3_GUSB2PHYCFG_SUSPHY, 0);
    }
    /* no self-disconnect: this and dwc3_restart's clear are the only RUN_STOP writes (spec 5.3); a dark boot has none */
    if (!d->dark)
        rmw(d, DWC3_DCTL, 0, DWC3_DCTL_RUN_STOP);
    return 0;
}

static int init_core(struct dbg_dwc3 *d, const struct dbg_dwc3_cfg *cfg, u64 now)
{
    u32 id;

    memset(d, 0, sizeof *d);
    d->evlog = cfg->evlog;
    d->out_chain = DWC3_OUT_CHAIN && DWC3_OUT_MODE_DEFAULT;
    d->regs = cfg->regs;
    d->tun = cfg->tun;
    d->dma = cfg->dma;
    d->iova = cfg->iova_base;
    d->dma_size = cfg->dma_size;
    d->toggle_reset = cfg->toggle_reset;
    d->dark = cfg->dark;
    d->dart_base = cfg->dart_base;

    id = rd(d, DWC3_GSNPSID);
    if ((id & DWC3_GSNPSID_MASK) != SNPSID_DWC_USB31) {
        dbg_trace("dwc3: no core at %lx, GSNPSID %x", d->regs, id);
        return DWC3_EIO;
    }
    if (!d->tun->in_queue || d->tun->in_queue > DWC3_IN_QUEUE_MAX)
        return DWC3_EIO;

    d->scratch = dma_alloc(d, SCRATCHPAD_SIZE, &d->scratch_iova);
    d->evt = dma_alloc(d, DWC3_EVENT_BUFFERS_SIZE, &d->evt_iova);
    if (!d->scratch || !d->evt || alloc_ctl(d))
        return DWC3_EIO;
    return core_start(d, now);
}

int dwc3_init(struct dbg_dwc3 *d, const struct dbg_dwc3_cfg *cfg, u64 now)
{
    int ret = init_core(d, cfg, now);

    note(d, DWC3_EV_INIT, cfg->why, 0, 0, 0, (u32)ret);
    return ret;
}

/* The only RUN_STOP clear: `monitor usb reset`, reenum_tick and the retry in dwc3_watchdog call this.
 * Transfers end while the core runs, then RUN_STOP clears and the core is given time to halt (Apple's
 * softDisconnect and stopDeviceController, observation) before the reset. A failed bring-up leaves the link down
 * for good unless something starts it again: restart_pending hands that to the watchdog. */
static int restart_core(struct dbg_dwc3 *d, u64 now, bool end_xfers, u32 trigger, u32 cause)
{
    int ret;

    note(d, DWC3_EV_RESTART, trigger, cause, 0, d->stats.restarts + 1, 0);
    /* a controller that does not answer commands is not asked to end transfers one by one: the soft reset below ends them all */
    /* nor is an endpoint whose commands keep timing out: its CMDACT stays set */
    for (u32 e = 0; end_xfers && e <= BULK_PUSH; e++)
        if (d->ep[e].tmo_row < DWC3_CMD_FAIL_MAX)
            end_xfer(d, e);
    rmw(d, DWC3_DCTL, DWC3_DCTL_RUN_STOP, 0);
    if (!wait_halted(d))
        dbg_trace("dwc3: core did not halt after RUN_STOP clear");
    for (u32 e = 0; e <= BULK_PUSH; e++) {
        d->ep[e].started = d->ep[e].halted = d->ep[e].cmd_flagged = false;
        d->ep[e].tmo_row = 0;
    }
    unconfigure(d, DWC3_END_RESTART);
    d->stats.restarts++;
    d->connect_at = 0; /* the next CONNECTDONE starts the re-enumeration window again */
    d->pend_cause = 0; /* whatever was due is done by this */
    d->cmd_fail = 0;
    d->link_state = 0;
    ret = core_start(d, now);
    d->restart_pending = ret != 0;
    d->restart_at = now + (u64)RESTART_RETRY_MS * dbg_ticks_per_ms();
    if (ret)
        note(d, DWC3_EV_RESTART_FAIL, trigger, 0, 0, d->stats.restarts, (u32)ret);
    return ret;
}

int dwc3_restart_by(struct dbg_dwc3 *d, u64 now, u32 trigger)
{
    return restart_core(d, now, true, trigger, 0);
}

int dwc3_restart(struct dbg_dwc3 *d, u64 now)
{
    return dwc3_restart_by(d, now, DWC3_TRIG_MONITOR);
}

int dwc3_reconnect(struct dbg_dwc3 *d, u64 now, u32 resets_at_attach)
{
    return dwc3_reconnect_by(d, now, resets_at_attach, false);
}

int dwc3_reconnect_by(struct dbg_dwc3 *d, u64 now, u32 resets_at_attach, bool vdm)
{
    u32 verdict;
    int ret = 0;

    d->link_state = DWC3_DSTS_USBLNKST(rd(d, DWC3_DSTS));
    if (d->dark)
        verdict = DWC3_RECONN_DARK;
    else if (d->restart_pending)
        verdict = DWC3_RECONN_BUSY;
    else if (!vdm && dwc3_session_live(d->configured, d->link_state))
        verdict = DWC3_RECONN_LIVE;
    else if (d->stats.resets != resets_at_attach)
        verdict = DWC3_RECONN_RESET_SEEN;
    else {
        d->clear_susp = true;
        d->susp_was = false;
        ret = restart_core(d, now, d->cmd_fail < DWC3_CMD_FAIL_MAX, vdm ? DWC3_TRIG_VDM : DWC3_TRIG_REATTACH, 0);
        d->clear_susp = false;
        d->stats.reconnects++;
        verdict = ret ? DWC3_RECONN_FAILED : DWC3_RECONN_DONE;
    }
    note(d, DWC3_EV_RECONNECT, verdict, verdict == DWC3_RECONN_DONE || verdict == DWC3_RECONN_FAILED ? d->susp_was : 0, 0, d->stats.reconnects, (u32)ret);
    return (int)verdict;
}

int dwc3_recover(struct dbg_dwc3 *d, u64 now, u32 cause)
{
    if (d->restart_pending || cause == DWC3_RC_NONE || cause >= DWC3_RC_N) /* the core is down already: the retry in dwc3_watchdog is the recovery */
        return 0;
    d->stats.recoveries++;
    d->futile += cause == DWC3_RC_NO_DATA;
    d->rec_cause[(d->stats.recoveries - 1) % DWC3_REC_LOG] = cause;
    d->recover_at = now;
    dbg_trace("dwc3: recovering from %s (#%u): link %u ulst %u erratic %u evt_overflow %u cmd_timeouts %u events %u", dwc3_cause_name(cause),
              d->stats.recoveries, d->link_state, d->stats.ulst, d->stats.erratic, d->stats.evt_overflow, d->stats.cmd_timeouts, d->stats.events);
    return restart_core(d, now, d->cmd_fail < DWC3_CMD_FAIL_MAX, DWC3_TRIG_RECOVER, cause);
}

bool dwc3_recovery_take(struct dbg_dwc3 *d, u32 *cause, u32 *n)
{
    u32 total = d->stats.recoveries;

    if (d->rec_reported >= total)
        return false;
    if (total - d->rec_reported > DWC3_REC_LOG)
        d->rec_reported = total - DWC3_REC_LOG;
    *n = ++d->rec_reported;
    *cause = d->rec_cause[(*n - 1) % DWC3_REC_LOG];
    return true;
}

const char *dwc3_cause_name(u32 cause)
{
    static const char *const name[] = {
        [DWC3_RC_DISCONNECT] = "disconnect", [DWC3_RC_NO_DATA] = "no host data", [DWC3_RC_ENDPOINT] = "endpoint stall",
        [DWC3_RC_IN_STALL] = "bulk stall",   [DWC3_RC_PUSH_STALL] = "push stall",   [DWC3_RC_FROZEN] = "both directions frozen",
    };

    return cause > DWC3_RC_NONE && cause < DWC3_RC_N ? name[cause] : "?";
}

u32 dwc3_in_wait_ms(struct dbg_dwc3 *d, u64 now)
{
    in_reap(d, BULK_IN);
    if (!d->configured || !d->in.used)
        return 0;
    return elapsed(now, d->ep[BULK_IN].last_progress) / dbg_ticks_per_ms();
}

bool dwc3_link_quiet(const struct dbg_dwc3 *d)
{
    return link_is_quiet(d->link_state);
}

/* The handover of the machine to a new image: what dwc3_restart does up to the halt, then the device side is reset and its events are masked, so
 * nothing runs, nothing is DMA'd into the DMA window (the new image clears the DBG region) and the host sees the device gone. The link comes
 * back only through dbg_runtime_init (an aborted handover) or the new image's own bring-up. */
void dwc3_halt(struct dbg_dwc3 *d)
{
    u32 v;

    note(d, DWC3_EV_HALT, 0, 0, 0, 0, 0);
    for (u32 e = 0; e <= BULK_PUSH; e++)
        end_xfer(d, e);
    rmw(d, DWC3_DCTL, DWC3_DCTL_RUN_STOP, 0);
    if (!wait_halted(d))
        dbg_trace("dwc3: core did not halt (handover)");
    wr(d, DWC3_DEVTEN, 0);
    rmw(d, DWC3_DCTL, 0, DWC3_DCTL_CSFTRST);
    if (!wait_clear(d, DWC3_DCTL, DWC3_DCTL_CSFTRST, d->tun->cmd_wait_ms, &v))
        dbg_trace("dwc3: CSFTRST did not clear (handover)");
    for (u32 e = 0; e <= BULK_PUSH; e++)
        d->ep[e].started = d->ep[e].halted = d->ep[e].cmd_flagged = false;
    unconfigure(d, DWC3_END_HALT);
    d->restart_pending = false;
}

void dwc3_set_rx(struct dbg_dwc3 *d, dwc3_rx_fn fn, void *ctx)
{
    d->rx = fn;
    d->rx_ctx = ctx;
}

/* GEVNTCOUNT beyond the ring (watchdog 4): the hardware wrapped over events nobody read. They are
 * dropped, the read pointer goes where the hardware's is, and the completions are found by their
 * TRBs. */
static bool evt_overflow(struct dbg_dwc3 *d, u32 bytes)
{
    if (bytes <= DWC3_EVENT_BUFFERS_SIZE)
        return false;
    d->stats.evt_overflow++;
    note(d, DWC3_EV_LOST, 0, 0, 0, d->stats.evt_overflow, bytes);
    d->evt_pos = (d->evt_pos + bytes) % DWC3_EVENT_BUFFERS_SIZE;
    wr(d, DWC3_GEVNTCOUNT(0), bytes);
    out_reap(d);
    in_reap(d, BULK_IN);
    in_reap(d, BULK_PUSH);
    return true;
}

void dwc3_poll(struct dbg_dwc3 *d, u64 now)
{
    u32 bytes = rd(d, DWC3_GEVNTCOUNT(0)) & DWC3_GEVNTCOUNT_MASK;

#if DWC3_OUT_CHAIN
    if (d->configured && d->ep[BULK_OUT].started && d->ep[BULK_OUT].armed_chain)
        out_reap(d); /* the chain's TRBs come back without an event each */
#endif

    if (!bytes || evt_overflow(d, bytes))
        return;
    dma_sync((const void *)d->evt, DWC3_EVENT_BUFFERS_SIZE);
    dbg_dmb();
    for (u32 n = 0; n < bytes; n += DWC3_EVENT_SIZE) {
        u32 ev = d->evt[d->evt_pos / DWC3_EVENT_SIZE];

        d->evt_pos = (d->evt_pos + DWC3_EVENT_SIZE) % DWC3_EVENT_BUFFERS_SIZE;
        d->stats.events++;
        handle_event(d, ev, now);
    }
    wr(d, DWC3_GEVNTCOUNT(0), bytes);
}

/* Design decision (2026-11-06): beat Chrome's USB grab. If no SET_CONFIGURATION lands within 2 s of the last
 * connect and we have never configured, pulse RUN_STOP (re-enumerate), at most 5 times a boot. */
static void reenum_tick(struct dbg_dwc3 *d, u64 now)
{
    int ret;

    if (d->restart_pending || d->configured || d->reenum_done || d->reenum_tries >= 5 || !d->connect_at)
        return;
    if (now < d->connect_at + (u64)2000 * dbg_ticks_per_ms())
        return;
    d->reenum_tries++;
    dbg_trace("dwc3: re-enumerate %u/5 (no SET_CONFIGURATION in 2 s)", d->reenum_tries);
    ret = dwc3_restart_by(d, now, DWC3_TRIG_REENUM);
    if (ret) /* the bring-up stopped before RUN_STOP: dwc3_watchdog tries it again */
        dbg_trace("dwc3: re-enumerate %u/5 failed, %d", d->reenum_tries, ret);
}

#if DWC3_IN_KICK
/* The transfer is ended (the controller may still hold one the driver thinks idle), the TRBs written again from the slots and StartTransfer issued. A timeout of
 * EndTransfer leaves the endpoint flagged: dwc3_ep_recover takes over at the next pass. */
static void in_restart_hard(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];

    ep->cmd_flagged = true; /* end_xfer sends EndTransfer for a transfer that may run */
    if (end_xfer(d, phys_ep))
        return;
    ep->n_restart++;
    ep->start_fail = 0;
    in_restart(d, phys_ep);
}

/* Watchdog, started IN endpoint: data queued, the hardware owns the oldest TRB and nothing completed for DWC3_IN_KICK_MS: one UpdateTransfer (an error answer: the
 * transfer is ended and the ring started again); for EP 0x81 with the host seen sending since, another DWC3_IN_KICK_MS later the restart (dwc3_in_stage_due). */
static void in_kick_check(struct dbg_dwc3 *d, u32 phys_ep, u64 now)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    struct dbg_dwc3_inq *q = inq(d, phys_ep);
    bool head_hwo;
    int act, ret = 0;
    u32 mask;

    in_reap(d, phys_ep);
    if (!q->used || !ep->seen_at || ep->n_complete != ep->seen_n) {
        ep->seen_n = ep->n_complete;
        ep->seen_at = now;
        ep->kick_stage = 0;
        return;
    }
    dma_sync(&ep->ring[ep->deq], sizeof ep->ring[ep->deq]);
    head_hwo = ep->ring[ep->deq].ctrl & DWC3_TRB_CTRL_HWO;
    act = dwc3_in_stage_due(ep->started, q->used, head_hwo, elapsed(now, ep->seen_at) / dbg_ticks_per_ms(), ep->kick_stage,
                            phys_ep == BULK_IN && d->out_at > ep->last_progress);
    if (!act)
        return;
    mask = ring_hwo_mask(ep);
    ep->kick_stage = act;
    if (act == 1) {
        ep->n_kick++;
        ret = dwc3_depcmd(d, phys_ep, DWC3_DEPCMD_UPDATETRANSFER, 0, 0, 0);
        note(d, DWC3_EV_IN_KICK, phys_ep, ret ? DWC3_INK_UPDATE_FAILED : DWC3_INK_UPDATE, ep->last_status, ep->n_kick, mask);
        dbg_trace("dwc3: ep%u IN quiet %u ms, q %u hwo %x: UpdateTransfer %d (#%u)", phys_ep, DWC3_IN_KICK_MS, q->used, mask, ret, ep->n_kick);
        if (ret == DWC3_EIO) /* no transfer there: end what the controller may hold and start the ring again */
            in_restart_hard(d, phys_ep);
    } else {
        note(d, DWC3_EV_IN_KICK, phys_ep, DWC3_INK_QUIET_RESTART, ep->last_status, ep->n_restart + 1, mask);
        dbg_trace("dwc3: ep%u IN still quiet, q %u hwo %x: transfer ended and started again", phys_ep, q->used, mask);
        in_restart_hard(d, phys_ep);
    }
}

/* A transfer that is not started: StartTransfer, and when the controller answers it with an error DWC3_IN_START_FAILS times in a row it still holds a transfer the
 * driver lost track of: that one is ended first. */
static void in_start_watch(struct dbg_dwc3 *d, u32 phys_ep)
{
    struct dbg_dwc3_ep *ep = &d->ep[phys_ep];
    int ret = in_start(d, phys_ep);

    if (ret != DWC3_EIO) {
        ep->start_fail = 0;
        return;
    }
    if (++ep->start_fail < DWC3_IN_START_FAILS)
        return;
    note(d, DWC3_EV_IN_KICK, phys_ep, DWC3_INK_START_FAILED, ep->last_status, ep->n_restart + 1, ring_hwo_mask(ep));
    dbg_trace("dwc3: ep%u StartTransfer answered %u times with status %u: transfer ended and started again", phys_ep, ep->start_fail, ep->last_status);
    in_restart_hard(d, phys_ep);
}
#endif

/* An IN queue's share of watchdog item 2: a flagged endpoint is recovered, a transfer that is not
 * running is started, one that runs and moves nothing is kicked (DWC3_IN_KICK). */
static void in_watch(struct dbg_dwc3 *d, u32 phys_ep, u64 now)
{
    if (d->ep[phys_ep].cmd_flagged) {
        dwc3_ep_recover(d, phys_ep, now);
        return;
    }
#if DWC3_IN_KICK
    if (!d->ep[phys_ep].started)
        in_start_watch(d, phys_ep);
    else
        in_kick_check(d, phys_ep, now);
#else
    if (!d->ep[phys_ep].started)
        in_start(d, phys_ep);
#endif
}

#if DWC3_FROZEN_RECOVER
/* The inputs of dwc3_frozen_due from the driver's state. the rings are reaped first. */
static u32 frozen_check(struct dbg_dwc3 *d, u64 now)
{
    struct dwc3_frozen_in s = {.configured = d->configured,
                               .u0 = d->link_state == DWC3_LINK_STATE_U0,
                               .out_seen = d->out_at != 0,
                               .push_wedged = d->push_wedged,
                               .since_last_ms = d->frozen_at ? (u32)(elapsed(now, d->frozen_at) / dbg_ticks_per_ms()) : 0xffffffffu};
    u64 tpm = dbg_ticks_per_ms();

    if (!s.configured || !s.u0 || !s.out_seen)
        return 0;
    out_reap(d); /* a completion the events have not told about is not quiet */
    s.out_quiet_ms = elapsed(now, d->out_at) / tpm;
    s.out_hwo = ring_hwo_mask(&d->ep[BULK_OUT]);
    for (u32 i = 0; i < 2; i++) {
        u32 phys = i ? BULK_PUSH : BULK_IN;

        in_reap(d, phys);
        s.in_used[i] = inq(d, phys)->used;
        s.in_quiet_ms[i] = elapsed(now, d->ep[phys].last_progress) / tpm;
    }
    return dwc3_frozen_due(&s);
}

/* Saves what the controller looks like BEFORE the recovery restarts it, and tells the screen (DWC3_EV_FROZEN, struct dwc3_frozen). Registers read here are the
 * ones the driver reads elsewhere (GSTS in settle, DSTS, DEPCMD and GEVNTCOUNT in dwc3_diag_fill); the DART's two windows are the raw words dcp_probe.c's dart_regs
 * reads, through the guarded read, and nothing else of it. */
static void frozen_snapshot(struct dbg_dwc3 *d, u64 now, u32 why)
{
    static const u32 eps[3] = {BULK_OUT, BULK_IN, BULK_PUSH};
    struct dwc3_frozen f;
    u64 tpm = dbg_ticks_per_ms();

    memset(&f, 0, sizeof f);
    f.n = d->frozen_n;
    f.why = why;
    f.gsts = rd(d, DWC3_GSTS);
    f.dsts = rd(d, DWC3_DSTS);
    f.gevntcount = rd(d, DWC3_GEVNTCOUNT(0));
    for (u32 i = 0; i < 3; i++) {
        const struct dbg_dwc3_ep *ep = &d->ep[eps[i]];

        f.depcmd[i] = rd(d, DWC3_DEPCMD(eps[i]));
        f.hwo[i] = i ? ring_hwo_mask(ep) : out_hwo_mask(d);
        f.idle_ms[i] = i ? (ep->last_cmpl_at ? (u32)(elapsed(now, ep->last_cmpl_at) / tpm) : DWC3_DIAG_NEVER)
                         : (d->out_at ? (u32)(elapsed(now, d->out_at) / tpm) : DWC3_DIAG_NEVER);
    }
    f.used[0] = d->in.used;
    f.used[1] = d->push.used;
    if (d->dart_base) {
        u64 v;

        f.dart_ok = 1;
        for (u32 w = 0; w < DWC3_FROZEN_DART_WORDS && f.dart_ok; w++) {
            if (dbg_mmio_read(d->dart_base + 0x40 + 4 * w, 4, &v) != DBG_OK) {
                f.dart_ok = 0;
                break;
            }
            f.dart_err[w] = (u32)v;
            if (dbg_mmio_read(d->dart_base + 0x1100 + 4 * w, 4, &v) != DBG_OK)
                f.dart_ok = 0;
            else
                f.dart_win[w] = (u32)v;
        }
    }
    dwc3_frozen_publish(d->evlog, &f);
    note(d, DWC3_EV_FROZEN, why, 0, 0, d->frozen_n, f.hwo[0]);
    dbg_trace("dwc3: frozen both ways (why %u): GSTS %x DSTS %x GEVNTCOUNT %x DEPCMD %x/%x/%x HWO %x/%x/%x used %u/%u dart %s (#%u)", why, f.gsts, f.dsts,
              f.gevntcount, f.depcmd[0], f.depcmd[1], f.depcmd[2], f.hwo[0], f.hwo[1], f.hwo[2], f.used[0], f.used[1], f.dart_ok ? "read" : "not read",
              d->frozen_n);
}
#endif

/* Watchdog item 5: what makes the link start over, as a DWC3_RC_* cause, or 0. The state of the link is read here: a suspended host stops the clocks.
 *  - a recovery due since a DISCONN (link_lost);
 *  - DWC3_CMD_FAIL_MAX endpoint commands timed out in a row: the controller does not answer commands, and a soft reset is what it takes;
 *  - a host that has sent requests before configured the device again and has sent none for DWC3_NO_DATA_MS: the session after a drop is dead on arrival,
 *    which is what the observed port resets looked like (nodes back, the monitor silent). At most DWC3_NO_DATA_TRIES in a row;
 *  - the oldest reply on EP 0x81 unread for DWC3_IN_STALL_MS although the host has sent a request since it was queued: the host is there, and the IN
 *    path is not. A host that sends nothing and reads nothing is idle, not faulty (wd test host_not_reading_is_not_fault); EP 0x82 is not judged here
 *    (a console nobody reads leaves a frame in flight for ever), the TADFU target judges its own pushes (dbg_sideload_wedged).
 * Not within DWC3_RECOVER_HOLDOFF_MS of the last recovery. */
/* Milliseconds since then, 0xffffffff for then == 0 (never) and for anything longer. */
static inline u32 since_ms(u64 now, u64 then)
{
    u64 ms = elapsed(now, then) / dbg_ticks_per_ms();

    return !then || ms > 0xffffffffu ? 0xffffffffu : (u32)ms;
}

/* The longest run of timed-out commands of any endpoint. */
static u32 ep_tmo_row(const struct dbg_dwc3 *d)
{
    u32 m = 0;

    for (u32 e = 0; e <= BULK_PUSH; e++)
        if (d->ep[e].tmo_row > m)
            m = d->ep[e].tmo_row;
    return m;
}

static u32 link_fault(struct dbg_dwc3 *d, u64 now)
{
    struct dbg_dwc3_ep *in = &d->ep[BULK_IN];

    d->link_state = DWC3_DSTS_USBLNKST(rd(d, DWC3_DSTS));
    if (d->pend_cause && now >= d->pend_at)
        return d->pend_cause;
    if (d->stats.recoveries && elapsed(now, d->recover_at) < (u64)DWC3_RECOVER_HOLDOFF_MS * dbg_ticks_per_ms())
        return 0;
    if (link_is_quiet(d->link_state)) {
        d->cfg_at = now; /* the time a suspended host keeps does not count against it */
        return 0;
    }
#if DWC3_FROZEN_RECOVER
    if (d->configured) {
        d->frozen_why = frozen_check(d, now);
        if (d->frozen_why)
            return DWC3_RC_FROZEN;
    }
#endif
    if (d->cmd_fail >= DWC3_CMD_FAIL_MAX || ep_tmo_row(d) >= DWC3_CMD_FAIL_MAX)
        return DWC3_RC_ENDPOINT;
    if (d->configured && d->host_talked && !d->out_at && d->futile < DWC3_NO_DATA_TRIES &&
        elapsed(now, d->cfg_at) >= (u64)DWC3_NO_DATA_MS * dbg_ticks_per_ms())
        return DWC3_RC_NO_DATA;
    if (d->configured) {
        in_reap(d, BULK_IN);
        if (d->in.used && d->out_at > in->last_progress &&
            elapsed(now, in->last_progress) >= (u64)DWC3_IN_STALL_MS * dbg_ticks_per_ms())
            return DWC3_RC_IN_STALL;
    }
    return 0;
}

void dwc3_watchdog(struct dbg_dwc3 *d, u64 now)
{
    struct dbg_dwc3_ep *out = &d->ep[BULK_OUT];
    bool ep0_stuck;
    u32 cause;

    /* a restart that failed left the link down, configured or not: nothing else here means anything */
    if (d->restart_pending) {
        if (now >= d->restart_at && dwc3_restart_by(d, now, DWC3_TRIG_RETRY))
            dbg_trace("dwc3: restart retry failed");
        return;
    }
    reenum_tick(d, now);
    cause = link_fault(d, now);
#if DWC3_FROZEN_RECOVER
    if (cause == DWC3_RC_FROZEN) { /* its own switch: acts with DBG_USB_AUTORECOVER 0; the snapshot comes before the restart that would wipe the evidence */
        d->frozen_n++;
        d->frozen_at = now;
        frozen_snapshot(d, now, d->frozen_why);
        dwc3_recover(d, now, cause);
        return;
    }
#endif
#if DWC3_WEDGE_RECOVER
    /* its own switch like the frozen one: a command register that never clears is cured by the soft reset only, and retrying EndTransfer forever is not a recovery */
    if (cause == DWC3_RC_ENDPOINT && !DBG_USB_AUTORECOVER &&
        dwc3_wedge_due(d->cmd_fail, ep_tmo_row(d), since_ms(now, d->wedge_at))) {
        d->wedge_n++;
        d->wedge_at = now;
        dbg_trace("dwc3: endpoint commands time out in a row (controller %u, endpoint %u): soft reset (#%u)", d->cmd_fail, ep_tmo_row(d), d->wedge_n);
        dwc3_recover(d, now, cause);
        return;
    }
#endif
    if (cause && DBG_USB_AUTORECOVER) { /* the whole link starts over, the endpoint work below is moot */
        dwc3_recover(d, now, cause);
        return;
    }
    /* the stage may have been stamped after the caller read now */
    ep0_stuck = d->ep0_state != EP0_SETUP && now > d->ep[0].last_progress &&
                now - d->ep[0].last_progress > (u64)d->tun->ep0_stuck_ms * dbg_ticks_per_ms();

    evt_overflow(d, rd(d, DWC3_GEVNTCOUNT(0)) & DWC3_GEVNTCOUNT_MASK);
    /* a SETUP that could not be armed flags EP0 as well */
    if (ep0_stuck || d->ep[0].cmd_flagged || d->ep[1].cmd_flagged)
        ep0_recover(d, now);
    if (!d->configured)
        return;

    /* 2: a flagged endpoint is recovered. 1: the OUT TRBs are returned whether or not their events
     * arrived, so the ring does not run dry; and a transfer that is not running is started. */
    if (out->cmd_flagged) {
        dwc3_ep_recover(d, BULK_OUT, now);
    } else {
        out_reap(d);
        if (!out->started)
            arm_out_ring(d);
#if DWC3_OUT_UPDXFER
        else if (DWC3_OUT_KICK)
            out_kick_check(d, now);
#endif
    }
    in_watch(d, BULK_IN, now);
    in_watch(d, BULK_PUSH, now);
}
