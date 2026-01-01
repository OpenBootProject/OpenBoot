/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The policy of the native KIS service (dbg/dbg_native.c drives it): where the sideload window sits in dart-rsm, when the debug core publishes the native TADFU
 * header, when the port counts as native for good (so no gadget code touches it), and the withdraw before a handover or a launch. Pure: no I/O.
 */
#ifndef NATIVE_KIS_CORE_H
#define NATIVE_KIS_CORE_H

#include "stdbool.h"
#include "types.h"

#define NATIVE_TADFU_IOVA 0x10800000000ULL
#define NATIVE_TADFU_XFER 0x4000u

struct native_map {
    u64 iova, phys, len;
};
/* The sideload window minus its stub page, at NATIVE_TADFU_IOVA: the device reaches the data and never the page the relocation stub runs from. NULL with *m filled,
 * or why not (m zeroed): no window, base or size not SL_WINDOW_ALIGN aligned, size below SL_WINDOW_FLOOR, or more than RSMDART_MAX_LEN to map. */
const char *native_map_plan(u64 win_base, u64 win_size, struct native_map *m);

enum native_state { NATIVE_OFF, NATIVE_WANTED, NATIVE_PUBLISHED, NATIVE_FAILED, NATIVE_WITHDRAWN };
enum native_ev {
    NEV_BOOT_RECORD, /* a debugusb record in the 0x4D baseline: it may be stale, so it asks for a publish and does not latch */
    NEV_RECORD,      /* a new debugusb record */
    NEV_INHERITED,   /* sl_rec native=1: the previous image served this port */
    NEV_READY,       /* sl_ready set and the window verified */
    NEV_PUBLISH_OK,
    NEV_PUBLISH_FAIL,
    NEV_HANDOVER,
    NEV_LAUNCH,
};
enum native_act { NACT_NONE, NACT_PUBLISH, NACT_WITHDRAW };

struct native_kis {
    enum native_state st;
    bool latched; /* the port is native: set by NEV_RECORD or NEV_INHERITED, never cleared */
    bool ready;
    u32 publishes, fails;
};
enum native_act native_step(struct native_kis *n, enum native_ev ev);
/* The main core posts events as a pending mask (native_ev_bit per event, OR on post, the debug core takes the whole mask and clears it), so that a later post never overwrites an
 * earlier one that was not taken yet (a stale BOOT_RECORD over INHERITED). Only the three events the main core posts have a bit. */
#define NATIVE_POSTED_MASK ((1u << NEV_BOOT_RECORD) | (1u << NEV_RECORD) | (1u << NEV_INHERITED))
static inline u32 native_ev_bit(enum native_ev ev) { return (1u << ev) & NATIVE_POSTED_MASK; }
/* Applies every posted event of a taken mask (the latching ones first); NACT_PUBLISH when the last step that asked for anything asked for a publish. */
enum native_act native_events(struct native_kis *n, u32 mask);
/* An aborted handover: a withdrawn service is wanted again (NACT_PUBLISH when the window is ready, so it publishes again); any other state is left as it is. */
enum native_act native_rearm(struct native_kis *n);
static inline bool native_gadget_allowed(const struct native_kis *n) { return !n->latched; }
/* "off" "wanted" "published" "failed" "withdrawn" */
const char *native_state_name(enum native_state s);

/* Why a published window was withdrawn, for the console line the main core prints from the mailbox (native_why). */
enum native_why { NWHY_NONE, NWHY_HANDOVER, NWHY_LAUNCH, NWHY_MONITOR };
/* "handover" "launch" "monitor" */
const char *native_why_name(enum native_why w);
/* The mailbox word host_attached of a native-only image (DBG_GADGET=0), where no gadget session_reset ever sets it: 1 while the port is native or its window is published, so
 * `obhid test` and `input inject` reach obhid; cleared by the withdraw before a handover (the debug core is about to park). A withdraw before a launch does NOT clear it of a
 * latched port: the console link stays up under the guest and obhid registers from the guest, after that withdraw. */
static inline bool native_host_attached(const struct native_kis *n, enum native_why why)
{
    return (n->latched || n->st == NATIVE_PUBLISHED) && why != NWHY_HANDOVER;
}
#define NATIVE_E_LAUNCHING -20 /* native_publish_now: the main core is LAUNCHING or later, a map would stay under the guest */
/* The dbg_rsmdart_* rc (RSMDART_E_*) in words; "ok" for 0 */
const char *native_rc_name(int rc);

#endif
