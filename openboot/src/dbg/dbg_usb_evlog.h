/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The debug link's event log: what the DWC3 driver (dbg_dwc3.c) saw happen to the link, one record per event, for the main core to put on the screen.
 *
 * The debug core owns the link and the main core owns the screen. When the link dies the monitor and the console die with it, and the screen is the one
 * place left where the cause can be seen: the driver writes a record here at each of its events (disconnect, bus reset, link-state change, core restart
 * and who asked for it, endpoint command failure, lost events, session open and close), and the main loop (usb_ev.c) drains the ring into the UI's event
 * log. Header only: the producer's code is inlined into the debug core's objects (which reference nothing outside themselves), the consumer's into the
 * main core's.
 *
 * One producer (the debug core's thread of control), one consumer (the main loop). The ring is a power-of-two array and a free-running head; the
 * consumer keeps its own tail. A consumer that falls more than DWC3_EVLOG_N behind loses the oldest records and is told how many.
 */
#ifndef DBG_USB_EVLOG_H
#define DBG_USB_EVLOG_H

#include <stddef.h>
#include "types.h"

enum dwc3_ev_kind {
    DWC3_EV_NONE,
    DWC3_EV_CONNECT,      /* CONNECTDONE: a = DSTS.CONNECTSPD */
    DWC3_EV_BUS_RESET,    /* USBRST: n = resets */
    DWC3_EV_DISCONNECT,   /* DISCONN: a = the link state last seen, b = a session was up; n = disconnects */
    DWC3_EV_LINK,         /* ULSTCHNG: a = the state before, b = the state now; n = link-state changes */
    DWC3_EV_ERRATIC,      /* ErrticErr (the core's own PHY-level fault report): a = the link state; n = count */
    DWC3_EV_CMD_FAIL,     /* an endpoint command: a = the physical endpoint, b = 1 timed out / 0 answered with an error, c = the status, arg = the command word; n = timeouts */
    DWC3_EV_LOST,         /* the event ring overflowed, events were dropped: arg = bytes; n = overflows */
    DWC3_EV_RESTART,      /* the core is restarted (RUN_STOP pulsed, soft reset): a = DWC3_TRIG_*, b = the DWC3_RC_* cause when a = DWC3_TRIG_RECOVER; n = restarts */
    DWC3_EV_RESTART_FAIL, /* the bring-up of that restart failed, the watchdog retries: a = DWC3_TRIG_*, arg = the error; n = restarts */
    DWC3_EV_INIT,         /* dwc3_init ran: a = DWC3_TRIG_*, arg = 0 or the error */
    DWC3_EV_HALT,         /* dwc3_halt: the handover of the machine to a new image */
    DWC3_EV_SESSION_OPEN, /* SET_CONFIGURATION took (the KIS session starts): n = sessions */
    DWC3_EV_SESSION_CLOSE, /* the configuration ended: a = DWC3_END_*; n = sessions */
    DWC3_EV_RECONNECT,    /* the main core asked for a reconnect after a Type-C re-attach (dwc3_reconnect): a = DWC3_RECONN_* (the verdict), b = the USB2 PHY suspend bit was set (and cleared); n = reconnects done, arg = the restart's error */
    DWC3_EV_OUT_KICK,     /* the watchdog found the OUT endpoint started with no event for DWC3_OUT_KICK_MS and TRBs owned by the hardware, and issued UpdateTransfer: a = 0 answered / 1 failed (the endpoint is marked idle, the ring is armed again), arg = the HWO bitmask of the ring; n = kicks */
    DWC3_EV_IN_KICK,      /* the watchdog found an IN endpoint with data queued and nothing completed for DWC3_IN_KICK_MS: a = the physical endpoint (3 = EP 0x81, 5 = EP 0x82), b = DWC3_INK_*, c = the endpoint command's status, arg = the HWO bitmask of its ring; n = kicks and restarts of that endpoint */
    DWC3_EV_FROZEN,       /* both directions frozen (dwc3_frozen_due): the link is up, nothing completes either way; a diagnostic record (struct dwc3_frozen) was saved, the link is recovered: a = DWC3_FRZ_* bits (what held), arg = the OUT ring's HWO bitmask; n = frozen recoveries */
    DWC3_EV_N
};
/* DWC3_EV_FROZEN's a: why the endpoints were judged frozen besides the OUT side. */
enum { DWC3_FRZ_PUSH_WEDGED = 1, DWC3_FRZ_IN_QUEUE = 2 };
enum { DWC3_INK_UPDATE, DWC3_INK_UPDATE_FAILED, DWC3_INK_QUIET_RESTART, DWC3_INK_START_FAILED };

/* Who started a core restart or an init. */
enum dwc3_trigger {
    DWC3_TRIG_START,          /* dbg_runtime_init at the start of the debug core (or after its crash) */
    DWC3_TRIG_HANDOVER_ABORT, /* dbg_runtime_init after an aborted sideload handover */
    DWC3_TRIG_REENUM,         /* reenum_tick: no SET_CONFIGURATION within 2 s of a connect */
    DWC3_TRIG_RETRY,          /* dwc3_watchdog: the bring-up of the last restart failed */
    DWC3_TRIG_MONITOR,        /* `monitor usb reset` */
    DWC3_TRIG_RECOVER,        /* dwc3_recover (the cause is in the record) */
    DWC3_TRIG_REATTACH,       /* dwc3_reconnect: the main core saw a Type-C re-attach while the link was not a live session */
    DWC3_TRIG_VDM,            /* dwc3_reconnect_by(vdm): the debug-USB VDM arrived in hpm0 reg 0x4d (the link drops without a Type-C event) */
    DWC3_TRIG_N
};

/* What dwc3_reconnect did with a request (DWC3_EV_RECONNECT's a, and the mailbox's usb_rc_result). */
enum dwc3_reconn {
    DWC3_RECONN_DONE,       /* the core was restarted */
    DWC3_RECONN_LIVE,       /* declined: a configured session on a link in U0 */
    DWC3_RECONN_RESET_SEEN, /* declined: a bus reset has arrived since the attach, the host is enumerating */
    DWC3_RECONN_BUSY,       /* declined: a restart is pending, the watchdog's retry is the reconnect */
    DWC3_RECONN_DARK,       /* declined: a dark boot, the port stays dark */
    DWC3_RECONN_FAILED,     /* the restart ran and its bring-up failed (the watchdog retries) */
    DWC3_RECONN_N
};

/* Why a configuration ended. */
enum dwc3_end {
    DWC3_END_RESET,      /* a bus reset */
    DWC3_END_DISCONNECT, /* a disconnect */
    DWC3_END_RESTART,    /* the core was restarted */
    DWC3_END_HALT,       /* the handover halted the core */
    DWC3_END_RECONFIG,   /* a second SET_CONFIGURATION */
    DWC3_END_N
};

struct dwc3_evrec {
    u64 at;  /* CNTPCT ticks when the driver saw it */
    u32 n;   /* the counter the event bumped (the #n in the screen line) */
    u32 arg;
    u8 kind, a, b, c;
    u32 pad;
};
_Static_assert(sizeof(struct dwc3_evrec) == 24, "record size");

#define DWC3_EVLOG_N 32 /* a power of two */

/*
 * The bulk OUT endpoint's vital signs, for the main core's one line a second on the Logs page (usb_diag.c): published by the debug core's watchdog pass, every
 * wd_period_ms, whether or not the link is alive, so a stalled link still shows what its controller looks like. Written only by the debug core; seq is a seqlock
 * (odd while a write is in progress, the reader retries or drops the sample). Registers are read by the debug core, the one core that touches the controller.
 */
/* One IN endpoint's part (EP 0x81 = physical 3, EP 0x82 = physical 5). idle_ms is the time since its last completed TRB, DWC3_DIAG_NEVER for none yet. */
#define DWC3_DIAG_NEVER 0xffffffffu
struct dwc3_diag_in {
    u32 started, cmd_flagged;
    u32 used;         /* slots queued and not yet completed */
    u32 n_complete, n_notready;
    u32 hwo;          /* bit i: the ring's TRB i still has HWO set */
    u32 depcmd;       /* DEPCMD as read at that pass */
    u32 last_cmd, last_status, cmd_err; /* the last endpoint command and its status (DWC3_CMD_ST_TIMEOUT for a timeout), commands answered with an error */
    u32 idle_ms;
    u32 kicks, restarts, recovers; /* UpdateTransfers and restarts of the IN watchdog (DWC3_IN_KICK), dwc3_ep_recover runs */
};

struct dwc3_diag {
    u32 seq;
    u32 valid;        /* 1 once a pass has published */
    u32 ep2_started;  /* the OUT endpoint's transfer is running as far as the driver knows */
    u32 n_complete, n_notready; /* the OUT endpoint's counters (dbg_dwc3_ep) */
    u32 hwo;          /* bit i: OUT ring TRB i still has HWO set (the hardware owns it) */
    u32 depcmd, gevntcount, dsts; /* DEPCMD(2), GEVNTCOUNT(0) and DSTS as read at that pass; DSTS bit 22 is DEVCTRLHLT */
    u32 kicks;        /* UpdateTransfers the stuck-OUT watchdog issued (DWC3_OUT_UPDXFER) */
    u32 paws, echo_n, echo_max, deferred; /* the TADFU target's push (dbg_core.c fills them): PAW frames of the push, echoes waiting / deepest fill (0/0 when no sideload ran), replies deferred */
    /* the device-to-host side */
    struct dwc3_diag_in in[2]; /* EP 0x81, EP 0x82 */
    u32 out_idle_ms;  /* time since the last OUT completion of this configuration, DWC3_DIAG_NEVER for none */
    u32 configured;
    /* the KIS transmit side (dbg_core.c fills them) */
    u32 defer_len;    /* bytes of the reply held on DWC3_EBUSY, 0 for none */
    u32 pending;      /* replies sent and not yet read, with the held one */
    u32 ch_tx[2];     /* channel 0 (console) and 1 (monitor) bytes waiting for the host */
    u32 ch_flags[2];  /* bit 0 active (the host has touched it), bit 1 push on, bit 2 the host has read it since push went off */
    u32 con_behind;   /* the console has log bytes it has not moved into channel 0 yet */
    u32 push_busy;    /* a frame is in flight on EP 0x82 */
    u32 k_deferred, k_drop_busy, k_send_err, k_push, k_ebusy; /* kis counters, dwc3 in_ebusy */
    u32 unhandled, last_unhandled; /* events the driver does not handle (stats.unhandled) and the raw word of the last: a DEPEVT 0x04 on ep 3/5 is a FIFO under/overrun */
    u32 sq_n;         /* small replies queued behind the held one (DBG_LINK_SQ_N deep) */
    u32 push_writes, push_mask, push_rearms; /* host writes of the push-enable register, the last mask (bit c = channel c), pushes switched on again by kis_poll */
    /* OBLINK images (dbg_core.c usb_diag_pass): the engine's queue and byte counters, for the one-line `obl:` record (usb_diag_core.c); 0 elsewhere */
    u32 out_bytes, out_zero, out_xci, obl_fed; /* OUT bytes reaped, zero-length completions, XferComplete with nothing running, bytes handed to the engine */
    u32 out_rafail, out_cerr; /* OUT: refused re-arms, endpoint commands answered with an error */
    u32 out_xcfb, in_xcfb, obl_txmax, obl_acks; /* TRBs given back without an XferComplete (OUT, IN), the OBLink transmit queue's high water, PUSH_ACKs sent */
    u32 out_short, out_last, out_max; /* bulk OUT: completions ended by a short packet, bytes of the last completion, of the largest */
    u32 obl_frames, obl_bad_crc, obl_partial, obl_pdata, obl_porder; /* the OBLink engine: frames taken, CRC failures, abandoned partial frames, PUSH_DATA stored, PUSH_DATA answered ORDER */
    u32 ep0_state, ep0_n[5], ep0_last_nrdy, ep0_last_ev, setup_ph; /* EP0 state (enum dwc3_ep0_state), stage counters (dbg_dwc3.h ep0_n), the last NotReady and raw EP0 event, setup_ph packed 4 x u8 */
    u32 setup_n, setup_w[8]; /* control requests seen and the last four (8 raw bytes each, as two little-endian words), newest at (setup_n - 1) % 4 */
    u32 d_resets, d_disc, d_ulst, d_link, d_erratic, d_halted; /* bus resets, DISCONNs, link state changes, DSTS link state, erratic errors, bit0 OUT / bit1 IN halted */
    u32 obl_txq, obl_rx, obl_tx, obl_busy; /* bytes queued for the host, bytes received, bytes handed to the IN endpoint, EBUSY refusals of the IN queue */
};

/* The state of the controller when a frozen link was found, saved BEFORE the recovery restarts the core (the live link cannot carry it): the main core prints it
 * on the screen at once and again after the re-enumeration (usb_ev.c). dart_err/dart_win hold the raw words of the USB DART at +0x40..0x5c (the T8020-style error
 * block) and +0x1100..0x111c, the two windows dcp_probe.c's dart_regs already reads; their offsets are not interpreted here. dart_ok 0: not readable (no base, or
 * the guarded read faulted). */
#define DWC3_FROZEN_DART_WORDS 8
struct dwc3_frozen {
    u32 seq, valid; /* seqlock, as dwc3_diag */
    u32 n;          /* the frozen recovery this is (#n) */
    u32 why;        /* DWC3_FRZ_* */
    u32 gsts, dsts, gevntcount;
    u32 depcmd[3];  /* DEPCMD of physical endpoints 2 (OUT 0x01), 3 (IN 0x81), 5 (IN 0x82) */
    u32 hwo[3];     /* the rings' HWO bitmasks, same order */
    u32 used[2];    /* slots queued on 0x81 and 0x82 */
    u32 idle_ms[3]; /* time since the last completion: OUT, 0x81, 0x82 (DWC3_DIAG_NEVER for none) */
    u32 dart_ok;
    u32 dart_err[DWC3_FROZEN_DART_WORDS];
    u32 dart_win[DWC3_FROZEN_DART_WORDS];
};

struct dwc3_evlog {
    u32 head, pad; /* records written, free-running */
    struct dwc3_evrec rec[DWC3_EVLOG_N];
    struct dwc3_diag diag;
    struct dwc3_frozen frozen; /* the last frozen-link snapshot; valid == 0 for none */
};

/* Producer: the snapshot replaces the previous one. */
static inline void dwc3_frozen_publish(struct dwc3_evlog *l, const struct dwc3_frozen *src)
{
    u32 s;

    if (!l)
        return;
    s = l->frozen.seq;
    __atomic_store_n(&l->frozen.seq, s + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __builtin_memcpy((char *)&l->frozen + offsetof(struct dwc3_frozen, n), (const char *)src + offsetof(struct dwc3_frozen, n),
                     sizeof *src - offsetof(struct dwc3_frozen, n));
    l->frozen.valid = 1;
    __atomic_store_n(&l->frozen.seq, s + 2, __ATOMIC_RELEASE);
}

/* Consumer: a consistent copy, or false when there is none or the producer was writing (try again next time). */
static inline bool dwc3_frozen_read(const struct dwc3_evlog *l, struct dwc3_frozen *out)
{
    u32 s1 = __atomic_load_n(&l->frozen.seq, __ATOMIC_ACQUIRE);

    if (s1 & 1)
        return false;
    *out = l->frozen;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return out->valid && __atomic_load_n(&l->frozen.seq, __ATOMIC_RELAXED) == s1;
}

/* Producer. */
static inline void dwc3_diag_publish(struct dwc3_evlog *l, const struct dwc3_diag *src)
{
    u32 s;

    if (!l)
        return;
    s = l->diag.seq;
    __atomic_store_n(&l->diag.seq, s + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    l->diag.valid = 1;
    __builtin_memcpy((char *)&l->diag + offsetof(struct dwc3_diag, ep2_started), (const char *)src + offsetof(struct dwc3_diag, ep2_started),
                     sizeof *src - offsetof(struct dwc3_diag, ep2_started));
    __atomic_store_n(&l->diag.seq, s + 2, __ATOMIC_RELEASE);
}

/* Consumer: a consistent copy, or false when none was published yet or the producer kept writing (try again next time). */
static inline bool dwc3_diag_read(const struct dwc3_evlog *l, struct dwc3_diag *out)
{
    u32 s1 = __atomic_load_n(&l->diag.seq, __ATOMIC_ACQUIRE);

    if (s1 & 1)
        return false;
    *out = l->diag;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return out->valid && __atomic_load_n(&l->diag.seq, __ATOMIC_RELAXED) == s1;
}

/* Producer. A NULL log drops the record (the driver's host tests that do not look). */
static inline void dwc3_evlog_push(struct dwc3_evlog *l, u64 at, u32 kind, u32 a, u32 b, u32 c, u32 n, u32 arg)
{
    struct dwc3_evrec *r;
    u32 h;

    if (!l)
        return;
    h = l->head;
    r = &l->rec[h % DWC3_EVLOG_N];
    r->at = at;
    r->n = n;
    r->arg = arg;
    r->kind = (u8)kind;
    r->a = (u8)a;
    r->b = (u8)b;
    r->c = (u8)c;
    r->pad = 0;
    __atomic_store_n(&l->head, h + 1, __ATOMIC_RELEASE);
}

/*
 * Consumer: the next record from *tail on. Returns 1 with *out filled (and *tail moved past it), or 0 when there is none. *lost counts the records that were
 * overwritten before they could be read; it can be non-zero when 0 is returned, so the caller looks at it either way. A head behind the tail (the region was
 * cleared and the log started over) resynchronises silently.
 */
static inline int dwc3_evlog_take(const struct dwc3_evlog *l, u32 *tail, struct dwc3_evrec *out, u32 *lost)
{
    *lost = 0;
    for (;;) {
        u32 head = __atomic_load_n(&l->head, __ATOMIC_ACQUIRE);

        if ((s32)(head - *tail) < 0) {
            *tail = head;
            return 0;
        }
        if (head == *tail)
            return 0;
        if (head - *tail >= DWC3_EVLOG_N) { /* the slot of *tail is the one the producer writes next: skip to the oldest that is safe */
            u32 skip = head - *tail - (DWC3_EVLOG_N - 1);

            *tail += skip;
            *lost += skip;
        }
        *out = l->rec[*tail % DWC3_EVLOG_N];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        head = __atomic_load_n(&l->head, __ATOMIC_ACQUIRE);
        *tail += 1;
        if (head - (*tail - 1) >= DWC3_EVLOG_N) { /* overwritten while it was copied */
            *lost += 1;
            continue;
        }
        return 1;
    }
}

#endif
