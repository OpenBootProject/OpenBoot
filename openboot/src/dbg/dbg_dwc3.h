/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The debug core's DWC3 device driver (spec 5.3): no heap, no printf, no locks, every wait bounded.
 * Registers and TRBs are those of usb_dwc3_regs.h. This file holds the command layer, the core
 * bring-up, EP0 with enumeration, the bus events, the bulk pair (OUT ring, IN queue, stall recovery)
 * and the watchdog; the static instance lives in the DBG region.
 */

#ifndef DBG_DWC3_H
#define DBG_DWC3_H

#include "dbg/dbg_region.h"
#include "dbg/dbg_usb_evlog.h"
#include "types.h"
#include "usb_dwc3_regs.h"

#define DWC3_ETIMEDOUT (-110)
#define DWC3_EIO       (-5)
#define DWC3_EBUSY     (-16)
#define DWC3_ENOTCONN  (-107)

struct dbg_dwc3;

struct dbg_dwc3_cfg {
    u64 regs;      /* the DWC3 core's base: the DWC3_* offsets include the 0xc000 */
    u64 iova_base; /* what the controller sees at dma[0] */
    void *dma;     /* the DMA window: scratchpad, event ring, TRB rings and buffers */
    u32 dma_size;
    const struct dbg_tunables *tun;
    /* K8: which step resets the data toggle is open. NULL is ClearStall only; a function here runs
     * after ClearStall in dwc3_ep_recover and returns 0 or a DWC3_E*. */
    int (*toggle_reset)(struct dbg_dwc3 *d, u32 phys_ep);
    /* The hold module saw no debug host at power-on (HOLD_DARK): the core is brought up but RUN_STOP is never set, so the
     * port never presents the device and nothing can enumerate it. */
    u8 dark;
    u64 dart_base; /* the debug controller's DART (dart-usb0 reg[1]) for the frozen-link snapshot; 0: not read */
    /* Where the driver writes its events for the main core's screen (dbg_usb_evlog.h); NULL: none are kept. why: the DWC3_TRIG_* of this init. */
    struct dwc3_evlog *evlog;
    u8 why;
};

struct dbg_dwc3_ep {
    u8 num, dir, type, rsc_idx;
    u16 mps;
    bool started, halted, cmd_flagged;
    u64 cmd_deadline, last_progress;
    struct dwc3_trb *ring;
    u32 nring, enq, deq, armed;
    u32 n_complete, n_notready, n_short, n_stall, n_recover;
    /* the IN endpoints' watchdog and vital signs (DWC3_IN_KICK, dwc3_diag_fill): when the last TRB completed, the last endpoint command and its status
     * (DWC3_CMD_ST_TIMEOUT for a timeout), commands this endpoint was answered with an error, the quiet spell's baseline, its stage, kicks and restarts, failed starts in a row */
    u64 last_cmpl_at, seen_at;
    u32 last_cmd, last_status, n_cmd_err, seen_n, n_kick, n_restart, start_fail;
    u8 kick_stage;
    bool xc;         /* DWC3_IN_SIMPLE: the XferComplete event of the TRB in flight has been seen */
    u64 posted_at;   /* DWC3_IN_SIMPLE / DWC3_OUT_SIMPLE: when the TRB in flight was started */
    bool armed_chain; /* DWC3_OUT_CHAIN: the transfer now running is a chain (the mode at its arm), whatever out_chain says now */
    u32 n_bytes, n_zero, n_xcidle; /* OUT: bytes reaped, completions of length 0, XferComplete events with no transfer running */
    u32 n_rearm_fail; /* OUT: arms of the next TRB or chain that the controller refused */
    u32 n_xcfb;      /* DWC3_IN_SIMPLE / DWC3_OUT_SIMPLE: TRBs given back with no XferComplete event seen for 50 ms (the event-less fallback) */
    u32 last_len, max_len; /* OUT: the bytes of the last completed TRB and the largest one (what a host transfer looked like) */
    u32 tmo_row; /* this endpoint's commands that timed out in a row; an answered one (with a status or not) ends the run (dwc3_wedge_due) */
};
#define DWC3_CMD_ST_TIMEOUT 0x10

/* in_ebusy: dwc3_in_submit returned DWC3_EBUSY. recoveries: link recoveries (dwc3_recover); every one is also a restart. ulst: link-state-change events,
 * erratic: ErrticErr events (the core's own report of a PHY-level fault; counted and traced, no action is taken on them). */
struct dbg_dwc3_stats {
    u32 events, unhandled, evt_overflow, cmd_timeouts, resets, disconnects, restarts, in_ebusy, recoveries, ulst, erratic;
    u32 sessions;   /* SET_CONFIGURATIONs that took: the KIS sessions opened */
    u32 cmd_errors; /* endpoint commands the core answered with an error status */
    u32 reconnects; /* dwc3_reconnect requests that restarted the core */
};

/* Why the link was re-initialised (dwc3_recover); the names are what `[dbg] usb: recovered from <cause> (#n)` prints. */
enum dwc3_cause {
    DWC3_RC_NONE = 0,
    DWC3_RC_DISCONNECT, /* a DISCONN event ended a configuration: the port was reset or the cable pulled */
    DWC3_RC_NO_DATA,    /* a host that had sent requests configured the device again and sent none for DWC3_NO_DATA_MS */
    DWC3_RC_ENDPOINT,   /* endpoint commands kept timing out: the controller does not answer them */
    DWC3_RC_IN_STALL,   /* a reply on EP 0x81 sat unread for DWC3_IN_STALL_MS while the host kept sending requests */
    DWC3_RC_PUSH_STALL, /* a sideload push the upper layer found stuck (dbg_sideload.h, dbg_sideload_wedged) */
    DWC3_RC_FROZEN,     /* both directions frozen with the link up (dwc3_frozen_due): OUT and IN stopped at once; acts without DBG_USB_AUTORECOVER */
    DWC3_RC_N
};

/* A recovery is never closer than this to the last one (a pending one waits). */
#define DWC3_RECOVER_HOLDOFF_MS 1000
/* Consecutive endpoint commands that must time out, and how long an unread EP 0x81 reply must wait (with the host still sending), for a recovery. */
#define DWC3_CMD_FAIL_MAX 3
#define DWC3_IN_STALL_MS  3000
/* A host that has sent requests in this boot and, after its next SET_CONFIGURATION, sends none for DWC3_NO_DATA_MS: the link is re-initialised, at most
 * DWC3_NO_DATA_TRIES times in a row (a host that is simply gone, or that has no driver for us, is not chased for ever; one request ends the count). */
#define DWC3_NO_DATA_MS    5000
#define DWC3_NO_DATA_TRIES 0 /* off (hw 2026-11-13): an idle host that enumerates and opens no tty is normal; re-initialising it 5 s later dropped the
                                * device from the bus for good (runs after tadfu-p4: enumerated 23:18:59, gone 23:19:04, never back) */
/* DWC3_OUT_UPDXFER (build flag, default 1; the Makefile's DWC3_OUT_UPDXFER=0 turns it off): out_reap gives TRBs back to the hardware without a command, and
 * relied on one XferNotReady to make the controller look at them (hw 2026-11-13: sustained traffic, the OUT endpoint went quiet with the host NAKed for good).
 * With 1, an UpdateTransfer follows every re-arm while the transfer runs (what Linux's dwc3 does on every queue), and the watchdog issues one when the endpoint
 * has been started with no event for DWC3_OUT_KICK_MS (once per quiet spell) while the hardware owns TRBs of the ring and the host has talked. */
#ifndef DWC3_OUT_UPDXFER
#define DWC3_OUT_UPDXFER 1
#endif
#define DWC3_OUT_KICK_MS 2000
/* DWC3_OUT_KICK (build flag, default 1): the OUT watchdog's quiet-endpoint UpdateTransfer (out_kick_check); 0 leaves only the UpdateTransfer after each re-arm. */
#ifndef DWC3_OUT_KICK
#define DWC3_OUT_KICK 1
#endif

/* DWC3_IN_KICK (build flag, default 1; the Makefile's DWC3_IN_KICK=0 turns it off): the IN side of the stuck-OUT watchdog (hw 2026-11-13, image 59b0f8a: OUT kept
 * completing and the doorbell polls kept arriving while nothing came back on EP 0x81 or 0x82 any more). An IN endpoint that has data queued, is started and has
 * completed nothing for DWC3_IN_KICK_MS gets one UpdateTransfer per quiet spell; an error answer ends the transfer and starts the ring again (EndTransfer, the TRBs
 * written again from the slots, StartTransfer). EP 0x81 only, with the host seen sending since the reply was queued: another DWC3_IN_KICK_MS later the same restart. A
 * transfer that is not started and whose StartTransfer is answered with an error DWC3_IN_START_FAILS times in a row is ended first (the controller may still hold the
 * old one) and started again. */
#ifndef DWC3_IN_KICK
#define DWC3_IN_KICK 1
#endif
/* DWC3_IN_SIMPLE (build flag; the Makefile defaults it to 1 for OB_LINK=oblink, 0 otherwise): bulk IN 0x81 as the m1n1 gadget (usb_dwc3.c) drives its bulk IN: one TRB at a time,
 * HWO|LST|ISP_IMI, on ring[0], StartTransfer for each, the next started once the previous one's XferComplete has been seen. No ring, no link TRB, no UpdateTransfer, no kick:
 * hw 2026-12-03 (dfc2164) the ring path stopped completing after 10 TRBs and then nothing more reached the host. EP 0x82 and the KIS image keep the ring path. */
#ifndef DWC3_IN_SIMPLE
#define DWC3_IN_SIMPLE 0
#endif
/* DWC3_OUT_SIMPLE (build flag; the Makefile defaults it to 1 for OB_LINK=oblink, 0 otherwise): bulk OUT 0x01 as the m1n1 gadget (usb_dwc3_cdc_start_bulk_out_xfer) drives it: one TRB
 * of out_trb_size (16 KiB) at a time, HWO|LST|ISP_IMI on ring[0], StartTransfer, the next one started the moment the previous one completed (full or ended by a short packet)
 * and its bytes were handed to the receiver. No ring and no link TRB: hw 2026-12-03 (ce596b2f2) the 8-TRB ring pushed 2 MiB in 6.2 s with 24 % retransmitted, the same
 * symptom as the IN ring (stops at ring wraps, waits for the watchdog), which the one-TRB path cured. */
#ifndef DWC3_OUT_SIMPLE
#define DWC3_OUT_SIMPLE 0
#endif
/* DWC3_OUT_CHAIN (build flag; the Makefile defaults it to 1 for OB_LINK=oblink; it replaces DWC3_OUT_SIMPLE's path): bulk OUT 0x01 as ONE transfer of a chain of out_trbs TRBs (128 of 1 KiB in an
 * OBLink image, dbg_util.c), every TRB HWO|CSP|CHN|NORMAL|ISP_IMI (the observed behaviour's 0x41d form), the last one with LST|IOC. A short packet ends only its own TRB (CSP) and the core goes on
 * with the next one, so the device has a buffer armed while the debug core's loop is elsewhere: hw 2026-12-03 (85372ff22) macOS delivered the pushed frames in pieces of a few
 * hundred bytes, each its own short-packet transfer, and the one-TRB path re-armed once per piece, from the loop, about 0.7 ms later (1400 pieces/s). The chain is reaped
 * TRB by TRB (every loop pass: dwc3_poll), the bytes go to the receiver at once, and a new chain starts once the last TRB is done and its XferComplete seen. No link TRB, no
 * UpdateTransfer. */
#ifndef DWC3_OUT_CHAIN
#define DWC3_OUT_CHAIN 0
#endif
/* With DWC3_OUT_CHAIN=1 both OUT paths are built (DWC3_OUT_SIMPLE must be 1 too) and the monitor's `usb outmode simple|chain` picks one for the next arm; this is the mode at init. */
#ifndef DWC3_OUT_MODE_DEFAULT
#define DWC3_OUT_MODE_DEFAULT 0
#endif
#define DWC3_OUT_SIMPLE_SIZE 0x4000u /* the one-TRB path's TRB size; the buffer is out_trbs * out_trb_size = 128 KiB either way */
#define DWC3_IN_KICK_MS     2000
#define DWC3_IN_START_FAILS 2

/* What the IN watchdog does now, pure: 0 nothing, 1 UpdateTransfer, 2 end the transfer and start the ring again. The endpoint is started, has used > 0 slots queued,
 * the hardware owns the oldest TRB (head_hwo) and completed nothing for quiet_ms; stage is 0 before a kick, 1 after it, 2 after the restart; host_alive: the host has sent
 * since the oldest reply was queued (only EP 0x81 passes it). */
static inline int dwc3_in_stage_due(bool started, u32 used, bool head_hwo, u64 quiet_ms, u32 stage, bool host_alive)
{
    if (!started || !used || !head_hwo)
        return 0;
    if (stage == 0 && quiet_ms >= DWC3_IN_KICK_MS)
        return 1;
    if (stage == 1 && host_alive && quiet_ms >= 2 * DWC3_IN_KICK_MS)
        return 2;
    return 0;
}

/* The decision of the watchdog's kick, pure: the OUT transfer is started, the host has sent before, the hardware owns TRBs (hwo is the ring's mask), nothing happened
 * on the endpoint for quiet_ms, and this quiet spell has not been kicked yet. */
static inline bool dwc3_out_kick_due(bool started, bool host_talked, u32 hwo, u64 quiet_ms, bool kicked)
{
    return started && host_talked && hwo && !kicked && quiet_ms >= DWC3_OUT_KICK_MS;
}

/* DWC3_FROZEN_RECOVER (build flag, default 1; the Makefile's DWC3_FROZEN_RECOVER=0 turns it off): the "both directions frozen" cause of link_fault (hw 2026-11-14,
 * push-10mbs: at the first TADFU push of a boot a partial OUT transfer timed out on the host while both IN endpoints stopped in the same ~90 ms, the link stayed
 * in U0 and neither IN_STALL (needs host activity since the reply) nor the watchdog's kicks nor DBG_USB_AUTORECOVER=0's absent restart could bring it back). It
 * is its own switch because DBG_USB_AUTORECOVER stays 0 in images. Action: a diagnostic snapshot is saved (dwc3_frozen), then dwc3_recover re-enumerates, so the
 * host's deviceinterfaced gets a fresh device with an empty command queue. */
#ifndef DWC3_FROZEN_RECOVER
#define DWC3_FROZEN_RECOVER 1
#endif
#define DWC3_FROZEN_MS         3000  /* the OUT side and the IN side each quiet this long */
#define DWC3_FROZEN_HOLDOFF_MS 30000 /* at most one frozen recovery in this time */

/* The inputs of the decision (dwc3_frozen_due), all read by link_fault. out_hwo: the OUT ring's HWO bitmask; out_quiet_ms: since the last OUT completion of this
 * configuration (the OUT side counts only when the host has sent in it: out_seen); push_wedged: the TADFU target's dbg_sideload_wedged; in_used/in_quiet_ms: slots
 * queued on EP 0x81 (0) and 0x82 (1) and the time since each last completed one (counted from the first slot queued while idle); since_last_ms: since the last
 * frozen recovery, 0xffffffff for none. */
struct dwc3_frozen_in {
    bool configured, u0, out_seen, push_wedged;
    u32 out_hwo, in_used[2], since_last_ms;
    u64 out_quiet_ms, in_quiet_ms[2];
};

/* Pure. Returns 0 for not frozen, else DWC3_FRZ_* bits saying what held next to the OUT side: the link is up (configured, U0), the host has sent in this
 * configuration and the hardware owns OUT TRBs but nothing completed for DWC3_FROZEN_MS, AND either a live TADFU push stopped making progress or an IN queue
 * has been non-empty with nothing read for DWC3_FROZEN_MS. It does not ask whether the host has sent since a reply was queued (that is what IN_STALL does, and
 * what a frozen OUT side can never satisfy). Not within DWC3_FROZEN_HOLDOFF_MS of the last one. */
static inline u32 dwc3_frozen_due(const struct dwc3_frozen_in *s)
{
    u32 why = 0;

    if (!s->configured || !s->u0 || !s->out_seen || !s->out_hwo || s->out_quiet_ms < DWC3_FROZEN_MS)
        return 0;
    if (s->since_last_ms < DWC3_FROZEN_HOLDOFF_MS)
        return 0;
    if (s->push_wedged)
        why |= DWC3_FRZ_PUSH_WEDGED;
    for (u32 i = 0; i < 2; i++)
        if (s->in_used[i] && s->in_quiet_ms[i] >= DWC3_FROZEN_MS)
            why |= DWC3_FRZ_IN_QUEUE;
    return why;
}

/* DWC3_WEDGE_RECOVER (build flag, default 1; -DDWC3_WEDGE_RECOVER=0 turns it off): the "endpoint stall" cause of link_fault acts without DBG_USB_AUTORECOVER
 * (hw 2026-11-13, cpu-raise-3b, image 2853b6b: the IN watchdog's EndTransfer on EP 0x81 never completed, and the next ones timed out once a second for ever,
 * `WARN endpoint 3 command 0x8 timed out`, while the console's EP 0x82 commands kept being answered, so the controller-wide count never reached
 * DWC3_CMD_FAIL_MAX). A DEPCMD whose CMDACT stays set is not cleared by anything the endpoint can be sent; the soft reset of dwc3_recover is the cure. */
#ifndef DWC3_WEDGE_RECOVER
#define DWC3_WEDGE_RECOVER 1
#endif
#define DWC3_WEDGE_HOLDOFF_MS 30000 /* at most one such recovery in this time: a reset that does not cure it is not repeated every few seconds */

/* Pure. True when commands time out DWC3_CMD_FAIL_MAX times in a row, on the controller as a whole (cmd_fail) or on one endpoint (ep_row: the longest run of
 * any endpoint), and the last such recovery is DWC3_WEDGE_HOLDOFF_MS ago (since_last_ms, 0xffffffff for none). */
static inline bool dwc3_wedge_due(u32 cmd_fail, u32 ep_row, u32 since_last_ms)
{
    return (cmd_fail >= DWC3_CMD_FAIL_MAX || ep_row >= DWC3_CMD_FAIL_MAX) && since_last_ms >= DWC3_WEDGE_HOLDOFF_MS;
}

/* The causes of the last DWC3_REC_LOG recoveries are kept for dwc3_recovery_take. */
#define DWC3_REC_LOG 8

/* EP0 control transfer stages (spec 5.3). The handled requests have no OUT data stage, so
 * EP0_DATA_OUT is never entered. */
enum dwc3_ep0_state { EP0_SETUP, EP0_DATA_IN, EP0_DATA_OUT, EP0_STATUS_IN, EP0_STATUS_OUT };

struct dwc3_ctl_dma; /* EP0's TRBs and buffers, in the DMA window */

#define DWC3_IN_QUEUE_MAX 16 /* the most IN slots tun->in_queue may ask for */
#define DWC3_IN_MAX_LEN   0x9000 /* the longest dwc3_in_submit: explore 0x8014 and component 0x6014 fit */
/* The longest dwc3_push_submit. A K46 push frame of the default payload is DBG_CHAN_PUSH_FRAME_MAX less 4
 * (0xffc) bytes, and four 0x9000 slots would not fit the 0x58000 DMA window next to the reply queue.
 * A push frame may not exceed it (dwc3_push_submit returns DWC3_EIO, the frame is not queued), so
 * callers size their frames below it: header 12 and trailer 8 leave 0x1fec bytes of data. */
#define DWC3_PUSH_MAX_LEN 0x2000

/* One IN endpoint's slots: the ones in flight are the `used` before `head`. */
struct dbg_dwc3_inq {
    u8 *buf; /* tun->in_queue buffers of the slot size, one per slot */
    u64 iova;
    u32 slot_size;
    u16 len[DWC3_IN_QUEUE_MAX]; /* by slot */
    u32 head, used;
    u8 posted; /* DWC3_IN_SIMPLE: 0 no TRB in flight, 1 the oldest slot's data TRB, 2 its zero-length TRB */
};

/* A bulk OUT completion: len bytes at data, valid until fn returns. short_pkt is set when the TRB
 * did not fill, which is the end of the host's transfer. */
typedef void (*dwc3_rx_fn)(void *ctx, const u8 *data, u32 len, bool short_pkt);

struct dbg_dwc3 {
    u64 regs;
    const struct dbg_tunables *tun;
    u8 *dma;
    u64 iova;
    u32 dma_size, dma_used;
    volatile u32 *evt; /* the event ring, in the DMA window */
    u32 evt_pos;       /* byte offset of the next event */
    struct dbg_dwc3_ep ep[DWC3_ENDPOINTS_NUM]; /* by physical endpoint: 0 EP0 OUT, 1 EP0 IN, 2 bulk OUT, 3 bulk IN, 5 bulk IN push */
    struct dbg_dwc3_stats stats;
    void *scratch;
    u64 scratch_iova, evt_iova;
    struct dwc3_ctl_dma *ctl;
    u8 *out_buf; /* tun->out_trbs buffers of tun->out_trb_size, one per OUT TRB */
    struct dbg_dwc3_inq in;   /* bulk IN 0x81, the replies: slots of DWC3_IN_MAX_LEN */
    struct dbg_dwc3_inq push; /* bulk IN 0x82, the KIS push frames: slots of DWC3_PUSH_MAX_LEN */
    dwc3_rx_fn rx;
    void *rx_ctx;
    int (*toggle_reset)(struct dbg_dwc3 *d, u32 phys_ep);
    enum dwc3_ep0_state ep0_state;
    bool configured;
    bool dtr; /* OBLINK: the host's last SET_CONTROL_LINE_STATE had DTR */
    bool ep0_out_data; /* the control request in flight has an OUT data stage (SET_LINE_CODING): its status stage is the three-stage one */
    u32 setup_n; /* SETUP packets seen since dwc3_init */
    u8 line_coding[7]; /* CDC line coding as the host last set it (9600 8N1 until then), read back by GET_LINE_CODING */
    u8 setup_ph[4]; /* per logged SETUP: bit0 seen, bit1 data-stage NotReady, bit2 data stage done, bit3 status NotReady (status TRB issued), bit4 status done */
    u32 ep0_n[5]; /* SETUPs completed, data NotReady, data done, status NotReady, status done */
    u32 ep0_last_nrdy, ep0_last_ev; /* the last EP0 XferNotReady (ep << 8 | status) and the last raw EP0 event word */
    u8 setup_log[4][8]; /* the last four, newest at (setup_n - 1) % 4: the host's control requests, for the screen's `obl:` record */
    u8 speed; /* DSTS.CONNECTSPD at the last CONNECTDONE */
    void (*config_hook)(void *ctx, bool configured);
    void *config_ctx;
    u64 connect_at;   /* when the last CONNECTDONE came; 0 until one does, and again after a restart */
    u32 reenum_tries; /* re-enumerations done since dwc3_init */
    bool reenum_done; /* a SET_CONFIGURATION has succeeded since dwc3_init: never re-enumerate again */
    bool out_chain; /* DWC3_OUT_CHAIN image: the OUT mode for the next arm, `usb outmode simple|chain` (DWC3_OUT_MODE_DEFAULT at init) */
    bool restart_pending; /* dwc3_restart failed and the link is down: dwc3_watchdog tries again at restart_at */
    u64 restart_at;
    u8 dark; /* dbg_dwc3_cfg.dark */
    /* both-directions-frozen supervision (dwc3_frozen_due): kept across restarts like stats */
    u64 dart_base;      /* dbg_dwc3_cfg.dart_base */
    bool push_wedged;   /* the upper layer's dbg_sideload_wedged, set before each dwc3_watchdog (dwc3_set_push_wedged) */
    u32 frozen_n;       /* frozen recoveries so far */
    u64 frozen_at;      /* when the last one began, 0 for none */
    u32 frozen_why;     /* DWC3_FRZ_* of the one link_fault just found, for dwc3_watchdog's snapshot */
    u32 wedge_n;        /* endpoint-stall recoveries made without DBG_USB_AUTORECOVER (DWC3_WEDGE_RECOVER), kept across restarts */
    u64 wedge_at;       /* when the last one began, 0 for none */
    /* link supervision (dwc3_watchdog, dwc3_recover) */
    u8 link_state;     /* the link state at the last ULSTCHNG event or watchdog read (DWC3_LINK_STATE_*) */
    u32 pend_cause;    /* a recovery is due at pend_at (DWC3_RC_*): set by a DISCONN that ended a configuration, 0 for none */
    u64 pend_at;
    u64 cfg_at;        /* when the current configuration came */
    bool host_talked;  /* an OUT completion has been returned since dwc3_init: there is a host that sends requests */
    u32 futile;        /* DWC3_RC_NO_DATA recoveries since the host last sent a request */
    u32 cmd_fail;      /* endpoint commands that timed out in a row; any command that is answered clears it */
    u64 out_at;        /* when the last OUT completion of this configuration was returned, 0 for none */
    u64 recover_at;    /* when the last recovery began, for the hold-off */
    u32 rec_reported;  /* recoveries dwc3_recovery_take has handed out */
    u8 rec_cause[DWC3_REC_LOG]; /* the cause of recovery n is rec_cause[(n - 1) % DWC3_REC_LOG] */
    struct dwc3_evlog *evlog; /* dbg_dwc3_cfg.evlog */
    bool clear_susp;  /* dwc3_reconnect: core_start clears the USB2 PHY suspend bit before RUN_STOP */
    bool susp_was;    /* that bit read set at the last such clear */
    /* the stuck-OUT watchdog (DWC3_OUT_UPDXFER): the OUT endpoint's n_complete + n_notready as last seen, since when, whether this quiet spell has been kicked, kicks done */
    u32 out_seen_n;
    u64 out_seen_at;
    bool out_kicked;
    u32 out_kicks;
    u32 last_unhandled; /* the raw event word of the last event counted in stats.unhandled */
};

/* Fills the controller's part of the vital signs the main core prints (dbg_usb_evlog.h struct dwc3_diag); the caller adds the TADFU fields and publishes. Reads
 * DEPCMD(2), GEVNTCOUNT(0) and DSTS and the OUT ring's TRBs; writes nothing. */
void dwc3_diag_fill(struct dbg_dwc3 *d, struct dwc3_diag *out);

/* Resets the core and brings it up as a high-speed device with EP0 configured and SETUP armed, then
 * sets RUN_STOP. 0, or DWC3_EIO (no DWC3 at cfg->regs, or the DMA window is too small) or
 * DWC3_ETIMEDOUT. */
int dwc3_init(struct dbg_dwc3 *d, const struct dbg_dwc3_cfg *cfg, u64 now);

/* One endpoint command, synchronously: 0, DWC3_EIO (status bits 15:12) or DWC3_ETIMEDOUT. On a
 * timeout the endpoint is left not started and flagged (cmd_flagged) for the watchdog. cmd is the
 * DWC3_DEPCMD_* code; EndTransfer gets HIPRI_FORCERM and the resource index added. */
int dwc3_depcmd(struct dbg_dwc3 *d, u32 phys_ep, u32 cmd, u32 p0, u32 p1, u32 p2);

/* Drains the event ring: EP0 and the bus events are handled, every other event is counted in
 * stats.unhandled. */
void dwc3_poll(struct dbg_dwc3 *d, u64 now);

/* True from a successful SET_CONFIGURATION(1), which has configured the bulk endpoints and armed
 * all tun->out_trbs OUT TRBs. */
bool dwc3_configured(const struct dbg_dwc3 *d);
/* The OUT mode (see DWC3_OUT_CHAIN): takes effect at the next arm of the OUT transfer. Returns false in an image with one path only. */
static inline bool dwc3_set_out_mode(struct dbg_dwc3 *d, bool chain)
{
    if (!DWC3_OUT_CHAIN || !DWC3_OUT_SIMPLE)
        return false;
    d->out_chain = chain;
    return true;
}

static inline bool dwc3_out_mode(const struct dbg_dwc3 *d)
{
    return d->out_chain;
}

/* fn(ctx, true) runs after every SET_CONFIGURATION(1) that succeeds, fn(ctx, false) when a bus
 * reset, a disconnect or a restart ends a configuration: the mux starts over. dwc3_init clears the
 * hook, so set it after that. */
void dwc3_set_config_hook(struct dbg_dwc3 *d, void (*fn)(void *ctx, bool configured), void *ctx);

/* fn runs from dwc3_poll for every bulk OUT completion, in order. dwc3_init clears it; with none,
 * the bytes are dropped. */
void dwc3_set_rx(struct dbg_dwc3 *d, dwc3_rx_fn fn, void *ctx);

/* Copies len <= DWC3_IN_MAX_LEN bytes into a free IN slot and queues them, with a zero-length
 * packet after them when len is a non-zero multiple of the maxpacket. 0, DWC3_EBUSY (no free slot,
 * counted in stats.in_ebusy; never waits), DWC3_ENOTCONN (not configured) or DWC3_EIO (len too
 * long). A slot is free again when the host has read it. */
int dwc3_in_submit(struct dbg_dwc3 *d, const void *data, u32 len);

/* Free IN slots: 0 to tun->in_queue. */
u32 dwc3_in_free(const struct dbg_dwc3 *d);
/* Replies on EP 0x81 the host has not read yet: the slots in flight, after reaping the ones whose TRBs the hardware
 * finished (without waiting for their events). 0 means every reply sent so far has completed. */
u32 dwc3_in_pending(struct dbg_dwc3 *d);

/* Push IN on EP 0x82 (physical 5), separate from the 0x81 reply queue, with tun->in_queue slots of
 * DWC3_PUSH_MAX_LEN and one frame in flight at a time. Same contract as dwc3_in_submit: 0, DWC3_EBUSY
 * (a frame is still in flight, never waits; not counted in stats.in_ebusy), DWC3_ENOTCONN or DWC3_EIO
 * (len > DWC3_PUSH_MAX_LEN: the frame is never queued and a retry does not help). */
int dwc3_push_submit(struct dbg_dwc3 *d, const void *data, u32 len);

/* 1 when dwc3_push_submit can take a frame, 0 while one is in flight. */
u32 dwc3_push_free(const struct dbg_dwc3 *d);

/* Stall recovery of bulk endpoint phys_ep (2, 3 or 5): EndXfer, ClearStall, the K8 step, the TRBs
 * posted again, StartXfer. The endpoint is flagged for another try if a command fails. */
void dwc3_ep_recover(struct dbg_dwc3 *d, u32 phys_ep, u64 now);

/* Spec 5.2 watchdog items 1 to 4, for the caller to run every tun->wd_period_ms: OUT TRBs the
 * hardware finished are returned, a flagged endpoint is recovered, EP0 stuck for tun->ep0_stuck_ms is
 * ended and stalled, and a GEVNTCOUNT beyond the ring is resynced. Also the bounded re-enumeration:
 * with no SET_CONFIGURATION 2 s after a connect, and none ever, RUN_STOP is pulsed (dwc3_restart), at
 * most 5 times since dwc3_init. A restart whose bring-up failed is tried again here every second. */
void dwc3_watchdog(struct dbg_dwc3 *d, u64 now);

/* The handover of the machine to a new image: ends the transfers, clears RUN_STOP, waits (bounded) for the core to halt, resets the device side
 * and masks its events. The host sees the device gone and the controller runs nothing; nothing brings it back but dbg_runtime_init. */
void dwc3_halt(struct dbg_dwc3 *d);

/* Ends the transfers, clears RUN_STOP, waits (bounded) for the core to halt, resets it and brings it up
 * again; the host enumerates anew. 0 or the error of the bring-up, which sets restart_pending: dwc3_watchdog
 * then calls this again every second until it works. The only RUN_STOP clear: `monitor usb reset` and the
 * watchdog's re-enumeration and retry call it. This one is the monitor's (the event log says DWC3_TRIG_MONITOR);
 * dwc3_restart_by names the trigger. */
int dwc3_restart(struct dbg_dwc3 *d, u64 now);
int dwc3_restart_by(struct dbg_dwc3 *d, u64 now, u32 trigger);

/* A configured session on a link in U0: nothing restarts it from outside (dwc3_reconnect, usb_reconnect_core.c). */
static inline bool dwc3_session_live(bool configured, u32 link)
{
    return configured && link == DWC3_LINK_STATE_U0;
}

/* The main core's request after a Type-C re-attach (mailbox usb_rc_*; the main core's decision is usb_reconnect_core.c): the same restart as `monitor usb reset`
 * (dwc3_restart_by, event DWC3_TRIG_REATTACH) with the USB2 PHY suspend bit cleared before RUN_STOP (usb_dwc3.c clears it in the host path's reset and tunables),
 * so the controller sees the host that attaches next. Refused, with the DWC3_RECONN_* verdict and no register touched beyond the link-state read, when the boot is
 * dark, a restart is pending, a configured session is live on a link in U0 (the link state is read from DSTS here), or stats.resets differs from
 * resets_at_attach (the host's bus reset has come: the attach is working). Writes one DWC3_EV_RECONNECT record either way. */
int dwc3_reconnect(struct dbg_dwc3 *d, u64 now, u32 resets_at_attach);
/* The same for the debug-USB VDM (vdm true, event DWC3_TRIG_VDM): a configured session on a link in U0 is not declined (the VDM glitches the USB2 lines and the
 * restart is the recovery); dark, pending and a bus reset since resets_at_attach still are. */
int dwc3_reconnect_by(struct dbg_dwc3 *d, u64 now, u32 resets_at_attach, bool vdm);

/* Brings the link up again from nothing, for a cause (DWC3_RC_*): the transfers end (not while the controller does not answer commands), RUN_STOP clears, the
 * core soft-resets and is initialised again as in dwc3_init, and the host enumerates anew; the configuration hook is called with false if a configuration
 * was live, which starts every layer above over (KIS, console, monitor stub, the TADFU target's open push). Counted in stats.recoveries, traced, and
 * reported once through dwc3_recovery_take. Runs from dwc3_watchdog on a DISCONN that ended a configuration, on DWC3_CMD_FAIL_MAX endpoint commands timing
 * out in a row, on an EP 0x81 reply the host did not read for DWC3_IN_STALL_MS while it kept sending requests, and on a host that had talked and is silent
 * for DWC3_NO_DATA_MS after its next configuration; the debug loop calls it for a push it finds stuck. A bus reset alone is not one (the host resets the bus
 * as part of every enumeration; bus_reset starts the session over), and neither is a host that is quiet (link suspended) or that simply does not read or
 * does not send: none of them is a fault (tests reenum_stops_after_configure, host_not_reading_is_not_fault). 0, or the error of the bring-up
 * (restart_pending: dwc3_watchdog goes on trying). Never waits on the old link: every wait in it is bounded. */
int dwc3_recover(struct dbg_dwc3 *d, u64 now, u32 cause);
/* The next recovery not yet reported, oldest first: true with its cause and its number n (stats.recoveries counts to it); false when there is none. A
 * reader that falls more than DWC3_REC_LOG behind loses the oldest. */
bool dwc3_recovery_take(struct dbg_dwc3 *d, u32 *cause, u32 *n);
/* "disconnect", "bus reset", ...; "?" for a number that is no cause. */
const char *dwc3_cause_name(u32 cause);
/* How long the oldest reply on EP 0x81 has been waiting for the host to read it, ms; 0 when none waits. */
u32 dwc3_in_wait_ms(struct dbg_dwc3 *d, u64 now);
/* The link is suspended or resuming (the host is not expected to move data). Read at the last watchdog. */
bool dwc3_link_quiet(const struct dbg_dwc3 *d);

#endif
