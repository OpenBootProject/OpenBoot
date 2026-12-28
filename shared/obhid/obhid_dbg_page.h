// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The page the obhid driver shares with the EL2 debug core in debug builds (docs/obhid-debug.md section 3, version 2). Plain data. */
#ifndef OBHID_DBG_PAGE_H
#define OBHID_DBG_PAGE_H

#include "obhid_types.h"
#include "obhid.h"

#define OBHID_DBG_MAGIC     0x314742444448424fULL   /* "OBHDDBG1" */
#define OBHID_DBG_VERSION   2
#define OBHID_DBG_SLOTS     256
#define OBHID_DBG_TSLOTS    128
#define OBHID_DBG_DRAIN_MAX 32
#define OBHID_DBG_TOUCH_OPS_MAX 32
#define OBHID_DBG_PROBE_IO  14

enum { OBHID_TEV_MOVE = 1, OBHID_TEV_UP = 2, OBHID_TEV_BUTTON = 3, OBHID_TEV_FRAME = 4 };

struct obhid_dbg_ev { uint8_t usage, down; uint16_t zero; };    /* usage 0xFF = Fn */
struct obhid_dbg_tev { uint8_t op, slot; uint16_t x, y; uint8_t flags, zero; };
struct obhid_dbg_io { uint32_t ioctl, inlen, outlen, t3, rlen, rid; int32_t rbuf_delta; uint32_t zero; };
struct obhid_dbg_probe {
    uint32_t d0_entries, d0_first_prev, d0_last_prev, d0_exits, d0_last_target, io_n, zero[2];
    struct obhid_dbg_io io[OBHID_DBG_PROBE_IO];
};

struct obhid_dbg_page {
    uint64_t magic;                     /* 0x000 */
    uint32_t version, slots;            /* 0x008 */
    uint32_t rec_flags, collections;    /* 0x010 */
    int32_t claim_rc;                   /* 0x018 */
    uint32_t start_status, start_valid; /* 0x01C, 0x020 */
    uint32_t tslots;                    /* 0x024 */
    uint8_t pad0[0x80 - 0x28];
    uint64_t ev_head;                   /* 0x080, written by the debug core */
    uint8_t pad1[0x100 - 0x88];
    uint64_t ev_tail;                   /* 0x100, written by obhid */
    uint8_t pad2[0x180 - 0x108];
    uint32_t diag_seq;                  /* 0x180, seqlock around 0x188..0x3FF */
    uint32_t pad3;
    uint32_t mbox_rx, rx_frames, rx_desync, received, submitted, dropped, last_error, inj_events; /* 0x188 */
    uint32_t inj_touch;                 /* 0x1A8 */
    uint32_t inj_bad;                   /* 0x1AC */
    uint32_t diag[sizeof(struct obhid_diag) / 4];   /* 0x1B0, struct obhid_diag in field order */
    struct obhid_dbg_probe probe;       /* 0x220 */
    struct obhid_dbg_ev ev[OBHID_DBG_SLOTS];   /* 0x400, written by the debug core */
    uint64_t tev_head;                  /* 0x800, written by the debug core */
    uint8_t pad5[0x880 - 0x808];
    uint64_t tev_tail;                  /* 0x880, written by obhid */
    uint8_t pad6[0xC00 - 0x888];
    struct obhid_dbg_tev tev[OBHID_DBG_TSLOTS]; /* 0xC00, written by the debug core */
};

_Static_assert(sizeof(struct obhid_dbg_tev) == 8, "tev");
_Static_assert(sizeof(struct obhid_dbg_io) == 32, "io");
_Static_assert(sizeof(struct obhid_dbg_probe) == 480, "probe");
_Static_assert(sizeof(struct obhid_dbg_page) == 4096, "page is 4096 bytes");
_Static_assert(offsetof(struct obhid_dbg_page, magic) == 0x00, "magic");
_Static_assert(offsetof(struct obhid_dbg_page, version) == 0x08, "version");
_Static_assert(offsetof(struct obhid_dbg_page, slots) == 0x0C, "slots");
_Static_assert(offsetof(struct obhid_dbg_page, rec_flags) == 0x10, "rec_flags");
_Static_assert(offsetof(struct obhid_dbg_page, collections) == 0x14, "collections");
_Static_assert(offsetof(struct obhid_dbg_page, claim_rc) == 0x18, "claim_rc");
_Static_assert(offsetof(struct obhid_dbg_page, start_status) == 0x1C, "start_status");
_Static_assert(offsetof(struct obhid_dbg_page, start_valid) == 0x20, "start_valid");
_Static_assert(offsetof(struct obhid_dbg_page, tslots) == 0x24, "tslots");
_Static_assert(offsetof(struct obhid_dbg_page, ev_head) == 0x80, "ev_head");
_Static_assert(offsetof(struct obhid_dbg_page, ev_tail) == 0x100, "ev_tail");
_Static_assert(offsetof(struct obhid_dbg_page, diag_seq) == 0x180, "diag_seq");
_Static_assert(offsetof(struct obhid_dbg_page, mbox_rx) == 0x188, "mbox_rx");
_Static_assert(offsetof(struct obhid_dbg_page, inj_events) == 0x1A4, "inj_events");
_Static_assert(offsetof(struct obhid_dbg_page, inj_touch) == 0x1A8, "inj_touch");
_Static_assert(offsetof(struct obhid_dbg_page, inj_bad) == 0x1AC, "inj_bad");
_Static_assert(offsetof(struct obhid_dbg_page, diag) == 0x1B0, "diag");
_Static_assert(offsetof(struct obhid_dbg_page, probe) == 0x220, "probe");
_Static_assert(offsetof(struct obhid_dbg_page, probe) + offsetof(struct obhid_dbg_probe, io) == 0x240, "probe.io");
_Static_assert(offsetof(struct obhid_dbg_page, ev) == 0x400, "ev");
_Static_assert(offsetof(struct obhid_dbg_page, tev_head) == 0x800, "tev_head");
_Static_assert(offsetof(struct obhid_dbg_page, tev_tail) == 0x880, "tev_tail");
_Static_assert(offsetof(struct obhid_dbg_page, tev) == 0xC00, "tev");

#endif
