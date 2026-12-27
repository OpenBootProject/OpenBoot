/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx.h: one external DCP session per dcpext instance (dcpext0..3; dcpext0 is XDR A over the TB5 DP tunnel; make TB_DP_VIDEO=1 only). It is dcp_zc.c's HW-proven
 * internal-panel recipe on another instance, copied (dcp_zc.c stays untouched): RTKit bring-up of the running dcpext0, the AFK rings of
 * disp0-service (endpoint 0x23) and of the DP port service `dcpdptx-port-epic` (endpoint found by announce, 0x2c expected), the
 * iBoot-interface commands (dcp_zc_proto.c builders), the DART maps in iBoot's locked, populated tables (dcp_zc_dart.c math; leaves only
 * in empty slots, nothing written to a DART register but the TLB command), and the responder for the DCP -> AP port calls.
 *
 * Every MMIO access goes through the caller's dcpx_io (tbmon_dp.c binds it to the allow-list accessors); dcpx.c itself calls no MMIO
 * primitive (tests/dbg_host/check_tbdp_access.sh). DRAM (the pool, the rings, the DART tables) is reached directly after an AT S1E2
 * check, as dcp_zc does.
 *
 * Never sent: a second AP_PWR_STATE, a power-off or shutdown message, set_power(0), set_surface. Never done: a DART register write
 * other than the TLB flush, a change of a DART entry this code did not write (W3 clears only its own slot leaves, exact PA match), a leaf outside this session's
 * pool, framebuffer or an admitted slot range of the display's slot window.
 * Launch latch: dcpx_attached() is true from the first DART leaf of the attach until reset; uefi_launch refuses every guest while it is.
 */
#ifndef DCPX_H
#define DCPX_H

#include "types.h"
#include "dcpx/dcpx_proto.h"
#include "dcpx/dcpx_txq.h"

/* four sessions: dcpext0..3, each with its own DARTs, pool, tables and rings (dcpx_sess.h holds the state) */
#define DCPX_NSESS 4
struct dcpx_sess;

/* session n (0..3), NULL for any other n */
struct dcpx_sess *dcpx_sess(unsigned n);

/* MMIO of the session: 0 on success, < 0 when the access was refused or faulted (nothing was done; the session stops) */
struct dcpx_io {
    int (*rd32)(u64 pa, u32 *v);
    int (*wr32)(u64 pa, u32 v);
    int (*rd64)(u64 pa, u64 *v);
    int (*wr64)(u64 pa, u64 v);
    void (*line)(const char *s); /* one trace line (console + the monitor's answer) */
    /* the SoC's values (the per-SoC caller fills them, from its allow table): ADT reg[0] of the dcpext ASC and of its two DARTs, and
     * the DART compatible string; an ADT that says otherwise refuses the session */
    u64 asc_reg0, dart_dcp, dart_disp;
    const char *dart_compat;
};

/* The responder of the DCP -> AP port calls. call() fills the answer; a return < 0 means: the reply (with a.retcode != 0 set by the
 * handler) is still sent, then the session stops (pump returns < 0). syslog() sees every decoded DCP syslog line. */
struct dcpx_handler {
    void *ctx;
    int (*call)(void *ctx, const struct dcpx_call *c, struct dcpx_answer *a);
    void (*syslog)(void *ctx, const char *line);
};

enum {
    DCPX_STEP_POOL = 2,
    DCPX_STEP_SETUP,     /* 3 ADT, both DARTs, the ASC (running) */
    DCPX_STEP_PMAP,      /* 4 */
    DCPX_STEP_HELLO,     /* 5 */
    DCPX_STEP_BOOT,      /* 6 */
    DCPX_STEP_RING,      /* 7 */
    DCPX_STEP_ANNOUNCE,  /* 8 */
    DCPX_STEP_OPEN,      /* 9 */
};

#define DCPX_F_EP24 0x10u    /* also start endpoint 0x24 (controller services, U9) */
#define DCPX_F_ECHO 0x20u    /* an unknown port call is echoed with retcode 0 instead of stopping the session */
/* no-wait mode of dcpx_service (for an EL2 tick): a frame that finds the A2I mailbox full is queued (depth DCPX_TXQ_DEPTH) and sent first at the
 * next service call, a doorbell takes the place of the endpoint's waiting one, and a port call is read only when its reply has room; no budget loop; the session's log lines go to a ring
 * (dcpx_lring) instead of the console. attach, pump, port_send and mode keep their waits and their console lines in every mode. */
#define DCPX_F_NOWAIT 0x40u

struct dcpx_info {
    int attach_rc;          /* 0 ok, -step, 1 = never run */
    u64 asc, pool, pool_iova, fb, fb_len, fb_iova;
    u64 dcp_l0, disp_l0;
    u32 dcp_sid, disp_sid, protect_dcp, protect_disp;
    u32 epmap[8];
    u8 port_ep, disp_ep;
    int port_ch, disp_ch;
    u32 calls, unknown_calls, syslog_lines, tables;
    u32 rx_held;    /* times a port call stayed in the ring because its reply had no room */
    u32 unanswered; /* port calls whose reply could not be built or placed (no-wait mode: the session goes on) */
    u32 revived, rx_dropped; /* dcpx_revive: how often, and the bytes of ring that were given up */
    u32 defer_busy; /* port calls refused with retcode 1 because another one was still deferred */
    u32 msgs; /* mailbox messages handled (every endpoint), for the idle service's progress line */
    u8 slot_win; /* W3: bit 0 the slot IOVA window is free in dart-dcpext, bit 1 in dart-dispext (dcpx_slot_window_probe); 0 = not probed or not free */
};

/* read-only probe for `tb dpx state` S1 / S1b: both DARTs' TCR / TTBR / PROTECT / enable / errors (through io) and walks of iBoot's
 * tables for a free pool and framebuffer IOVA. Prints its lines through io->line. 0 or -1. */
int dcpx_probe(struct dcpx_sess *s, const struct dcpx_io *io);

/* Hand the session its attach pool (4 MiB, 2 MiB aligned, from the heap) before attach: the EL2 image reserves the pools ahead of the launch window
 * check and the heap snapshot so that nothing allocates after them. attach then uses it instead of its own allocation (every check of the
 * address still runs). A session that already attached keeps its pool. */
#define DCPX_POOL_SIZE  (4ull << 20)
#define DCPX_POOL_ALIGN (2ull << 20)
void dcpx_pool_give(struct dcpx_sess *s, void *pool);
/* the pool given, or 0 */
u64 dcpx_pool_given(const struct dcpx_sess *s);

/* S2-S9 once per boot (the result is cached; a second call returns it without touching the DCP). 0 or -step. */
int dcpx_attach(struct dcpx_sess *s, const struct dcpx_io *io, const struct dcpx_handler *h, u32 flags);
/* the same with a shorter time budget: every wait of the attach ends at it at the latest (15 s is the most) */
int dcpx_attach_within(struct dcpx_sess *s, const struct dcpx_io *io, const struct dcpx_handler *h, u32 flags, u32 budget_ms);
const struct dcpx_info *dcpx_info(const struct dcpx_sess *s);
/* the launch latch: true when ANY session is latched (from its first DART leaf until reset) */
bool dcpx_attached(void);

/* An AP -> DCP call on the port service (displayRequest 6, displayRelease 7, hpd 8, connectTo 0x0b, validateConnection 0x0c): sent,
 * then the reply waited for (2 s, port calls of the DCP are answered meanwhile) and its magic / group / command checked. *echo gets the
 * first 8 data bytes of the reply (attribute word) when not NULL. 0, or a reason > 0 (printed by the caller). */
int dcpx_port_send(struct dcpx_sess *s, unsigned op, u64 word, int hpd, u64 *echo);

/* No-wait post of the same port call (DCPX_F_NOWAIT sessions only): the frame of dcpx_port_send, sent through the no-wait tx path (at once or queued),
 * nothing waited for, one command pending at a time. 0 posted, else a reason (> 0; R_BUSY when not in no-wait mode or a command is pending). The reply is
 * matched inside dcpx_service. */
int dcpx_port_post(struct dcpx_sess *s, unsigned op, u64 word, int hpd);
/* the posted call's result: 1 = pending; 0 = done, *reason = 0 (AFK retcode 0, the reply header checked as dcpx_port_send does) or the AFK retcode / the
 * session's reason */
int dcpx_port_result(struct dcpx_sess *s, u32 *reason);
/* Drop the posted call whose reply was given up on (timeout): the endpoint takes the next post, a late reply is discarded by afk_entry (no pending
 * command). Nothing posted: no effect. */
void dcpx_port_abandon(struct dcpx_sess *s);

/* No-wait post of an iBoot-interface command on disp0-service (endpoint 0x23, e[0]), the twin of dcpx_port_post (DCPX_F_NOWAIT sessions only): the frame
 * of dcpx_mode's ib_cmd (same payload, OOB for the GETs, inline for SET_POWER / SET_MODE), sent through the no-wait tx path, nothing waited for, one
 * command pending on this endpoint (independent of a pending port post). Only the ops of dcpx_ib_op_ok (2..6, and from W3 0xf / 0x10 / 0x12 as described below), else R_ARGS; body / blen are the command body
 * (SET_POWER: u32 on; SET_MODE: DCPX_MODE_BODY bytes). 0 posted, else a reason (> 0; R_BUSY when not in no-wait mode or a command is pending). */
int dcpx_ib_post(struct dcpx_sess *s, unsigned op, const void *body, unsigned blen);
/* W3 (G-3): also swap_begin 0xf (no body) and swap_end 0x12 (12 zero bytes) through dcpx_ib_post (dcpx_ib_body_ok); set_layer 0x10 only through
 * dcpx_ib_post_layer (the v13_3 payload of dcpzc_layer_v13_3 for one BGRA8 plane at iova inside one slot's span, w x h, stride; R_ARGS otherwise) */
int dcpx_ib_post_layer(struct dcpx_sess *s, u64 iova, u32 w, u32 h, u32 stride, u32 fmt);
/* OB_DCPX_LATCH: the question "is this swap id still current or pending" (op 0x13, poll form only, dcpx_ib_wait_body), inline; the retcode is the answer */
int dcpx_ib_post_wait(struct dcpx_sess *s, u32 swap_id);
/* the posted command's result: 1 = pending; 0 = done, *reason = 0 (AFK retcode 0) or the AFK retcode / the session's reason, *rx_blen = the OOB reply
 * length (0 for an inline reply); nothing posted: R_ARGS */
int dcpx_ib_result(struct dcpx_sess *s, u32 *reason, u32 *rx_blen);
/* the reply bytes of the last finished command (valid until the next post), *len = their count; NULL when the endpoint has none */
const u8 *dcpx_ib_rx(struct dcpx_sess *s, u32 *len);
/* Drop the posted command (timeout); a late reply is discarded by afk_entry. Nothing posted: no effect. */
void dcpx_ib_abandon(struct dcpx_sess *s);
/* after a finished GET_TIMING / GET_COLOR: copy its reply into the session's kept list (z.tm / z.cm), as dcpx_mode does. 0 kept, R_ARGS when the
 * last command was another op or its reply is not in */
int dcpx_ib_lists(struct dcpx_sess *s);

/* A handler's return in no-wait mode: leave the call unanswered (its entry and bytes are kept, one at a time); the answer is sent later by
 * dcpx_call_finish (0 sent, < 0 nothing deferred or not sent). A second call deferred meanwhile is answered with retcode 1 at once; in the loud modes
 * DEFER is answered with retcode 1 too. */
#define DCPX_CALL_DEFER 1
struct dcpx_answer;
int dcpx_call_finish(struct dcpx_sess *s, const struct dcpx_answer *a);

/* Serve the mailbox for up to ms (port calls answered inside); stop early when stop(ctx) holds. 1 = stop held, 0 = time out,
 * < 0 = crash, protocol error, MMIO refusal or a handler's stop. */
int dcpx_pump(struct dcpx_sess *s, u32 ms, bool (*stop)(void *), void *ctx);

/* The idle service (the monitor's main loop between commands): the messages already in the mailbox are handled, at most max of them,
 * and it returns at once when the mailbox is empty (one control-word read); port calls are answered inside. Never waits for a message.
 * >= 0 = messages handled, < 0 = crash, protocol error or MMIO refusal. A handler's stop ends the pass early but is not an error here
 * (its reply went out; the caller keeps its own record of why). */
int dcpx_service(struct dcpx_sess *s, u32 max);

/* A session this side gave up (a ring position that made no sense) while the DCP did not crash and every register access worked: dcpx_revive takes it
 * up again with both readers at the writers' positions. One call, no wait. 0, or < 0 and nothing was changed. The caller limits how often. */
bool dcpx_revivable(const struct dcpx_sess *s);
int dcpx_revive(struct dcpx_sess *s);

/* the no-wait mode's state: the deferred out slot and the quiet log ring (both empty unless DCPX_F_NOWAIT) */
const struct dcpx_txq *dcpx_txq(const struct dcpx_sess *s);
const struct dcpx_lring *dcpx_lring(const struct dcpx_sess *s);

/* ---- W3 no-wait DART primitives (guard items G-1, G-2). Only for DCPX_F_NOWAIT sessions that attached; the monitor's dart_map keeps its waits. ----
 * dcpx_slots_set: the array of slot ranges (pa, len; len 0 = none; index = slot) the glue admitted; the session keeps the pointer, the glue owns
 * the array and updates it under its session lock. which: 0 = dart-dcpextN (cacheable leaves), 1 = dart-dispextN (uncachable; SIDs 23 / 0 as the
 * monitor). map / unmap: 0 done, DCPX_LEAF_E_BOUND (-2, dcpx_leaf.h: outside the slot window or the slot's admitted range), -1 refused / a leaf was
 * there / (unmap) a leaf is not exactly ours: nothing written. flush_post: the one write of the TLB command; flush_busy: one read; probe: 1 = our
 * leaf, 0 = empty, < 0 = other. */
void dcpx_slots_set(struct dcpx_sess *s, const struct dcpx_range *rng, unsigned n);
int dcpx_dart_map_nw(struct dcpx_sess *s, unsigned which, u64 iova, u64 pa, u32 n);
int dcpx_dart_unmap_nw(struct dcpx_sess *s, unsigned which, u64 iova, u64 pa, u32 n);
bool dcpx_dart_flush_post(struct dcpx_sess *s, unsigned which);
bool dcpx_dart_flush_busy(struct dcpx_sess *s, unsigned which);
/* the pages of the job whose flush is posted next; dart-dispext then gets a dart,t8110 range invalidate instead of the whole-stream word */
void dcpx_dart_flush_range(struct dcpx_sess *s, u64 iova, u32 pages);
int dcpx_dart_probe(struct dcpx_sess *s, unsigned which, u64 iova, u64 pa);

/* W3 (U-b): read-only walk of both DARTs' tables over the whole slot IOVA window (DCPX_SLOT_COUNT slots); sets info.slot_win. Main core, before the
 * launch, after a successful attach; reads DRAM tables only. */
void dcpx_slot_window_probe(struct dcpx_sess *s);
bool dcpx_crashlog_read(struct dcpx_sess *s, u8 *out, u32 n, u32 off); /* n bytes at byte offset off of the buffer */

/* OB_DCPX_LAB_E1 (LAB ONLY, read only): timestamps of the display crash experiment E1. Kinds: 1 TLB_CMD write (a = 0 dart-dcpext / 1 dart-dispext, b = word),
 * 2 map / unmap job stage change (a = kind << 8 | slot, b = stage), 3 swap post (a = command, b = seq submitted), 4 swap completion (a = seq done, b = 1 fail),
 * 5 flip core opened. dcpx_e1_healthy_poll: once ~1 s after the flip core was first seen open, the dart-dispext registers go into the log ring. */
#ifdef OB_DCPX_LAB_E1
void dcpx_e1_note(struct dcpx_sess *s, u32 kind, u32 a, u32 b);
void dcpx_e1_healthy_poll(struct dcpx_sess *s, bool core_open);
#else
#define dcpx_e1_note(s, k, a, b) ((void)0)
#define dcpx_e1_healthy_poll(s, o) ((void)0)
#endif

#ifdef OB_DCPX_EDID
/* OB_DCPX_EDID: CopyEDID on the EPIC service `dispextN:dcpav-service-epic:0` of endpoint 0x2a. ready: announced and opened. post: ONE request, no wait (DCPX_F_NOWAIT
 * sessions; 0 posted, else a reason > 0: R_ARGS no service / not attached, R_BUSY a request is pending). result: 1 pending; 0 done, *reason = 0 or the AFK retcode, *rx / *len =
 * the reply bytes (the rx buffer, valid until the next post). abandon: drop the posted request (timeout). */
bool dcpx_edid_ready(const struct dcpx_sess *s);
int dcpx_edid_post(struct dcpx_sess *s);
int dcpx_edid_result(struct dcpx_sess *s, u32 *reason, const u8 **rx, u32 *len);
void dcpx_edid_abandon(struct dcpx_sess *s);
#endif

/* the reason dcpx_ib_post / dcpx_ib_post_layer return when the iBoot endpoint already has a command pending (or the session is not in no-wait mode) */
#define DCPX_R_BUSY 12

/* the session's state words for a failure line */
const char *dcpx_why(struct dcpx_sess *s);

/* S12-S16 on disp0-service: get_hpd (must be 1), timing and colour lists (logged), the pick of w x h @ hz, the framebuffer (fb_pa,
 * 2 MiB aligned DRAM, its range becomes the second map bound) into both DARTs, set_power(1), set_mode, swap_begin / set_layer /
 * swap_end. 0 or the failing step number (12..16). */
int dcpx_mode(struct dcpx_sess *s, u64 fb_pa, u64 fb_len, u32 w, u32 h, u32 hz, u32 stride);

/* 1 once the DCP crashed (crashlog after the handshake) */
bool dcpx_crashed(const struct dcpx_sess *s);

#endif
