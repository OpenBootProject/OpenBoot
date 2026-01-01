// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* A host "guest driver" for the virtual xHCI: 1 MiB of fake guest RAM at IPA 0x10110000000, the register sequence a driver uses to
 * start the controller, a command ring and an event ring it consumes. */
#ifndef FAKE_XHCI_DRV_H
#define FAKE_XHCI_DRV_H

#include "vusb_dev.h"
#include "vxhci.h"

#define FDRV_IPA 0x10110000000ULL
#define FDRV_LEN 0x100000u
/* where the driver puts things inside the RAM */
#define FDRV_CR     0x0000u  /* command ring, FDRV_CR_TRBS TRBs */
#define FDRV_ERST   0x2000u
#define FDRV_DCBAA  0x3000u
#define FDRV_IN     0x4000u  /* input context */
#define FDRV_OUT    0x5000u  /* output context */
#define FDRV_MISC   0x6000u
#define FDRV_TR     0x7000u  /* the endpoint transfer rings */
#define FDRV_ER     0x10000u /* event ring */
#define FDRV_CR_TRBS 64
#define FDRV_BUF    0x20000u /* EP0 control data buffer */
#define FDRV_REP    0x30000u /* interrupt-IN buffers, 64 bytes per ring slot */
#define FDRV_IN_TRB 64       /* interrupt-IN ring slots; the last is the Link back; the ring is at FDRV_TR + 0x3000 (DCI 3) */

struct fdrv {
    struct vxhci *x;
    struct vxhci_mem mem;
    u8 *ram;
    u64 ipa;
    u32 len;
    u64 now_us;
    u64 cr, er, erst, dcbaa, in_ctx, out_ctx;
    u32 cr_idx, er_idx, er_trbs, cr_trbs;
    u8 cr_cyc, er_cyc;
    /* what the model did to guest memory */
    u32 rd_n, wr_n, bad_n, erst_reads;
    /* the transfer rings: EP0 at FDRV_TR (never wraps), the interrupt-IN ring of DCI 3 */
    u64 ep0_tr, in_tr;
    u32 ep0_idx, in_idx;
    u8 ep0_cyc, in_cyc;
    struct vxhci_trb ev[16]; /* the Transfer Events of the last fdrv_ctrl */
    u32 nev;
    bool win; /* fdrv_ctrl builds the TD as Windows usbxhci does: Data(CH), Event Data(CH, IOC), Status(CH), Event Data(IOC) */
};

void fdrv_init(struct fdrv *d, struct vxhci *x, struct vusb_dev *dev, struct vinput_page *pg, u32 er_trbs);
bool fdrv_start(struct fdrv *d);   /* HCRST, MaxSlotsEn 1, DCBAAP, CRCR, ERSTSZ, ERDP, ERSTBA (two dwords, low first), IMAN.IE, USBCMD RS|INTE */
void fdrv_post(struct fdrv *d, u32 type, u64 param, u32 ctrl);               /* a command TRB at the enqueue point, no doorbell */
void fdrv_db0(struct fdrv *d);
u32  fdrv_cmd(struct fdrv *d, u32 type, u64 param, u32 ctrl, u32 *slot);   /* posts, rings DB0, takes the completion: its code, 0 = none */
u32  fdrv_events(struct fdrv *d, struct vxhci_trb *out, u32 max);           /* takes events, advances ERDP with EHB */
void fdrv_port_reset(struct fdrv *d);
/* Setup/Data/Status on EP0, doorbell 1 target 1. The Data TRB gets trb_flags (ISP, IOC), the Status IOC. Returns the first
 * non-Success code of the TD's Transfer Events (Short Packet 13 included) else the Status event's code; 0 = no event.
 * *len: the OUT length in, the bytes transferred out (an IN transfer's data goes to buf). */
u32  fdrv_ctrl(struct fdrv *d, const struct vusb_setup *s, u8 *buf, u32 *len, u32 trb_flags);
bool fdrv_enumerate(struct fdrv *d);       /* the host sequence of enumerate_like_windows */
void fdrv_ep0_post(struct fdrv *d, u32 type, u64 param, u32 status, u32 ctrl);   /* one TRB at the EP0 enqueue point, no doorbell */
void fdrv_db1(struct fdrv *d, u32 target);
void fdrv_in_put(struct fdrv *d, u32 n, u32 len, u32 flags);   /* n Normal TRBs on DCI 3, no doorbell; the cycle bit is stored last */
void fdrv_in_raw(struct fdrv *d, u32 type, u64 param, u32 status, u32 flags); /* one TRB of any type at the DCI 3 enqueue point; the Link back and the cycle are handled */
void fdrv_post_in(struct fdrv *d, u32 n, u32 len, u32 flags);   /* fdrv_in_put, then DB1 target 3 */
u32  fdrv_take_in(struct fdrv *d, u8 (*rep)[8], u32 max);       /* completed reports in order; reposts nothing */
u8  *fdrv_ptr(struct fdrv *d, u64 ipa);                                      /* host pointer to a guest address inside the RAM */

#endif
