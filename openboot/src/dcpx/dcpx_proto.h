/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_proto.h: the frames of an external DCP (dcpext) session that are new against the internal panel's dcp_zc_proto.h, as pure
 * functions: the EPIC service calls on the DP port service `dcpdptx-port-epic` (AP -> DCP: displayRequest 6, displayRelease 7,
 * hotPlugDetectChange 8, connectTo 0x0b, validateConnection 0x0c), the DCP -> AP port calls (Activate 0 .. GetVirtualDeviceMode 0x1a)
 * with their replies, the AFKEPV2 entry decode of a command the DCP sends and the reply frame the AP sends back, the announce parse,
 * the mode pick, the dart flush word and the map bound. Freestanding (stdint, string) so that a Windows display driver can link it.
 *
 * Labels (plan tb5-dp v2, L-dp-video 4.1-4.3):
 *  - AP -> DCP call layout: 0x40-byte header {+0x02 u16 group, +0x04 u32 command, +0x08 u32 data_len, +0x0c u32 magic 'xcpi'}, data
 *    after it; sizes 6/7 0x10, 8 0x20 (group 8, bool at data+0x10), 0x0b 0x20, 0x0c 0x30; attribute word at +0x40 (low) / +0x44 (high)
 *    (PROVEN: KDK const table, m1n1 dptx_port_ep.c).
 *  - DCP -> AP call header: two forms are handled (UNKNOWN which one this firmware uses, settled by the first raw dump): magic at +0x0c
 *    and a 0x40 header (command +0x04, data_len +0x08, group +0x02), or magic at +0x10 and a 0x44 header (command +0x08, data_len
 *    +0x0c; m1n1 epic_std_service_ap_call). Every reply offset below is relative to the end of the detected header ("hdr").
 *  - reply fields (KDK handlers, L 4.2): retcode u32 at hdr+0x00; value at hdr+0x10; GetSupportsDownspread u8 at hdr+0x20 and u32 0 at
 *    hdr+0x10; SetDisplayHints: the request kept, IOAVDisplayAllocation (0x18 bytes) at hdr+0x70, status u32 at hdr+0x90, no retcode.
 *  - AFKEPV2 framing of a DCP command and of our reply: INFERRED from the AP's own writer / reader (recon-afk-ap-side Q4): class 1
 *    command / class 2 reply, head flags + seq at +0x18 / +0x19, word at +0x1c (rx size / retcode), optional 0x18-byte OOB block at
 *    +0x20, body inline at +0x20 or +0x38.
 */
#ifndef DCPX_PROTO_H
#define DCPX_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define DCPX_SVC_HDR 0x40u
#define DCPX_SVC_MAGIC 0x69706378u /* 'xcpi' */

/* AP -> DCP calls on the port service */
enum { DCPX_AP_DISPLAY_REQUEST = 6, DCPX_AP_DISPLAY_RELEASE = 7, DCPX_AP_HPD = 8, DCPX_AP_CONNECT_TO = 0x0b, DCPX_AP_VALIDATE = 0x0c };

/* DCP -> AP port calls */
enum {
    DCPX_PC_ACTIVATE = 0, DCPX_PC_DEACTIVATE = 1, DCPX_PC_GET_MAX_DRIVE = 2, DCPX_PC_SET_DRIVE = 3, DCPX_PC_GET_DRIVE = 4,
    DCPX_PC_WILL_CHANGE = 5, DCPX_PC_DID_CHANGE = 6, DCPX_PC_GET_MAX_RATE = 7, DCPX_PC_GET_RATE = 8, DCPX_PC_SET_RATE = 9,
    DCPX_PC_GET_MAX_LANES = 0xa, DCPX_PC_GET_LANES = 0xb, DCPX_PC_SET_LANES = 0xc, DCPX_PC_GET_SUPPORTS_DS = 0xd,
    DCPX_PC_GET_DS = 0xe, DCPX_PC_SET_DS = 0xf, DCPX_PC_GET_LANE_MAP = 0x10, DCPX_PC_SET_LANE_MAP = 0x11,
    DCPX_PC_GET_SUPPORTS_HPD = 0x12, DCPX_PC_FORCE_HPD = 0x13, DCPX_PC_INACTIVE_SINK = 0x14, DCPX_PC_SET_HINTS = 0x15,
    DCPX_PC_NOT_RESPONDING = 0x16, DCPX_PC_BUSY_TIMEOUT = 0x17, DCPX_PC_NOT_STARTED = 0x18, DCPX_PC_SET_RESOURCE = 0x19,
    DCPX_PC_GET_VDM = 0x1a, DCPX_PC_MAX = 0x1a
};

/* An AP -> DCP call: header + `size` data bytes (dlen of them from data, the rest zero). Returns 0x40 + size, or 0 if cap is short or
 * dlen > size. */
uint32_t dcpx_svc_call(uint8_t *out, uint32_t cap, uint16_t group, uint32_t cmd, const void *data, uint32_t dlen, uint32_t size);
/* The five AP calls with the plan's group and size: word is the attribute word of connectTo / validateConnection (low word at +0x40,
 * high at +0x44), hpd the bool of call 8 (at +0x50). 0 for another op. */
uint32_t dcpx_ap_call(uint8_t *out, uint32_t cap, unsigned op, uint64_t word, int hpd);
/* The reply the DCP wrote into the rx buffer: magic, group and command echoed (0), else -1 */
int dcpx_svc_reply_check(const uint8_t *rx, uint32_t len, uint16_t group, uint32_t cmd);

/* A DCP -> AP call */
struct dcpx_call {
    uint32_t hdr; /* 0x40 or 0x44: where the call's data (and every reply offset) starts */
    uint16_t group;
    uint32_t id;
    uint32_t data_len;
    uint32_t len; /* bytes of the whole call (header + data + any slack the DCP sent) */
    const uint8_t *p;
};
/* 0, or -1: no magic at +0x0c / +0x10, len short of the header, or hdr + data_len > len (a truncated call is refused) */
int dcpx_call_decode(const uint8_t *p, uint32_t len, struct dcpx_call *c);
/* u32 / u8 of the call's data at hdr + off; dflt when it is past the end */
uint32_t dcpx_call_u32(const struct dcpx_call *c, uint32_t off, uint32_t dflt);
uint8_t dcpx_call_u8(const struct dcpx_call *c, uint32_t off, uint8_t dflt);

struct dcpx_answer {
    uint32_t retcode; /* hdr+0x00 (not written for SetDisplayHints) */
    uint64_t value;   /* the value field of the call (see dcpx_call_reply) */
    uint32_t status;  /* SetDisplayHints status (hdr+0x90) */
    uint32_t main_ufp, peer_ufp; /* SetDisplayHints allocation words (hdr+0x70 / +0x74), 16 more zero bytes */
};
/* The reply: a copy of the call's len bytes with the answer written at the call's offsets:
 *   2 GetMaxDriveSettings  u64 value at +0x10, u32 value at +0x18
 *   4, 7, 8, 0xa, 0x10, 0x11, 0x12, 0x1a, 0xc   u64 value at +0x10
 *   9 SetLinkRate, 0xb, 0xe   u32 value at +0x10
 *   0xd GetSupportsDownspread  u8 value at +0x20, u32 0 at +0x10
 *   0x15 SetDisplayHints  allocation at +0x70 (0x18 bytes), status at +0x90, nothing else (needs len >= hdr + 0x94)
 * and retcode at +0x00 for every call but 0x15. Returns len, or 0 when cap < len or a field does not fit in len. */
uint32_t dcpx_call_reply(uint8_t *out, uint32_t cap, const struct dcpx_call *c, const struct dcpx_answer *a);
/* the name of a port call for the log, "?" for an unknown id */
const char *dcpx_call_name(uint32_t id);

/* One AFKEPV2 entry (the message after the 16-byte 'IOP ' ring header) */
struct dcpx_entry {
    uint16_t channel;
    uint8_t type, cls, eflags;
    uint64_t tag;
    uint8_t hflags, seq; /* class 1 / 2 */
    uint32_t word;       /* command: rx size; reply: retcode */
    int oob;
    uint64_t rxbuf, txbuf;
    uint32_t rxlen, txlen;
    const uint8_t *body; /* class 0: from +0x18; class 1 / 2: the inline body (+0x20, or +0x38 after an OOB block) */
    uint32_t blen;
};
#define DCPX_CLASS_REPORT 0
#define DCPX_CLASS_COMMAND 1
#define DCPX_CLASS_REPLY 2
#define DCPX_T_PUBLISH 0x11
#define DCPX_T_STD_SERVICE 0xc0
int dcpx_entry_parse(const uint8_t *d, uint32_t size, struct dcpx_entry *e);
/* The AP's reply to a DCP command: AFKEPV2 head (ctr, channel), tag and type echoed, class 2, head flags, the command's seq, AFK retcode
 * 0. rx_len == 0: body inline at +0x20 (blen bytes). rx_len != 0: the OOB block {rx_dva, txbuf of the command, rx_len, txlen of the
 * command} and no inline body (the reply lies in the DCP's rx buffer). Returns the frame length or 0. */
uint32_t dcpx_frame_reply(uint8_t *out, uint32_t cap, uint8_t ctr, const struct dcpx_entry *cmd, const uint8_t *body, uint32_t blen,
                          uint64_t rx_dva, uint32_t rx_len);
/* An announce (class 0, type 0x11): its channel and the NUL-terminated name (32 bytes at +0x18) copied to name; -1 if not one */
int dcpx_announce(const uint8_t *d, uint32_t size, char *name, uint32_t ncap);
/* 1 if the bytes contain the NUL-terminated string s (a props blob without the parser) */
int dcpx_has_str(const uint8_t *d, uint32_t size, const char *s);

/* set_mode's body (timing entry + colour entry, 24 bytes each) from the lists {op, len, count, entries}: the first valid timing of w x h
 * whose fps (16.16) is within 0.5 Hz of hz (an exact hz << 16 is preferred), with the first valid colour entry. 0 = ok, else
 * 1 no timing list, 2 no valid colour entry, 3 no match (body untouched). *picked = the timing entry's index. */
#define DCPX_MODE_BODY 48
/* the native pick (SET_MODE with w = h = 0) takes the biggest valid entry whose area is at most this: 5120 x 2880 (the Studio Display XDR's native size, the largest mode
 * the hardware runs proved: one slot maps it, both XDR hold it with zero-copy swaps). It was the lab cap of the W3/W5 experiments; it is now the pick's fixed rule. */
#define DCPX_NATIVE_MAX_PX 14745600u
int dcpx_pick_mode(const uint8_t *tm, uint32_t tmlen, const uint8_t *cm, uint32_t cmlen, uint32_t w, uint32_t h, uint32_t hz,
                   uint8_t *body, uint32_t *picked);
/* The iBoot-interface commands the no-wait post (dcpx_ib_post) may send on disp0-service: SET_POWER 2, GET_HPD 3, GET_TIMING 4, GET_COLOR 5,
 * SET_MODE 6 (nothing else: no swap, no layer, no property). dcpx_ib_op_ok: 1 when allowed. dcpx_ib_op_oob: 1 when the command goes out as an OOB
 * command with a 0x4000 reply buffer (the three GETs, as dcpx_mode sends them), 0 for the inline form (SET_POWER, SET_MODE). */
int dcpx_ib_op_ok(uint32_t op);
int dcpx_ib_op_oob(uint32_t op);
/* W3 (guard item G-3): the swap commands dcp_zc and the monitor already send are allowed too: swap_begin 0xf (OOB, no body), set_layer 0x10,
 * swap_end 0x12 (inline, a 12-byte zero body). Still refused: swap_ts 0x11, swap_wait 0x13, set_property 0xb, get_property 0xc, set_surface,
 * set_power(0) (dcpx_ib_body_ok). */
#define DCPX_IB_SWAP_BEGIN 0xfu
#define DCPX_IB_SET_LAYER  0x10u
#define DCPX_IB_SWAP_END   0x12u
#define DCPX_IB_SWAP_END_BODY 12u
/* 1 when the body is the one the post of op may carry: swap_begin none, swap_end 12 zero bytes, set_layer NEVER (its payload is built by
 * dcpx_ib_post_layer from checked numbers, not from a caller's bytes), ops 2..6 as before (no check here). Ops outside dcpx_ib_op_ok: 0. */
int dcpx_ib_body_ok(uint32_t op, const void *body, uint32_t blen);
/* The body of op 0x13 (swap_wait) in its one allowed form: {0, swap id, 0x80000001 (bit 31 poll, mode 1: is the id current or pending), timeout 0}. The op stays refused by
 * dcpx_ib_op_ok: only dcpx_ib_post_wait sends it, from this body, never from a caller's bytes. Without bit 31 the DCP could sleep in it. 0, or -1 (body untouched) for id 0. */
int dcpx_ib_wait_body(uint32_t swap_id, uint32_t body[4]);
/* entries of a mode list (the stated count capped by the bytes present) and entry i (24 bytes) */
uint32_t dcpx_mode_count(const uint8_t *l, uint32_t len);
const uint8_t *dcpx_mode_entry(const uint8_t *l, uint32_t len, uint32_t i);

/* the DART (dart.c model) TLB command word that flushes one SID (op FLUSH_SID = 1 at [10:8], stream [7:0]) */
uint32_t dcpx_dart_flush_word(unsigned sid);
/* The dart,t8110 range invalidate (the range command of Linux' apple-dart driver for dart,t8110; the iBoot / Glass form): TLB_START (+0x98) = (first_page_iova >> 14) << 2,
 * TLB_END (+0xa0) = (last_page_iova >> 14) << 2 (the last page INCLUSIVE), TLB_CMD (+0x80) = 0xe100 | sid (V2 bit 15 | RANGE bit 14 | STT bit 13 | FLUSH_SID bit 8).
 * Pure. 0 and *out filled; -1 and *out untouched for pages 0, an iova not 16 KiB aligned, a range that wraps, or a word that does not fit 32 bits. */
struct dcpx_range_words {
    uint32_t start, end, cmd;
};
int dcpx_dart_range_words(unsigned sid, uint64_t iova, uint32_t pages, struct dcpx_range_words *out);
/* 1 if [pa, pa + len) lies wholly inside [base, base + size) (no wrap, len != 0) */
int dcpx_range_inside(uint64_t pa, uint64_t len, uint64_t base, uint64_t size);
/* the map bound of a session (plan 2.5): a leaf only for a range inside the pool or the framebuffer */
int dcpx_map_allowed(uint64_t pa, uint64_t len, uint64_t pool, uint64_t pool_len, uint64_t fb, uint64_t fb_len);

/* A PA range (the slot ranges of the third map bound; the hide plan's and EL2's ranges). */
struct dcpx_range {
    uint64_t pa, len;
};
/* W3 (guard item G-1), the third map bound: dcpx_map_allowed OR [pa, pa + len) wholly inside one of the n admitted slot ranges (len 0 = none;
 * the glue admits a range only after dcpx_map_check, the flip core's size rule and the guest-RAM check). With n == 0 or rng NULL it is
 * exactly dcpx_map_allowed. */
int dcpx_map_allowed_slots(uint64_t pa, uint64_t len, uint64_t pool, uint64_t pool_len, uint64_t fb, uint64_t fb_len,
                           const struct dcpx_range *rng, unsigned n);

/* ---- OB_DCPX_EDID: CopyEDID on the EPIC service `dispextN:dcpav-service-epic:0` (endpoint 0x2a), pure parts ----
 * Request (research EDID-FROM-DCP.md 1, INFERRED from the macOS driver, not run): total 0x70 + cap bytes, +0x00 u32 0x00010000 (u16 flags at +2 = 1),
 * +0x04 u32 7 (CopyEDID), +0x08 u32 cap + 0x30, +0x0c 'xcpi', +0x10..0x3f 0, +0x40 u32 cap, the rest 0. Reply in place: +0x50 u32 rc (0 ok,
 * 0xe00002c2 no EDID object, 0xe00002bd cap too small), +0x60 u32 length, +0x70 the data: a serialised OSData of UNKNOWN layout, so the parser
 * only searches it for the EDID header 00 ff ff ff ff ff ff 00. */
#define DCPX_EDID_CMD 7u
#define DCPX_EDID_CAP 0x1000u
#define DCPX_EDID_HDR 0x70u
#define DCPX_EDID_MAX 1024u /* bytes kept: 8 blocks */
/* the frame; returns 0x70 + cap, or 0 when out_cap is short or cap is 0 */
uint32_t dcpx_edid_call(uint8_t *out, uint32_t out_cap, uint32_t cap);

enum { DCPX_EDID_OK = 0, DCPX_EDID_SHORT, DCPX_EDID_RC, DCPX_EDID_NODATA, DCPX_EDID_NOHDR, DCPX_EDID_TRUNC };
struct dcpx_edid_info {
    uint32_t rc;       /* +0x50 of the reply (0 when short) */
    uint32_t dlen;     /* length at +0x60 as stated */
    uint32_t avail;    /* data bytes really present: min(dlen, rxlen - 0x70) */
    uint32_t off;      /* offset of the EDID header in the data (OK / TRUNC) */
    uint32_t blocks;   /* blocks kept in out (OK: the stated 1 + extensions capped at 8; TRUNC: the whole blocks present) */
    uint32_t want;     /* blocks the base block asked for (1 + byte 126, capped at 8) */
    uint32_t bad_mask; /* bit i set: block i does not sum to 0 mod 256 */
    uint32_t mfg, prod; /* manufacturer id (bytes 8-9 as a big-endian word) and product code (bytes 10-11 little endian); no serial */
};
/* Parse a reply of rxlen bytes. out gets blocks * 128 bytes (DCPX_EDID_MAX). Status: SHORT rx shorter than 0x70; RC rc != 0; NODATA length 0 or no data
 * bytes; NOHDR no header in the data; TRUNC the header is there but fewer bytes than want blocks follow (the whole blocks present are kept; info->off is
 * set); OK. Block sums are reported in bad_mask, they do not change the status. */
int dcpx_edid_parse(const uint8_t *rx, uint32_t rxlen, uint8_t *out, struct dcpx_edid_info *info);

#endif
