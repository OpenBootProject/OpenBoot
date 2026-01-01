/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The pure half of the on-demand debug hold (hold_ondemand.h): what a reading of hpm0's reg 0x4d does to a boot whose hold verdict was DARK.
 *
 * A DARK boot (no bus reset from the M1 within HOLD_CONNECT_MS) never started the debug core, and the debugusb VDM that the M1 sends later used to
 * go nowhere: the record lands in 0x4d, the port goes native KIS, and nothing on the M5 listens. The main loop already reads 0x4d (hpm_arm.c); this
 * module decides, from those readings, when that debugusb is a request to start the debug core late and turn the boot into a debug hold.
 *
 *   OFF        nothing to do: the boot's verdict was DEBUG (a core is running or was refused), or no core can be taken back, or hpm0 is not read.
 *   WAIT       a DARK boot with a core that can still be started: the watch is live.
 *   REQUESTED  a debugusb record was seen; the start is pending in the main loop (hold_ondemand_service), once.
 *   UP         the start succeeded. A later record changes nothing here (the native service posts it to the debug core, as in a boot-time hold).
 *   FAILED     the start was refused or failed. One attempt per boot, no retry: a core that did not start is not asked again.
 *
 * Read only, pure, no I/O: the glue reads the register, starts the core and prints. The rules are exercised on the host (test_hold_ondemand.c).
 */
#ifndef HOLD_ONDEMAND_CORE_H
#define HOLD_ONDEMAND_CORE_H

#include "hold_decide.h"
#include "hpm_arm_core.h"
#include "types.h"

enum od_state { OD_OFF, OD_WAIT, OD_REQUESTED, OD_UP, OD_FAILED };

/* Why a watch is OFF or a request was refused, for one console line. */
enum od_why {
    OD_WHY_NONE,
    OD_WHY_NOT_DARK,   /* the boot's verdict is not DARK: a debug hold already, or the old hold flow */
    OD_WHY_NO_CORE,    /* no debug core was reserved (nothing to take back) */
    OD_WHY_NO_HPM,     /* hpm0 did not open: nothing is read */
    OD_WHY_STARTED,    /* the core was already started or parked: a launch began and returned, it is not ours to start */
    OD_WHY_START_FAIL, /* dbg_prepare_late said no */
};

struct od {
    enum od_state st;
    enum od_why why; /* why OFF, or why FAILED */
    int nev;         /* the native event the request stands for (NEV_RECORD, NEV_BOOT_RECORD): posted to the debug core once it is up; -1 none */
    u32 seen;        /* debugusb records that reached the rules while the watch was live (WAIT) */
    u32 later;       /* ... and in any other state: counted, never acted on */
    u32 starts;      /* start attempts (at most one) */
    bool starting;   /* od_service handed out the START and od_started has not answered */
};

/* What the boot looks like when the watch is set up (after dbg_prepare). */
struct od_boot {
    enum hold_verdict verdict;
    bool core_reclaimable; /* a debug core exists that nobody started (released to the guest's pool, or still reserved in reset): it can be started */
    bool hpm_open;         /* hpm0 opened: its registers are read in the main loop */
};

void od_init(struct od *o, const struct od_boot *b);

/* One new reading of 0x4d: ev and tag are what hpm_vdm_step and hpm_vdm_tag said, plug is STATUS bit 0 of the same pass. Returns true when this reading made the
 * request (WAIT -> REQUESTED): a CHANGED debugusb record, or a BASELINE one with the plug bit set (a record already there when the main loop first looked: the M1
 * sent it after the hold window and before the first poll, hold_decide's own evidence, hpm_debugusb_record). Everything else is ignored. */
bool od_record(struct od *o, enum hpm_vdm_ev ev, const char *tag, bool plug);

/* What the main loop knows when it looks at a pending request. */
struct od_env {
    bool core_reclaimable; /* as in od_boot, now */
};

enum od_act { OD_ACT_NONE, OD_ACT_START };

/* REQUESTED: START (once; the state stays REQUESTED until od_started says how it went) or, when the core cannot be taken back any more, a refusal: FAILED with why
 * OD_WHY_STARTED, and NONE. Every other state: NONE. Calling it again before od_started does not start twice. */
enum od_act od_service(struct od *o, const struct od_env *env);

/* The start's outcome: UP or FAILED (OD_WHY_START_FAIL). Ignored unless a start is pending. */
void od_started(struct od *o, bool ok);

const char *od_state_name(enum od_state s);
const char *od_why_name(enum od_why w);

#endif
