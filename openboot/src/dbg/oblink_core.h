/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * OBLink, the M5 side of tools/oblink/PROTOCOL.md (version 1): a pure engine, no MMIO, no heap, no printf. The transport (CDC pipe of the debug core's
 * dwc3 gadget, dbg_oblink.c) feeds received bytes in and drains oblink_tx_peek; the monitor, the receive window and the console come in through ops.
 *
 *   frame = FF FE 'O' 'B' | VER | TYPE | LEN u16le | PAYLOAD | CRC32 u32le (zlib, over VER..PAYLOAD)
 */

#ifndef OBLINK_CORE_H
#define OBLINK_CORE_H

#include "types.h"

#define OBL_VER          1
#define OBL_MAX_PAYLOAD  16384u
#define OBL_HDR          8u
#define OBL_FRAME_MAX    (OBL_HDR + OBL_MAX_PAYLOAD + 4u)
#define OBL_PARTIAL_MS   500u /* a partial frame with no new byte for this long is abandoned */
#define OBL_MAX_CHUNK    8192u /* HELLO_REPLY max_chunk: largest PUSH_DATA data */
#define OBL_WINDOW       32768u /* HELLO_REPLY window: bytes in flight */
#define OBL_LINE_MAX     511u  /* a monitor command line */
#define OBL_MON_CHUNK    4096u /* MON_OUT text per frame */

enum {
    OBL_HELLO = 0x01, OBL_HELLO_REPLY = 0x02, OBL_PING = 0x03, OBL_PONG = 0x04,
    OBL_MON_REQ = 0x10, OBL_MON_OUT = 0x11, OBL_MON_END = 0x12,
    OBL_PUSH_BEGIN = 0x20, OBL_PUSH_DATA = 0x21, OBL_PUSH_END = 0x22, OBL_PUSH_ACK = 0x23, OBL_PUSH_DONE = 0x24,
    OBL_ERROR = 0x7f,
};
enum { OBL_CAP_MON = 1, OBL_CAP_PUSH = 2, OBL_CAP_REPLAY = 4 };
enum { OBL_ST_HOLD = 0, OBL_ST_RUNNING = 1, OBL_ST_GUEST = 2, OBL_ST_OTHER = 255 };
/* MON_END status (the RSP codes) and PUSH_* status */
enum { OBL_MON_OK = 0, OBL_MON_E01 = 1, OBL_MON_BUSY = 0x10 };
enum { OBL_PS_OK = 0, OBL_PS_BAD_ARGS = 1, OBL_PS_NO_WINDOW = 2, OBL_PS_BUSY = 3, OBL_PS_ORDER = 4, OBL_PS_CRC = 5 };
/* the monitor's own codes (dbg_mon.h: MON_OK, MON_ERR, MON_PENDING) */
enum { OBL_M_OK = 0, OBL_M_ERR = 1, OBL_M_PENDING = 2 };

u32 obl_crc32(u32 crc, const void *p, u32 n); /* zlib: obl_crc32(0, "123456789", 9) = 0xCBF43926 */
/* One whole frame into out (OBL_HDR + len + 4 bytes); the byte count. */
u32 obl_encode(u8 *out, u8 type, const void *payload, u32 len);

struct oblink;

struct oblink_ops {
    void *ctx;
    /* The monitor, as mon_exec / mon_poll: the text is appended to out[0..*len) (len in and out), return OBL_M_*. busy: another transport's command is out. */
    int (*mon_exec)(void *ctx, const char *line, char *out, u32 max, u32 *len, u64 now_ms);
    int (*mon_poll)(void *ctx, char *out, u32 max, u32 *len, u64 now_ms);
    bool (*mon_busy)(void *ctx);
    /* The receive window (base 0: none yet), memory writes into it, and the CRC-32 of [addr, addr + n) read back */
    bool (*window)(void *ctx, u64 *base, u64 *size);
    void (*mem_write)(void *ctx, u64 addr, const void *p, u32 n);
    u32 (*mem_crc)(void *ctx, u64 addr, u64 n);
};

struct oblink {
    struct oblink_ops ops;
    const char *build; /* the build id, sent in HELLO_REPLY */
    u8 state;          /* OBL_ST_* */
    /* receive */
    u8 *rx;            /* OBL_FRAME_MAX bytes */
    u32 rx_fill;
    u64 rx_stamp;
    /* send: a byte ring */
    u8 *txq;
    u32 txcap, txhead, txtail; /* free running; txcap a power of 2 */
    /* monitor: text buffer and the command in flight */
    char *mon_buf;
    u32 mon_max, mon_len, mon_off;
    u8 mon_state; /* 0 idle, 1 pending, 2 sending */
    u16 mon_id;
    u8 mon_rc;
    /* push */
    bool pk_have, pk_active;
    u16 pk_id;
    u64 pk_addr, pk_total, pk_held, pk_acked;
    u32 pk_crc, pk_chunk;
    /* counters, for tests and the console line */
    u32 n_frames, n_bad_crc, n_bad_ver, n_hello, n_partial, n_pdata, n_porder, n_acks;
    bool replay; /* set by HELLO: the glue restarts the console from the ring's start (OBL_CAP_REPLAY) */
    u32 session; /* HELLOs taken */
};

void oblink_init(struct oblink *o, const struct oblink_ops *ops, const char *build, u8 *rx, u8 *txq, u32 txcap, char *mon_buf, u32 mon_max);
/* Received bytes (any chunking); now_ms: a monotonic clock */
void oblink_feed(struct oblink *o, const u8 *p, u32 n, u64 now_ms);
/* Every pass: the partial-frame timeout, the monitor's poll and its output */
void oblink_tick(struct oblink *o, u64 now_ms);
/* Console text, sanitised (PROTOCOL.md 2); returns the bytes taken (all, or fewer when the queue is full) */
u32 oblink_console(struct oblink *o, const char *text, u32 n);
/* The device's own HELLO (a session lost without a re-enumeration) */
void oblink_send_hello(struct oblink *o);
/* The transmit queue: a contiguous run of bytes to send (0 when empty) and its release */
u32 oblink_tx_peek(const struct oblink *o, const u8 **p);
void oblink_tx_drop(struct oblink *o, u32 n);
u32 oblink_tx_space(const struct oblink *o);
/* Forget the session: the push key and the receive buffer (the host went away); the held prefix stays in memory, as the resume rule says */
void oblink_session_reset(struct oblink *o);

#endif
