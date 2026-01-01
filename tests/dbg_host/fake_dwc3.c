// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"

struct fake_dwc3 fdw;

#define MAX_RING_HOPS 4096 /* a walk along a ring gives up after this many TRBs */

/* Per-endpoint and event ring state the tests do not need to see. */
static struct {
    int pre_seen[DWC3_ENDPOINTS_NUM];  /* busy reads served on an endpoint before the driver wrote */
    int post_left[DWC3_ENDPOINTS_NUM]; /* busy reads left after its last DEPCMD write; <0 = forever */
    int csftrst_reads;                 /* reads of DCTL left with CSFTRST still set */
    u32 evt_wr;                        /* byte offset of the next event written */
    struct {
        bool active;                   /* StartXfer done, no EndXfer or LST since */
        u64 trb;                       /* IOVA of the TRB the core fetches next */
    } xfer[DWC3_ENDPOINTS_NUM];
    u32 events_en[DWC3_ENDPOINTS_NUM]; /* PAR1 of the last SETEPCONFIG: which endpoint events are enabled */
    bool halted[DWC3_ENDPOINTS_NUM];   /* SetStall without a ClearStall (or, on EP0, a SETUP) since */
    bool plugged;                      /* the cable is in */
    bool bus_reset;                    /* the host has reset the bus since power-on or the last replug */
    struct dbg_dwc3 *drv;
    u8 *dma;
    u64 iova;
    u32 dma_size;
} st;

/* The host address of len bytes at iova. An address outside the window is a driver bug that no
 * test can go on after. */
static void *iova_to_host(u64 iova, u32 len)
{
    if (iova - st.iova > st.dma_size || len > st.dma_size - (iova - st.iova)) {
        fprintf(stderr, "fake_dwc3: IOVA 0x%llx + %u is outside the DMA window\n", (unsigned long long)iova, len);
        exit(2);
    }
    return st.dma + (iova - st.iova);
}

static struct dwc3_trb *trb_at(u64 iova)
{
    return iova_to_host(iova, sizeof(struct dwc3_trb));
}

static u64 trb_addr(const struct dwc3_trb *t)
{
    return (u64)t->bph << 32 | t->bpl;
}

static u32 trb_type(const struct dwc3_trb *t)
{
    return t->ctrl & DWC3_TRB_CTRL_TRBCTL(0x3f);
}

/* The physical endpoint of a USB endpoint address. */
static int phys_ep(u8 addr)
{
    return (addr & 0xf) << 1 | addr >> 7;
}

/* The endpoint whose DEPCMD register is at off, or -1. */
static int depcmd_ep(u64 off)
{
    if (off < DWC3_DEPCMD(0) || (off - DWC3_DEPCMD(0)) % 0x10 || (off - DWC3_DEPCMD(0)) / 0x10 >= DWC3_ENDPOINTS_NUM)
        return -1;
    return (off - DWC3_DEPCMD(0)) / 0x10;
}

static bool pre_busy(int ep)
{
    return (fdw.stuck_ep == ep || fdw.stuck_ep < 0) &&
           (fdw.cmdact_reads < 0 || st.pre_seen[ep] < fdw.cmdact_reads);
}

static u32 mmio_rd(u64 off)
{
    int ep = depcmd_ep(off);
    u32 v = fdw.regs[off / 4];

    fake_now += fdw.tick_per_read;
    if (off == DWC3_DCTL && (v & DWC3_DCTL_CSFTRST)) {
        if (st.csftrst_reads > 0)
            st.csftrst_reads--;
        else if (!fdw.csftrst_stuck)
            v = fdw.regs[off / 4] = v & ~DWC3_DCTL_CSFTRST;
    } else if (ep >= 0) {
        if (pre_busy(ep)) {
            st.pre_seen[ep]++;
            v |= DWC3_DEPCMD_CMDACT;
        } else if (st.post_left[ep]) {
            if (st.post_left[ep] > 0)
                st.post_left[ep]--;
            v |= DWC3_DEPCMD_CMDACT;
        }
    }
    return v;
}

static void dctl_write(u32 v)
{
    u32 old = fdw.regs[DWC3_DCTL / 4];

    if ((old & DWC3_DCTL_RUN_STOP) && !(v & DWC3_DCTL_RUN_STOP) && !fdw.run_stop_clear_allowed)
        dbg_check(0, __FILE__, __LINE__, "DCTL write cleared RUN_STOP");
    if (!(old & DWC3_DCTL_RUN_STOP) && (v & DWC3_DCTL_RUN_STOP))
        fdw.run_stop_sets++;
    /* DEVCTRLHLT is set while the core is stopped, clear while it runs */
    if (v & DWC3_DCTL_RUN_STOP)
        fdw.regs[DWC3_DSTS / 4] &= ~DWC3_DSTS_DEVCTRLHLT;
    else if (!fdw.halt_stuck)
        fdw.regs[DWC3_DSTS / 4] |= DWC3_DSTS_DEVCTRLHLT;
    if (v & DWC3_DCTL_CSFTRST) { /* the soft reset empties the event ring and every endpoint */
        st.csftrst_reads = 3;
        st.evt_wr = 0;
        fdw.regs[DWC3_GEVNTCOUNT(0) / 4] = 0;
        memset(st.xfer, 0, sizeof st.xfer);
        memset(st.events_en, 0, sizeof st.events_en);
        memset(st.halted, 0, sizeof st.halted);
    }
    fdw.regs[DWC3_DCTL / 4] = v;
}

/* The core takes the first TRB of a transfer. It is read when the host acts, not now: the command-layer
 * tests start transfers at address 0. A first TRB inside the window that hardware does not own is counted. */
static void start_xfer(int ep, u64 trb)
{
    st.xfer[ep].active = true;
    st.xfer[ep].trb = trb;
    if (trb - st.iova <= st.dma_size - sizeof(struct dwc3_trb) && !(trb_at(trb)->ctrl & DWC3_TRB_CTRL_HWO))
        fdw.startxfer_unowned++;
}

/* Completes the command at once as far as the register goes, and keeps CMDACT up for the reads
 * the test asked for. StartXfer answers with the resource index ep + 1, or status 1. */
static void depcmd_write(int ep, u32 v)
{
    u32 done = v & ~DWC3_DEPCMD_CMDACT;

    if (pre_busy(ep) || st.post_left[ep])
        fdw.depcmd_while_cmdact++;
    fdw.t_depcmd_write = fake_now;
    if (fdw.ncmd < 256) {
        fdw.cmdlog[fdw.ncmd][0] = ep;
        fdw.cmdlog[fdw.ncmd][1] = v;
        fdw.cmdlog[fdw.ncmd][2] = fdw.regs[DWC3_DEPCMDPAR0(ep) / 4];
        fdw.cmdlog[fdw.ncmd][3] = fdw.regs[DWC3_DEPCMDPAR1(ep) / 4];
    }
    fdw.ncmd++;
    switch (v & 0xf) {
    case DWC3_DEPCMD_STARTTRANSFER & 0xf:
        done &= ~(0xf000u | DWC3_DEPCMD_PARAM(0x7f));
        done |= fdw.startxfer_fail ? 1 << 12 : DWC3_DEPCMD_PARAM(ep + 1);
        if (!fdw.startxfer_fail)
            start_xfer(ep, (u64)fdw.regs[DWC3_DEPCMDPAR0(ep) / 4] << 32 | fdw.regs[DWC3_DEPCMDPAR1(ep) / 4]);
        break;
    case DWC3_DEPCMD_ENDTRANSFER & 0xf:
        fdw.endxfer_halted += !(fdw.regs[DWC3_DCTL / 4] & DWC3_DCTL_RUN_STOP);
        st.xfer[ep].active = false;
        break;
    case DWC3_DEPCMD_SETEPCONFIG & 0xf:
        st.events_en[ep] = fdw.regs[DWC3_DEPCMDPAR1(ep) / 4];
        break;
    case DWC3_DEPCMD_SETSTALL & 0xf:
        st.halted[ep] = true;
        break;
    case DWC3_DEPCMD_CLEARSTALL & 0xf:
        st.halted[ep] = false;
        break;
    }
    fdw.regs[DWC3_DEPCMD(ep) / 4] = done;
    st.post_left[ep] = fdw.post_cmdact_reads;
}

static void mmio_wr(u64 off, u32 v)
{
    int ep = depcmd_ep(off);

    if (off == DWC3_DCTL)
        dctl_write(v);
    else if (off == DWC3_DGCMD)
        fdw.regs[off / 4] = v & ~DWC3_DGCMD_CMDACT;
    else if (off == DWC3_GEVNTCOUNT(0))
        fdw.regs[off / 4] -= v;
    else if (ep >= 0)
        depcmd_write(ep, v);
    else
        fdw.regs[off / 4] = v;
}

void fake_dwc3_reset(void *dma, u64 iova_base, u32 dma_size)
{
    static bool mapped;

    if (!mapped) {
        fake_mem_mmio(FAKE_DWC3_BASE, sizeof fdw.regs, mmio_rd, mmio_wr);
        mapped = true;
    }
    memset(&fdw, 0, sizeof fdw);
    memset(&st, 0, sizeof st);
    fdw.post_cmdact_reads = 1;
    fdw.stuck_ep = -1;
    fdw.tick_per_read = 10;
    fdw.regs[DWC3_GSNPSID / 4] = 0x33310000;
    fdw.regs[DWC3_DSTS / 4] = DWC3_DSTS_DEVCTRLHLT; /* powered on and stopped */
    st.plugged = true;
    st.dma = dma;
    st.iova = iova_base;
    st.dma_size = dma_size;
}

void fake_dwc3_push_event(u32 ev)
{
    u64 iova = fdw.regs[DWC3_GEVNTADRLO(0) / 4] | (u64)fdw.regs[DWC3_GEVNTADRHI(0) / 4] << 32;
    u32 size = fdw.regs[DWC3_GEVNTSIZ(0) / 4] & 0xffff;

    CHECK(size && fdw.regs[DWC3_GEVNTCOUNT(0) / 4] + DWC3_EVENT_SIZE <= size);
    *(u32 *)iova_to_host(iova + st.evt_wr, DWC3_EVENT_SIZE) = ev;
    st.evt_wr = (st.evt_wr + DWC3_EVENT_SIZE) % size;
    fdw.regs[DWC3_GEVNTCOUNT(0) / 4] += DWC3_EVENT_SIZE;
}

void fake_dwc3_drive(struct dbg_dwc3 *d, u32 polls)
{
    while (polls--)
        dwc3_poll(d, fake_now);
}

void fake_dwc3_attach(struct dbg_dwc3 *d)
{
    st.drv = d;
}

/* A device event, if DEVTEN enables it. */
static void dev_event(u32 type)
{
    if (fdw.regs[DWC3_DEVTEN / 4] & (1u << type))
        fake_dwc3_push_event(1 | type << 8);
}

/* An endpoint event, if the endpoint's SETEPCONFIG enabled that kind. */
static void dep_event(int ep, u32 event, u32 status)
{
    u32 enable = event == DWC3_DEPEVT_XFERCOMPLETE   ? DWC3_DEPCFG_XFER_COMPLETE_EN
                 : event == DWC3_DEPEVT_XFERINPROGRESS ? DWC3_DEPCFG_XFER_IN_PROGRESS_EN
                                                       : DWC3_DEPCFG_XFER_NOT_READY_EN;

    if (st.events_en[ep] & enable)
        fake_dwc3_push_event(ep << 1 | event << 6 | status << 12);
}

void fake_dwc3_bus_reset(void)
{
    st.plugged = st.bus_reset = true;
    dev_event(DWC3_DEVT_USBRST);
    dev_event(DWC3_DEVT_CONNECTDONE);
}

void fake_dwc3_disconnect(void)
{
    st.plugged = st.bus_reset = false;
    dev_event(DWC3_DEVT_DISCONN);
}

/* The TRB the core fetches next on ep, a link TRB followed; NULL if there is no transfer or the TRB is
 * not owned by hardware. */
static struct dwc3_trb *next_trb(int ep)
{
    for (int hops = 0; st.xfer[ep].active && hops < 2; hops++) {
        struct dwc3_trb *t = trb_at(st.xfer[ep].trb);

        if (!(t->ctrl & DWC3_TRB_CTRL_HWO))
            return NULL;
        if (trb_type(t) != DWC3_TRBCTL_LINK_TRB)
            return t;
        st.xfer[ep].trb = trb_addr(t);
    }
    CHECK(!st.xfer[ep].active); /* two link TRBs in a row */
    return NULL;
}

u32 fake_dwc3_armed(u8 addr)
{
    int ep = phys_ep(addr);
    u64 at = st.xfer[ep].trb;
    u32 n = 0;

    for (int hops = 0; st.xfer[ep].active && hops < MAX_RING_HOPS; hops++) {
        const struct dwc3_trb *t = trb_at(at);

        if (!(t->ctrl & DWC3_TRB_CTRL_HWO))
            break;
        if (trb_type(t) == DWC3_TRBCTL_LINK_TRB) {
            at = trb_addr(t);
        } else {
            n++;
            if (t->ctrl & DWC3_TRB_CTRL_LST) /* the transfer ends here */
                break;
            at += sizeof *t;
        }
        if (at == st.xfer[ep].trb) /* all the way round a ring */
            break;
    }
    return n;
}

/* The core is done with t: residue into the size word (TRBSTS OK), HWO clear, the pointer on, and the
 * event the control word asks for. LST ends the transfer. */
static void trb_done(int ep, struct dwc3_trb *t, u32 residue)
{
    u32 ctrl = t->ctrl;

    t->size = residue;
    t->ctrl = ctrl & ~DWC3_TRB_CTRL_HWO;
    st.xfer[ep].trb += sizeof *t;
    if (ctrl & DWC3_TRB_CTRL_LST)
        st.xfer[ep].active = false;
    if (ctrl & (DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST)) /* a last TRB raises XferComplete with or without IOC (the m1n1 gadget's TRBs have none) */
        dep_event(ep, ctrl & DWC3_TRB_CTRL_LST ? DWC3_DEPEVT_XFERCOMPLETE : DWC3_DEPEVT_XFERINPROGRESS,
                  (residue ? DEPEVT_STATUS_SHORT : 0) | DEPEVT_STATUS_IOC |
                      (ctrl & DWC3_TRB_CTRL_LST ? DEPEVT_STATUS_LST : 0));
}

static u32 out_to_device(int ep, const void *data, u32 len)
{
    u32 sent = 0;
    struct dwc3_trb *t;

    if (st.halted[ep])
        return 0;
    do {
        t = next_trb(ep);
        if (!t)
            break;
        u32 room = DWC3_TRB_SIZE_LENGTH(t->size), n = len - sent < room ? len - sent : room;

        if (n)
            memcpy(iova_to_host(trb_addr(t), n), (const u8 *)data + sent, n);
        sent += n;
        trb_done(ep, t, room - n);
    } while (sent < len);
    return sent;
}

static u32 in_from_device(int ep, void *buf, u32 max, u32 *zlps)
{
    u32 got = 0, z = 0;
    struct dwc3_trb *t;

    while (!st.halted[ep] && (t = next_trb(ep)) && DWC3_TRB_SIZE_LENGTH(t->size) <= max - got) {
        u32 len = DWC3_TRB_SIZE_LENGTH(t->size);

        if (len)
            memcpy((u8 *)buf + got, iova_to_host(trb_addr(t), len), len);
        got += len;
        z += !len;
        trb_done(ep, t, 0);
    }
    if (zlps)
        *zlps = z;
    return got;
}

u32 fake_dwc3_host_out(u8 addr, const void *data, u32 len)
{
    CHECK(!(addr & 0x80));
    return st.plugged ? out_to_device(phys_ep(addr), data, len) : 0;
}

u32 fake_dwc3_host_in(u8 addr, void *buf, u32 max, u32 *zlps)
{
    CHECK(addr & 0x80);
    if (!st.plugged) {
        if (zlps)
            *zlps = 0;
        return 0;
    }
    return in_from_device(phys_ep(addr), buf, max, zlps);
}

/* The driver polls until a poll finds no event and issues no command. */
static void settle(void)
{
    for (int i = 0; i < 16; i++) {
        int ncmd = fdw.ncmd;

        dwc3_poll(st.drv, fake_now);
        if (!fdw.regs[DWC3_GEVNTCOUNT(0) / 4] && fdw.ncmd == ncmd)
            return;
    }
    CHECK(!"the driver kept issuing commands for 16 polls");
}

static bool ctrl_stalled(void)
{
    return st.halted[0] || st.halted[1];
}

/* The core is ready for a control stage on dep: the driver started it, or it answers XferNotReady. False
 * if the driver stalled EP0 on the way. */
static bool stage_ready(int dep, u32 stage)
{
    if (!ctrl_stalled() && !next_trb(dep)) {
        dep_event(dep, DWC3_DEPEVT_XFERNOTREADY, stage);
        settle();
    }
    if (ctrl_stalled())
        return false;
    CHECK(next_trb(dep) != NULL); /* else the host would NAK for ever */
    return next_trb(dep) != NULL;
}

int fake_dwc3_setup(const u8 setup[8], u8 *in_data, u32 in_max)
{
    bool in = setup[0] & 0x80;
    u32 wlen = setup[6] | setup[7] << 8, got = 0;
    struct dwc3_trb *t;
    int sdep;

    CHECK(st.drv != NULL);
    if (!st.drv || !st.plugged)
        return -1;
    if (!st.bus_reset) {
        fake_dwc3_bus_reset();
        settle();
    }

    /* SETUP stage: into the SETUP TRB of EP0 OUT; a SETUP clears a stall */
    st.halted[0] = st.halted[1] = false;
    t = next_trb(0);
    CHECK(t && trb_type(t) == DWC3_TRBCTL_CONTROL_SETUP && DWC3_TRB_SIZE_LENGTH(t->size) >= 8);
    if (!t)
        return -1;
    memcpy(iova_to_host(trb_addr(t), 8), setup, 8);
    trb_done(0, t, DWC3_TRB_SIZE_LENGTH(t->size) - 8);
    settle();
    if (ctrl_stalled())
        return -1;

    if (wlen && !in) {
        /* OUT data stage: the host's data waits for XferNotReady(data), only then does the driver arm the TRB */
        CHECK(!next_trb(0));
        dep_event(0, DWC3_DEPEVT_XFERNOTREADY, DEPEVT_STATUS_CONTROL_DATA);
        settle();
        if (ctrl_stalled())
            return -1;
        CHECK(next_trb(0) != NULL);
        if (!next_trb(0))
            return -1;
        CHECK(trb_type(next_trb(0)) == DWC3_TRBCTL_CONTROL_DATA);
        out_to_device(0, in_data, wlen < in_max ? wlen : in_max);
        settle();
    } else if (wlen) {
        if (!stage_ready(1, DEPEVT_STATUS_CONTROL_DATA))
            return -1;
        got = in_from_device(1, in_data, wlen < in_max ? wlen : in_max, NULL);
        CHECK(next_trb(1) == NULL); /* a data TRB longer than the host asked for */
        settle();
    }

    /* STATUS stage: the other way from the data, IN if there was none */
    sdep = wlen && in ? 0 : 1;
    if (!stage_ready(sdep, DEPEVT_STATUS_CONTROL_STATUS))
        return -1;
    t = next_trb(sdep);
    CHECK(trb_type(t) == (wlen ? DWC3_TRBCTL_CONTROL_STATUS3 : DWC3_TRBCTL_CONTROL_STATUS2) &&
          !DWC3_TRB_SIZE_LENGTH(t->size));
    trb_done(sdep, t, 0);
    settle();
    return ctrl_stalled() ? -1 : (int)got;
}
