/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The `monitor` commands (spec 5.8). The debug-side commands answer at once from the config copy,
 * the driver counters and guarded reads. The main-side commands go through the mailbox slot and
 * finish in mon_poll. Every command writes text to a buffer the caller owns; the RSP sends it as O
 * packets.
 */

#ifndef DBG_MON_H
#define DBG_MON_H

#include "dbg/dbg_core.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_link.h"
#include "dbg/dbg_console.h"
#include "dbg/dbg_mbox.h"
#include "lifeline.h"
#include "types.h"

enum { MON_OK, MON_ERR, MON_PENDING };

/* buf[0..len) is the text so far; the commands append and drop what does not fit in max. */
struct dbg_mon_out {
    char *buf;
    u32 len, max;
};

struct dbg_mon_env {
    volatile struct dbg_mbox *mbox;
    struct dbg_dwc3 *usb;
    struct dbg_link *link;         /* `kis wspace` sets its write space */
    struct dbg_console *con;  /* `kis sink` arms and reads channel 0's sink; NULL: no console */
    const struct dbg_stall *stall;
    const volatile lifeline_log_t *ring;
    const u32 *crashes;       /* the crash record's count */
    const u32 *wdt_redisarm;  /* how often the runtime disarmed the WDT again */
    u32 mbox_timeout_ms;      /* the tunable; `-t <ms>` overrides it per command */
    u8 *shot;                 /* the fbshot output buffer, shot_size bytes, at the target address shot_addr */
    u64 shot_addr;
    u32 shot_size;
    bool inline_mode;         /* DBG_INLINE: no lifeline, so no test commands and a launch ends the link */
};

enum { MON_ACT_NONE, MON_ACT_USB_RESTART, MON_ACT_REBOOT, MON_ACT_REBOOT_ASK, MON_ACT_REBOOT_CLAIM }; /* the last two: `reboot` of an SMC_RESTART image (dbg_mon.c run_action) */

struct dbg_mon {
    struct dbg_mon_env env;
    struct dbg_mbox_client mb;
    bool launching; /* the outstanding request is `uefi launch` */
    /* `wait`: the milestone asked for (0: none), its deadline and the next time the pages are read */
    u32 wait_what;
    u64 wait_until, wait_next;
    u64 wait_bytes; /* `wait tadfu -n`: the bytes the current push must have written before the wait is over */
    /* `usb reset` and `reboot` answer first and act 100 ms later, so the answer gets out. */
    u32 action;
    u64 action_at;
    u32 restart_seq; /* the guard request that asked for the platform restart (MON_ACT_REBOOT_ASK), the ack to look for */
    u32 ctx_seq;
    u64 ctx_at; /* when mon last saw main_ctx_seq change */
    /* Which RSP stub (dbg_rsp.c) a mailbox request is out for, NULL: none. With more than one transport (the gadget's ch1, the dockchannel FIFO) every stub
     * shares this monitor, and only the owner may poll it, so a stub never takes another's reply. */
    const void *owner;
    u32 pending_cmd; /* the command the outstanding mbox request is for (DBG_CMD_*); 0 none: an answered TSOH2A prints its rows (tso_h2a.h) */
};

void mon_init(struct dbg_mon *m, const struct dbg_mon_env *env);
/* Runs one command line. MON_OK or MON_ERR: the text is complete. MON_PENDING: a mailbox request is
 * out and mon_poll finishes it. */
int mon_exec(struct dbg_mon *m, const char *line, struct dbg_mon_out *out, u64 now);
/* Call on every tick: runs a delayed action that is due. While a request is outstanding it returns
 * MON_PENDING; when the reply or the timeout arrives it appends the text and returns MON_OK or
 * MON_ERR. With nothing outstanding it returns MON_OK and writes nothing. */
int mon_poll(struct dbg_mon *m, struct dbg_mon_out *out, u64 now);
/* The session ended: the slot is free at once and a late reply is dropped. A delayed action stays. */
void mon_cancel(struct dbg_mon *m);

/* The names the docs check reads, ended by a NULL name. */
extern const struct mon_cmd {
    const char *name;
    const char *help;
} mon_cmds[];

#endif
