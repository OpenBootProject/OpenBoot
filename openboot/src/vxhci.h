/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The virtual xHCI controller model: a pure register file (no MMIO, no globals, no printf), so the host tests drive it.
 * The caller holds vx_lock around every call. Guest memory is reached only through struct vxhci_mem, which the caller bounds
 * to the guest's RAM (vxhci_ipa_ok); a refused access sets USBSTS.HCE and stops every ring until HCRST.
 */

#ifndef VXHCI_H
#define VXHCI_H

#include "types.h"
#include "vinput_page.h"
#include "vxhci_regs.h"

struct vxhci_mem {
    void *ctx;
    bool (*rd)(void *ctx, u64 ipa, void *dst, u32 len);
    bool (*wr)(void *ctx, u64 ipa, const void *src, u32 len);
};

/* base/size: the guest's RAM; the access [ipa, ipa + len) must lie inside it, with no wrap */
static inline bool vxhci_ipa_ok(u64 base, u64 size, u64 ipa, u64 len)
{
    return len >= 1 && ipa >= base && ipa - base < size && len <= size - (ipa - base);
}

struct vxhci_trb {
    u64 param;
    u32 status, ctrl;
};

struct vxhci_ep { /* the model's view of one endpoint (xHCI 6.2.3) */
    u8 state, type;
    u16 mps;
    u64 deq; /* TR dequeue pointer, 16-byte aligned */
    u8 dcs;
    bool seen; /* the TRB at deq was read and is waiting (an IN TRB with no report yet) */
};

struct vusb_dev;
struct vmsc;

struct vx_slot { /* one device slot (xHCI 4.5.3): `port` is the root port it was addressed on (1: the keyboard, 2: vMSC), 0 before Address Device */
    bool on;
    u8 state, addr, port;
    u64 dev_ctx;
    struct vxhci_ep ep[32]; /* DCI-indexed */
};

struct vxhci {
    struct vxhci_mem mem;
    struct vusb_dev *dev;   /* the keyboard on port 1; NULL: port 1 stays empty */
    struct vmsc *msc;       /* vMSC on port 2; NULL: port 2 stays empty */
    struct vinput_page *pg;
    u64 t0_us;      /* init time: the milestones count ms from here */
    u64 run_us;     /* time of the last RS 0->1 */
    u32 usbcmd, usbsts, dnctrl, config;
    u32 dcbaap[2];
    u32 iman, imod, erstsz;
    u32 erstba[2], erdp[2];
    u32 usblegsup, usblegctlsts;
    u32 mf_frozen;  /* MFINDEX while halted */
    u64 now_us;     /* the time of the current call, for the milestones */
    u32 portsc[VX_PORTS];
    bool hce;
    /* command ring */
    u64 cr_deq;
    u8 cr_ccs;
    bool crr, cr_wait, crs_pending; /* running; waiting for event room; a Command Ring Stopped event owed */
    /* event ring (one segment) */
    u64 er_seg;
    u32 er_size, er_enq;
    u8 er_pcs;
    bool xfer_wait;                 /* a transfer waited for event room: any ERDP write retries every running endpoint */
    u8 psc_pending;                 /* Port Status Change events owed, bit n for port n + 1 */
    bool ehb_clr;                   /* ERDP.EHB written 1, applied by either dword */
    struct vx_slot slot[VX_SLOTS]; /* slot id n is slot[n - 1] */
    u8 site;        /* the refusal site (VXS_*) of the command being run, for the trace */
    u8 xbuf[512];   /* the data of one EP0 control transfer or one bulk-OUT packet: OUT data in, IN data out */
};

/* Puts vMSC on port 2 (connected, high speed). Call after vxhci_init and before the guest starts the controller: HCRST re-reads it.
 * The caller owns m and serialises with vx_lock like every other call. NULL takes it off again. */
void vxhci_attach_msc(struct vxhci *x, struct vmsc *m);
void vxhci_init(struct vxhci *x, const struct vxhci_mem *mem, struct vusb_dev *dev, struct vinput_page *pg, u64 now_us);
u64 vxhci_read(struct vxhci *x, u32 off, u32 size, u64 now_us);             /* size 1, 2, 4, 8; naturally aligned */
void vxhci_write(struct vxhci *x, u32 off, u32 size, u64 val, u64 now_us);   /* size 4, 8; others counted, ignored */
/* A guest write to the vGIC distributor (offset into the GICD window): sets the irq_enable milestone when it sets this
 * controller's ISENABLER bit with a 4 or 8 byte store. */
void vxhci_gicd_write(struct vxhci *x, u32 off, u32 size, u64 val, u64 now_us);
/* Completes the waiting interrupt-IN TRB of every running endpoint whose device has a report, and nothing else. now_us is the
 * caller's clock; the caller holds vx_lock (the glue takes it with vx_trylock). */
void vxhci_pump(struct vxhci *x, u64 now_us);
bool vxhci_irq(const struct vxhci *x);                                       /* USBCMD.INTE && IMAN.IE && IMAN.IP */

#endif
