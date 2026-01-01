/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* vMSC: a read-only USB 2.0 Bulk-Only mass-storage device model (BOT 1.0, SPC-4, SBC-3) over one or two RAM-backed LUNs. The virtual
 * xHCI feeds it control requests and bulk transfers; the model owns the descriptors, the CBW/data/CSW state machine and the SCSI
 * commands. Pure: no MMIO, no globals, no print. The caller serialises every entry point. Writes are never executed: a WRITE swallows
 * its data and fails with 07/27/00 (write protected), so the images are never modified. */

#ifndef VMSC_H
#define VMSC_H

#include "types.h"

#define VMSC_VID 0x1209
#define VMSC_PID 0x0B30
#define VMSC_MAX_LUNS 2
#define VMSC_CTL_MAX 64 /* data buffer of vmsc_control: at least this many bytes */
#define VMSC_CSW_LEN 13
#define VMSC_BULK_MPS 512 /* the bulk endpoints' wMaxPacketSize */

struct vmsc_lun {
    const u8 *base;
    u64 bytes;           /* a multiple of block */
    u32 block;           /* 512; 0 is taken as 512 */
    const char *product; /* INQUIRY product, at most 16 characters */
};

struct vmsc_setup {
    u8 bmRequestType, bRequest;
    u16 wValue, wIndex, wLength;
};

enum vmsc_rc { VMSC_OK, VMSC_NAK, VMSC_STALL };

struct vmsc_sense {
    u8 key, asc, ascq;
};

struct vmsc {
    struct vmsc_lun lun[VMSC_MAX_LUNS];
    u32 n;
    u8 state;      /* BOT phase */
    u8 hard_stall; /* bad CBW: both bulk endpoints stall until vmsc_bot_reset, Clear Halt does not lift it */
    u8 config;
    u8 status, wr; /* of the command in flight: CSW status, and whether it was a WRITE */
    u8 halt_after; /* data-in ends on a packet boundary short of the host's length: stall bulk-in before the CSW */
    u32 tag, residue, out_left, left;
    const u8 *src; /* next data-in byte: the LUN image or buf */
    struct vmsc_sense sense[VMSC_MAX_LUNS];
    u8 buf[48];
    /* read by `monitor vmsc`: "vmsc: lun0 rd=<n> lun1 rd=<n> bad_cbw=<n>" */
    u64 rd[VMSC_MAX_LUNS]; /* blocks of accepted READ commands per LUN */
    u32 bad_cbw;
};

/* n = 1 or 2 (clamped). The LUN table is copied; the images are not. */
void vmsc_init(struct vmsc *m, const struct vmsc_lun *luns, u32 n);
/* Standard requests (SET_ADDRESS is the xHCI's) and the two class requests. IN: *len is set to the reply length, at most wLength.
 * OUT: *len is the length of data on entry. */
enum vmsc_rc vmsc_control(struct vmsc *m, const struct vmsc_setup *s, u8 *data, u32 *len);
/* A CBW when no command is in flight, data-out (discarded) after a WRITE. NAK: not expected now. STALL: halted. */
enum vmsc_rc vmsc_bulk_out(struct vmsc *m, const u8 *buf, u32 len);
/* Data-in or the CSW. *src points into the LUN image or an internal buffer and stays valid until the next call. NAK: nothing to send
 * now (or cap too small for the CSW). STALL: the device halts bulk-in (host data length above the device's, or hard stall). */
enum vmsc_rc vmsc_bulk_in(struct vmsc *m, u32 cap, const u8 **src, u32 *len);
/* Bulk-Only Mass Storage Reset: back to waiting for a CBW, stalls and pending sense cleared; counters kept. */
void vmsc_bot_reset(struct vmsc *m);

#endif
