/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The frames of the zero-copy GOP's conversation with the DCP's disp0-service on the AFK endpoint 0x23,
 * as pure functions: the caller supplies every buffer and does the ring pointers, the cache
 * maintenance and the mailbox. No MMIO, no globals, no libc beyond memcpy and memset.
 *
 * The layouts are dcp_probe.c's, proven on the M5 Pro (probes 2e and 2g). A frame is the message a ring entry carries after its
 * 16-byte 'IOP ' header:
 *   AFKEPV2 head   u8 counter, u8 0, u16 channel, u32 length of the rest
 *   AFKEP header   u64 tag, u8 type, u8 class (0 report, 1 command, 2 reply), u8 flags, pad 5
 *   command head   u8 flags (bit 0: OOB block follows), u8 seq, u16 0, u32 rx size
 *   reply head     u8 flags (bit 0: OOB block follows), u8 seq, u16 -, u32 retcode
 *   OOB block      u64 rxbuf DVA, u64 txbuf DVA, u32 rx length, u32 tx length
 * and the payload is the iBoot-interface command {op, 16 + body length, 0, 0} + body.
 */

#ifndef DCP_ZC_PROTO_H
#define DCP_ZC_PROTO_H

#include "types.h"

#define DCPZC_RB_HDR 0x180  /* the ring header of endpoint 0x23 */
#define DCPZC_RPTR   0x80   /* its rptr word */
#define DCPZC_WPTR   0x100  /* its wptr word */
#define DCPZC_IB_BUF 0x4000 /* the tx and rx command buffers, and the rx size of an OOB command */

#define DCPZC_OP_SET_POWER  2
#define DCPZC_OP_GET_HPD    3
#define DCPZC_OP_GET_TIMING 4
#define DCPZC_OP_GET_COLOR  5
#define DCPZC_OP_SET_MODE   6
#define DCPZC_OP_SET_PROPERTY 0xb /* 079: key u32 at body+4, value at body+8 */
#define DCPZC_OP_SWAP_WAIT 0x13   /* 079: dcp_swap_wait_set {0, swap id, flags, timeout ms}; poll form only (flags bit 31) */
#define DCPZC_OP_GET_PROPERTY 0xc /* 079: key u32 at body+4; reply key at +0xc, value at +0x10 */
#define DCPZC_OP_SWAP_BEGIN 0xf
#define DCPZC_OP_BRIGHTNESS 0x14 /* {u32 1, u32 nits << 16}; the body comes from dcp_flip.h dcpf_bl_body only (its bounds) */
#define DCPZC_PROP_BRIGHTNESS 0x14 /* GET_PROPERTY key: IOMFBBrightnessLevel, nits 16.16 */
#define DCPZC_OP_SET_LAYER  0x10
#define DCPZC_OP_SWAP_TS    0x11 /* 080: dcp_swap_timestamp_set {u64 ts1} (request 0x18 B), only between swap_begin and swap_end */
#define DCPZC_OP_SWAP_END   0x12

#define DCPZC_FMT_BGRA 2 /* B, G, R, A in memory */

struct dcpzc_entry {
    u16 channel;
    u8 type;
    u8 class;
    u8 seq;       /* a reply: the seq of its command */
    u32 retcode;  /* a reply: 0 is success */
    u64 tag;      /* the AFKEP header's tag: the DCP writes a 24 MHz-like stamp (probe 2e); our commands send 0 */
    /* a reply without an OOB block: the bytes after its head, blen of them. A reply with one: body is
     * NULL and blen is the length of the reply the DCP wrote into the rx buffer of the command, at
     * most DCPZC_IB_BUF. */
    const u8 *body;
    u32 blen;
    const char *name; /* an announce: the NUL-terminated service name inside d; NULL otherwise */
};

/* each builder returns the frame's length, or 0 if cap is too small; ctr is the AFKEPV2 counter */

/* the OPEN report of a channel, 24 bytes */
u32 dcpzc_frame_open(u8 *out, u32 cap, u8 ctr, u16 channel);

/* a command whose reply carries a body (ops 3, 4, 5, 0xf): OOB block naming the tx and rx buffers,
 * rx size DCPZC_IB_BUF, the payload also inline after the OOB block (txlen is the tx buffer's length) */
u32 dcpzc_frame_cmd_oob(u8 *out, u32 cap, u8 ctr, u16 channel, u8 seq, u64 txbuf_dva, u64 rxbuf_dva, u32 txlen,
                        const void *payload, u32 plen);

/* a command whose reply has no body (ops 2, 0x10, 0x12): no OOB block, flags 0, rx size 0x1000, the
 * payload at +0x20 */
u32 dcpzc_frame_cmd_inline(u8 *out, u32 cap, u8 ctr, u16 channel, u8 seq, const void *payload, u32 plen);

/* the iBoot-interface payload: {op, 16 + blen, 0, 0} then the body; returns 16 + blen */
u32 dcpzc_ib_payload(u8 *out, u32 cap, u32 op, const void *body, u32 blen);

/* the 0xe8-byte swap_set_layer payload (header and body): layer 0, one plane at iova, src and dst the
 * whole w x h screen, colorspace 1, eotf 1 */
u32 dcpzc_layer_v13_3(u8 *out, u32 cap, u64 iova, u32 w, u32 h, u32 stride, u32 fmt);

/* set_mode's body (timing entry + colour entry, 24 bytes each, copied verbatim) from the rx buffers of
 * get_timing_modes and get_color_modes ({op, len, count, entries of 24 bytes}, tmlen / cmlen bytes valid):
 * the first valid timing entry of w x h whose fps word (16.16) is exactly fps, paired with the first valid
 * colour entry. Writes DCPZC_MODE_BODY bytes to body and returns DCPZC_PICK_OK, else why not (body untouched). */
#define DCPZC_MODE_BODY 48
enum { DCPZC_PICK_OK = 0, DCPZC_PICK_NO_TIMING, DCPZC_PICK_NO_COLOR, DCPZC_PICK_NO_MATCH };
u32 dcpzc_pick_mode(const u8 *tm, u32 tmlen, const u8 *cm, u32 cmlen, u32 w, u32 h, u32 fps, u8 *body);

/* one ring entry's message (d, size bytes, after the 'IOP ' header); 0, or -1 if it is too short for
 * its heads */
int dcpzc_parse_entry(const u8 *d, u32 size, struct dcpzc_entry *e);

/* the channel of the announce of the service called want, else -1 */
int dcpzc_announce_channel(const u8 *d, u32 size, const char *want);

/* the TX ring's advance for a message of size bytes: 'IOP ' header plus message, rounded to 128 */
u32 dcpzc_tx_advance(u32 size);

/* The RX ring (the IOP's writes; DISPLAY.md 10.12). An entry at rptr whose 'IOP ' header plus size bytes would not fit before
 * bufsz is the IOP's wrap marker: the entry is at the ring start. (afk.c tests rptr + size only, which reads a marker in the last
 * 16 bytes' window as an entry and stops the ring.) */
bool dcpzc_rx_wraps(u32 rptr, u32 size, u32 bufsz);
/* The read offset after an entry that ended at end: afk.c's 64-byte step, or 128 where the IOP put the next entry (m64 / m128: an
 * 'IOP ' magic at the 64- / 128-aligned offset, read only below bufsz). An offset at or past bufsz is 0. A 128-step that reaches
 * bufsz wraps to 0 even though nothing can be read there; the old rule stepped to bufsz - 64, found no magic and stopped the ring
 * (the likely cause of 070 s6's DEAD after 37 flips, DISPLAY.md 10.12). */
u32 dcpzc_rx_next(u32 end, u32 wptr, u32 bufsz, bool m64, bool m128);

#endif
