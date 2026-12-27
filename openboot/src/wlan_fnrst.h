/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The function-level reset of the N1 module's Wi-Fi function (01:00.1), on the guest driver's request (WLAN_FN1_RESET=1, wlan_boot.c). The firmware has no way back from a
 * running transport or a crash but this one, and the guest has neither the function's PCI Express capability nor the words 0xf80.. it needs. Bluetooth keeps running.
 *
 * The order is that of macOS' driver for the module (its reset path, read from the installed system; WIFI-PROTOCOL-SPEC 5.1): ask the firmware to stop unless it
 * already has (config 0xf84 = 1, then 0xf80 reads 3 or 5), wait until it is ready for the reset (0xf80 = 5), zero the words 0xf80 .. 0xffc, wait for the function's
 * own transactions, initiate the reset (Device Control bit 15), 100 ms without an access, wait for the id, then the address, the command register, the MSI capability,
 * a fresh working copy and its hand-over words, and the firmware starts again (exec_stage 2, ipc_status 0). Seen on this machine: the capability at config 0x70 is the PCI
 * Express one, and a firmware that has aborted leaves 5 in 0xf80. The sequence itself has NOT run from EL2 yet.
 *
 * It runs in steps from the EL2 tick, which may wait for nothing: every call of wlan_fnrst_step does a few accesses and returns; a wait is a time compared with the
 * next call's. Pure: no MMIO, no globals, no print. */
#ifndef WLAN_FNRST_H
#define WLAN_FNRST_H

#include "types.h"

#define WLAN_FNRST_ID 0x1902106bu
#define WLAN_FNRST_STOP_MS 250u   /* 0xf84 = 1 -> 0xf80 = 3 or 5 (macOS: 25 looks, 10 ms apart) */
#define WLAN_FNRST_READY_MS 300u  /* -> 5 (30 looks) */
#define WLAN_FNRST_PEND_MS 50u    /* Device Status bit 5, transactions pending */
#define WLAN_FNRST_QUIET_MS 100u  /* no access after the reset */
#define WLAN_FNRST_BACK_MS 350u   /* the id answers again, from the reset on */
#define WLAN_FNRST_START_MS 3000u /* exec_stage 2 after the hand-over */

struct wlan_fnrst_ops {
    u32 (*cfg_rd)(void *ctx, u32 reg);            /* the function's configuration space; all ones when nobody answers */
    void (*cfg_wr)(void *ctx, u32 reg, u32 val);
    bool (*restore)(void *ctx, u32 part);         /* part 0, 1, ..: the next slice of what the function needs before it starts; false: that was the last */
    bool (*stage)(void *ctx, u32 *exec, u32 *ipc); /* its two status registers; false: no answer */
    void *ctx;
};
enum wlan_fnrst_step_id { WLAN_FNRST_IDLE, WLAN_FNRST_STOP, WLAN_FNRST_READY, WLAN_FNRST_PEND, WLAN_FNRST_QUIET, WLAN_FNRST_BACK, WLAN_FNRST_RESTORE, WLAN_FNRST_START, WLAN_FNRST_DONE,
                          WLAN_FNRST_FAILED };
struct wlan_fnrst {
    u32 step, part, cap;   /* cap: offset of the PCI Express capability */
    u32 f80, id, exec, ipc; /* the last value seen of each, for the log */
    u32 failed_at;         /* the step that ran out of time */
    u64 at, t0;            /* ms: this step's start, the whole's */
    bool asked;
};

static inline void wlan_fnrst_begin(struct wlan_fnrst *r, u32 cap, u64 now)
{
    *r = (struct wlan_fnrst){.step = WLAN_FNRST_STOP, .cap = cap, .at = now, .t0 = now};
}
static inline bool wlan_fnrst_busy(const struct wlan_fnrst *r) { return r->step != WLAN_FNRST_IDLE && r->step < WLAN_FNRST_DONE; }

static inline void wlan_fnrst_go(struct wlan_fnrst *r, u32 step, u64 now)
{
    if (step == WLAN_FNRST_FAILED)
        r->failed_at = r->step;
    r->step = step;
    r->at = now;
}

/* one step; returns the step that is next (DONE and FAILED stay) */
static inline u32 wlan_fnrst_step(struct wlan_fnrst *r, const struct wlan_fnrst_ops *o, u64 now)
{
    u64 in = now - r->at;
    u32 v;

    switch (r->step) {
    case WLAN_FNRST_STOP:
        r->f80 = o->cfg_rd(o->ctx, 0xf80);
        if (r->f80 == 3 || r->f80 == 5)
            wlan_fnrst_go(r, WLAN_FNRST_READY, now);
        else if (!r->asked) {
            r->asked = true;
            o->cfg_wr(o->ctx, 0xf84, 1);
        } else if (in >= WLAN_FNRST_STOP_MS)
            wlan_fnrst_go(r, WLAN_FNRST_READY, now); /* it does not even stop: the reset is what is left */
        break;
    case WLAN_FNRST_READY:
        r->f80 = o->cfg_rd(o->ctx, 0xf80);
        if (r->f80 != 5 && in < WLAN_FNRST_READY_MS)
            break;
        for (v = 0xf80; v < 0x1000; v += 4)
            o->cfg_wr(o->ctx, v, 0);
        wlan_fnrst_go(r, WLAN_FNRST_PEND, now);
        break;
    case WLAN_FNRST_PEND:
        v = o->cfg_rd(o->ctx, r->cap + 8); /* Device Control, Device Status above it (its write-one-to-clear bits are written 0) */
        if ((v & 0x00200000u) && in < WLAN_FNRST_PEND_MS)
            break;
        o->cfg_wr(o->ctx, r->cap + 8, (v & 0xffffu) | 0x8000u);
        wlan_fnrst_go(r, WLAN_FNRST_QUIET, now);
        break;
    case WLAN_FNRST_QUIET:
        if (in >= WLAN_FNRST_QUIET_MS)
            wlan_fnrst_go(r, WLAN_FNRST_BACK, now);
        break;
    case WLAN_FNRST_BACK:
        r->id = o->cfg_rd(o->ctx, 0);
        if (r->id == WLAN_FNRST_ID) {
            r->part = 0;
            wlan_fnrst_go(r, WLAN_FNRST_RESTORE, now);
        } else if (in >= WLAN_FNRST_BACK_MS - WLAN_FNRST_QUIET_MS)
            wlan_fnrst_go(r, WLAN_FNRST_FAILED, now);
        break;
    case WLAN_FNRST_RESTORE:
        if (!o->restore(o->ctx, r->part++))
            wlan_fnrst_go(r, WLAN_FNRST_START, now);
        break;
    case WLAN_FNRST_START:
        r->exec = r->ipc = ~0u;
        if (o->stage(o->ctx, &r->exec, &r->ipc) && r->exec == 2 && r->ipc == 0)
            wlan_fnrst_go(r, WLAN_FNRST_DONE, now);
        else if (r->exec == 3 || in >= WLAN_FNRST_START_MS)
            wlan_fnrst_go(r, WLAN_FNRST_FAILED, now);
        break;
    default:
        break;
    }
    return r->step;
}

/* what the guest reads in the control dword of the vendor capability: bits 0..7 the state, 8.. how many resets there were (wlan_boot.c; obwlan.cpp OBW_CAP_CTL_*) */
#define WLAN_FNRST_CTL_REQ 0x54535252u /* "RRST", written by the guest */
#define WLAN_FNRST_CTL_BUSY 1u
#define WLAN_FNRST_CTL_DONE 2u
#define WLAN_FNRST_CTL_FAILED 3u
static inline u32 wlan_fnrst_ctl(const struct wlan_fnrst *r, u32 count)
{
    u32 s = r->step == WLAN_FNRST_IDLE ? 0 : r->step == WLAN_FNRST_DONE ? WLAN_FNRST_CTL_DONE : r->step == WLAN_FNRST_FAILED ? WLAN_FNRST_CTL_FAILED : WLAN_FNRST_CTL_BUSY;

    return s | count << 8;
}

#endif
