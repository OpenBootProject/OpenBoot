/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The TADFU download target on KIS portal 0x10 (one-boot throughput experiment). The host's stock download path
 * (download_data:to_address: in deviceinterfaced, TADFUInterfaceRSM) keeps two 16 KiB PAWs in flight on portal 0x10 with
 * varying seqIDs 0x10f1 / 0x10f2, so it needs no WSTAT hand-shake and is not stopped by the one-word0-per-channel rule of the
 * serial PAWs [KIS K26; host deviceinterfaced 0x7093c, 0x70cc8, 0x6c328].
 *
 * What the host reads: PCR on portal 0x10 (word1 0x04010000: register 0x100, 0x100 words) is the RSM poll, and its reply is
 * the doorbell block. Word 0 = DBG_SIDELOAD_MAGIC, word 1 = (major << 16 | minor) with major 1, word 2 the payload capacity,
 * word 3 the transfer size, words 4 and 5 the payload base address; at least 2 words make it a TADFU interface. A PAW with
 * word1 0x00000d03 carries {u64 addr, u32 len, len data bytes}; every one needs its own reply echo (12 bytes, word0 and word1
 * of the request, word2 0) or the host's two-in-flight semaphore stalls. complete_dfu is a PCW on register 0x103 (seq 0x10f0).
 *
 * The data goes into the sideload window (dbg_sideload_win below, allocated by the main core): a PAW whose [addr, addr + len) lies
 * wholly inside it is written there, one that does not is refused, counted and never written. The reply is the same echo either
 * way: the protocol has no status word in it, so the host only learns of a refusal from `kis tadfu` (refused=) and from the
 * device-side `crc32` of the window not matching its file. Everything else is counted and checksummed as before; min and max
 * address show where the host aimed. The host that sends PAWs is fully trusted (docs/debug-channel.md, "Trust model"): the window
 * bounds a mistake, not an attacker.
 */

#ifndef DBG_SIDELOAD_H
#define DBG_SIDELOAD_H

#include "types.h"

struct dbg_link;
struct kis_hdr;

#define DBG_SIDELOAD_PORTAL   0x10
#define DBG_SIDELOAD_MAGIC    0x61444655u /* "aDFU" */
#define DBG_SIDELOAD_MAJOR    1
#define DBG_SIDELOAD_REG0     0x100 /* the first register of the doorbell block */
#define DBG_SIDELOAD_REGS     0x100 /* the block is 0x100 registers, 0x100..0x1ff */
#define DBG_SIDELOAD_REG_DONE 0x103 /* complete_dfu writes the transfer size here */
/* What the block advertises: the window's base and size (the capacity register is 32 bits wide, so a window of 4 GiB or more
 * says 4 GiB - 1) and the host's chunk as the transfer size. No window (size 0): capacity 0, base 0, and every PAW is refused. */
#define DBG_SIDELOAD_XFER     0x4000u
#define DBG_SIDELOAD_PAW_W1   0x00000d03u /* the PAW's word1: argument 0xd, write */
/* Until the main core says it is ready (the mailbox's sl_ready, set by the main loop once its boot-time bring-up is through and withdrawn while a later one runs,
 * sideload_gate.h) the doorbell block is all zeros, the answer a portal with no TADFU target gives: the host makes no interface of it, so no push can start
 * while the main core is still bringing the machine up (hardware runs sl-b, sl-c30, sl-c33: a push that overlapped fb init, the usb-drd2 bring-up or the
 * menu's first paint was lost). 0 builds the old always-advertise behaviour. */
#ifndef DBG_TADFU_GATE
#define DBG_TADFU_GATE 1
#endif
/* PAW echoes that found the one held-reply slot taken wait here, in order, instead of being dropped (a dropped echo costs the host one of its two
 * credits for good) */
#define DBG_SIDELOAD_ECHOQ 32
/* One console line on channel 0 per this many data bytes, and one when a push has been silent for DBG_SIDELOAD_STALL_MS with its last PAW not complete */
#define DBG_SIDELOAD_PROGRESS_BYTES (4u << 20)
#define DBG_SIDELOAD_STALL_MS       1000
/* The limit on a push's average rate the debug core starts with, observation/s (1000 bytes): the Type-C port reset at about 29 MB/s sustained (hardware run sl-c4) and a
 * push at this rate was perfect (sl-c5: 23 MB, crc ok). `kis tadfu rate <observation/s>` changes it, 0 lifts it. Set by the runtime, not by dbg_link_init: the host tests
 * of the target run unlimited. */
#define DBG_SIDELOAD_RATE_DEFAULT 10000
/* A push with no PAW for this long, and no complete_dfu, is idle: the host's stock `download_file` never sends complete_dfu */
#define DBG_SIDELOAD_IDLE_MS        300
/* The most data bytes one PAW may carry for us to take it as data; a frame declaring more is dropped like any other
 * over-long frame. The host sends at most 0x4000. */
#define DBG_SIDELOAD_DATA_MAX 0x10000u
/* The first PAWs get a trace line each, the rest only count (a megabyte is 64 of them and the trace is a 64 KiB ring) */
#define DBG_SIDELOAD_TRACE_PAWS 8

/* The only DRAM the host's PAWs may write: [base, base + size). Set once when the debug core starts, from the mailbox. */
struct dbg_sideload_win {
    u64 base, size;
};

/* Is [addr, addr + len) inside the window, without wrapping? A zero-length range has nothing to write and is inside. */
static inline bool dbg_sideload_win_has(const struct dbg_sideload_win *w, u64 addr, u64 len)
{
    if (!len)
        return true;
    return w->size && addr >= w->base && len <= w->size && addr - w->base <= w->size - len;
}

/* What `kis tadfu` prints; `kis tadfu reset` clears it. */
struct dbg_sideload_stats {
    u32 paws;   /* PAW frames on portal 0x10, well formed or not */
    u32 good;   /* of them the ones whose {addr, len} fitted the frame */
    u32 bad;    /* of them malformed: short, a len that does not fit its frame, or cut off */
    u32 maxlen; /* the largest PAW data length of a well-formed PAW */
    u32 crc;    /* CRC-32 (zlib) of the data bytes in arrival order */
    u64 bytes;  /* data bytes of well-formed PAWs */
    u64 first, last;         /* dbg_now() at the first PAW's arrival and at the end of the latest one */
    u64 addr_min, addr_max;  /* of well-formed PAWs, 0 and 0 until one came */
    bool complete;           /* a PCW on register 0x103 came */
    u32 pcr, par, pcw;       /* the register traffic */
    u32 pcw_reg, pcw_val;    /* the last PCW's register and first payload word */
    u32 refused;             /* well-formed PAWs whose range was not inside the window: counted, never written */
    u64 refused_bytes;       /* their declared data length */
    u64 written;             /* data bytes stored in the window */
    u32 write_err;           /* stores (not PAWs: a 16 KiB PAW arrives as two) whose guarded probe of a page faulted: not written, still echoed */
    u64 err_addr;            /* the first such address */
    u64 err_esr;             /* ESR_EL2 of that first fault (dbg_guard_last_esr): the fault class, read with err= */
};

/* One push: the PAWs from the first one after the last complete_dfu (or after `reset`) to the next complete_dfu. `kis tadfu` prints
 * the latest. The numbers are of this push alone; the totals above run on. */
struct dbg_sideload_push {
    u32 id;                  /* 1, 2, ...; 0 until the first PAW */
    u32 paws, refused;
    u64 bytes, written, refused_bytes;
    u32 crc;                 /* CRC-32 (zlib) of the push's data in arrival order, written or not */
    u64 lo, hi;              /* the lowest start and highest end of the ranges written (hi 0: none written) */
    u64 first, last;         /* dbg_now() at the first PAW and at the end of the latest */
    bool done;               /* complete_dfu's PCW came */
    bool aborted;            /* the USB session ended under it (dbg_sideload_config_hook): the host starts its push again from the beginning, and that is the next push */
};

/* The PAW frame being taken. A frame of 16 KiB data is longer than one 16 KiB OUT TRB, so it arrives as several OUT
 * completions: the rest of its payload is fed as it comes and the reply goes out when the last byte is in. */
struct dbg_sideload_paw {
    bool open;
    bool ok;        /* {addr, len} parsed and consistent with the frame length */
    u32 w0, w1, w2; /* the request header: the reply echoes the first two */
    u32 left;       /* payload bytes still to come */
    u32 hn;         /* bytes of {addr, len} collected */
    u8 head[12];
    u32 data_left;  /* data bytes still to count */
    bool wr;        /* the whole declared range is inside the window: the data is stored at dst */
    u64 dst;        /* where the next data byte goes */
    u64 fed_at;     /* dbg_now() at the header and at each part that came after it: how long a begun frame has been silent */
};

struct dbg_sideload_echo {
    u32 w0, w1;
    u64 due; /* dbg_now() ticks before which the echo is held (the rate limit's slot); 0: none */
};

/* The rate limit's reference: the average is measured from t0, at which b0 bytes of the push had come */
struct dbg_sideload_pace {
    u64 t0, b0;
};

/* When the echo of the PAW that brought the push to `bytes` may go out so the average since the reference stays at or below rate_kbs (observation/s, 1000 bytes a
 * second): t0 + (bytes - b0) / rate. 0 for no limit. A push that fell more than 50 ms behind its slots (a pause) does not burst to catch up: the reference
 * moves to now. */
/* The window's verification. The debug core is the one that writes the window, so it is the one that proves the window writable: a page this core cannot
 * touch (hardware run tadfu-p1: a 32 MiB block over a secondary core's CTRR boundary, so no page of the window below 0x10008000000) must not be advertised
 * to the host. The main core asks with a candidate block (the mailbox's sl_base, sl_size, sl_vstate), the scan probes every page of it, a few per
 * pass of the debug loop, with the guarded read and write-back the PAW path uses, and the window becomes the longest run of pages that passed (size 0: none).
 * While it runs the target is not ready (the doorbell block is zeros) and the window is empty. */
enum { DBG_SIDELOAD_V_NONE = 0, DBG_SIDELOAD_V_SCANNING, DBG_SIDELOAD_V_DONE };
struct dbg_sideload_scan {
    u32 state;                  /* DBG_SIDELOAD_V_* */
    u64 base, end;              /* the candidate block [base, end) */
    u64 next;                   /* the next page (16 KiB aligned) to probe */
    bool in_run;                /* the pages since run_lo all passed */
    u64 run_lo;
    u64 best_lo, best_hi;       /* the longest run of passing pages so far, [lo, hi); best_hi 0: none */
    u32 pages, bad_pages;       /* probed, and failed */
    u64 bad_first, bad_esr;     /* the first page that failed and its ESR_EL2 */
};

struct dbg_sideload {
    struct dbg_sideload_stats s;
    struct dbg_sideload_push push;
    struct dbg_sideload_paw p;
    struct dbg_sideload_win win;
    struct dbg_sideload_scan scan;
    const volatile u32 *ready;       /* the mailbox's sl_ready; NULL: always ready (host tests) */
    struct dbg_sideload_echo echoq[DBG_SIDELOAD_ECHOQ];
    u32 echo_head, echo_n, echo_max; /* the queue of echoes waiting for a free reply slot, and its deepest fill */
    u32 echo_drop;                   /* echoes lost to a full queue */
    u32 rate_kbs;                    /* the limit on the push's average rate, observation/s (1000 bytes); 0: unlimited (`kis tadfu rate`) */
    struct dbg_sideload_pace pace;
    u64 progress_at;                 /* the next data byte count that gets a console line */
    bool stall_said;                 /* this push's stall line is out */
};

/* The counters and the push are cleared; the window and an open frame stay. */
static inline void dbg_sideload_stats_reset(struct dbg_sideload *t)
{
    t->s = (struct dbg_sideload_stats){0};
    t->push = (struct dbg_sideload_push){0};
    t->progress_at = DBG_SIDELOAD_PROGRESS_BYTES;
    t->pace = (struct dbg_sideload_pace){0};
    t->echo_max = t->echo_drop = 0;
    t->stall_said = false;
}

/* The window the PAWs may write to, from the mailbox (the main core's block): size 0 means none. */
static inline void dbg_sideload_set_window(struct dbg_sideload *t, u64 base, u64 size)
{
    t->win = (struct dbg_sideload_win){.base = base, .size = size};
    t->progress_at = DBG_SIDELOAD_PROGRESS_BYTES;
}

/* The main core is in its loop and the target answers: the doorbell block is the real one and PAWs are stored */
static inline bool dbg_sideload_ready(const struct dbg_sideload *t)
{
    return t->scan.state != DBG_SIDELOAD_V_SCANNING && (!DBG_TADFU_GATE || !t->ready || *t->ready);
}

/* The verification (above). begin: the window is empty and the target not ready until the scan is through; the candidate is [base, base + size), size 0 is a
 * scan that finds nothing. step: probes up to max_pages pages; true once the whole candidate has been probed, with the window set to the longest passing run
 * (or empty) and state DONE. The probe changes no byte of the candidate: it reads one byte of the page and writes it back. */
void dbg_sideload_scan_begin(struct dbg_sideload *t, u64 base, u64 size);
bool dbg_sideload_scan_step(struct dbg_sideload *t, u32 max_pages);

/* The translation granule one guarded touch covers, and that touch: a read and write-back of the byte at `at` (false, with *esr the fault's ESR_EL2, when it faults). dbg_sideload_scan.c. */
#define DBG_SIDELOAD_PROBE_PAGE 0x4000ULL
bool dbg_sideload_probe_byte(u64 at, u64 *esr);

/* A push is idle: no PAW for DBG_SIDELOAD_IDLE_MS since the last one and no complete_dfu: it is over as far as a script can tell (`wait tadfu`) */
static inline bool dbg_sideload_push_idle(const struct dbg_sideload *t, u64 now, u64 ticks_per_ms)
{
    return t->push.id && !t->push.done && !t->p.open && now >= t->push.last && now - t->push.last >= DBG_SIDELOAD_IDLE_MS * ticks_per_ms;
}

/* One whole request frame on portal 0x10 (the payload is w2 bytes): the reply length in k->b.tx, or 0 when it is not
 * ours (the caller sends the generic reply). */
u32 dbg_sideload_dispatch(struct dbg_link *k, const struct kis_hdr *h, const u8 *payload);
/* A PAW whose payload runs on past the end of the OUT completion that carries its header: true when we take it in parts. */
/* The parts: begin at the header, feed the payload bytes in arrival order, end when w2 of them are in (or the transfer
 * ended short). end returns the length of the reply to send in k->b.tx. */
void dbg_sideload_paw_begin(struct dbg_sideload *t, const struct kis_hdr *h);
void dbg_sideload_paw_feed(struct dbg_sideload *t, const u8 *p, u32 n);
u32 dbg_sideload_paw_end(struct dbg_link *k);
/* PAW echoes that wait for a reply slot: queue one, take the oldest. */
/* The oldest echo, when its slot has come (due <= now) */
/* The PAW that just ended: must its echo wait (older echoes queued, or the rate limit's slot is ahead)? *due is its slot. */
/* `kis tadfu rate`: the limit, the average measured from now (the bytes the push already has do not count against it) */
static inline void dbg_sideload_set_rate(struct dbg_sideload *t, u32 rate_kbs, u64 now)
{
    t->rate_kbs = rate_kbs;
    t->pace = (struct dbg_sideload_pace){now, t->push.bytes};
}
/* A push that is stuck: it is live (it has PAWs, no complete_dfu, no session end) and either a PAW has been open for DBG_SIDELOAD_WEDGE_MS with no byte
 * coming, or the host has not read an echo of ours for that long (in_wait_ms, from dwc3_in_wait_ms: a stock host reads every echo within milliseconds, it
 * cannot send its next PAW without it). A finished push is neither: its frames are all closed and its echoes all read, so the idle host that never sends
 * complete_dfu is not stuck. The debug loop recovers the USB link for one that is. */
#define DBG_SIDELOAD_WEDGE_MS 3000
/* The console lines: when the data bytes crossed the next DBG_SIDELOAD_PROGRESS_BYTES boundary since the last call, or (stall) a push has a PAW open or
 * is silent past DBG_SIDELOAD_STALL_MS without being complete, the text in buf (starting with a newline, ending with one) and its length; 0 for none. The
 * counters of the KIS dispatcher the caller owns are passed in. */
struct dbg_link_stats;
/* The doorbell register r (DBG_SIDELOAD_REG0..): 0 for any register not named above. */
/* A new host session, or the end of one (a bus reset, a disconnect, a link recovery): the open frame is gone, the echoes waiting for a reply slot are
 * dropped (they would reach the new session as replies nobody asked for), the rate limit's average starts over, and a push that has no complete_dfu is
 * aborted (dbg_sideload_push.aborted), whether it was running or had gone idle (the host's stock download never sends complete_dfu): it says nothing more on the
 * console, its numbers are final, and the next PAW is the first of a new push, so a retry (or a later push) never adds to the counts, the crc or the `wait
 * tadfu -n` bytes of the old one. The counters, the window and the rate limit stay. */

#endif
