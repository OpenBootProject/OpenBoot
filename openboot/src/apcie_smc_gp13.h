/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Read-only gP13 through the settled trackpad SMC session (stream D, plan WU5-5; HWQ-D-34 reading rule).
 *
 * One mailbox owner at a time: the input path's SMC session is borrowed by a one-way claim, allowed only when the AFE
 * reset is AF_DONE and the host-triggered g_sm client is SM_OFF with no outstanding op. AF_OFF is deliberately NOT
 * sufficient: claiming then could suppress the mandatory later `mtfw: load ok`. AF_DONE means the AFE reset no longer
 * needs the SMC, while the subsequent DockChannel firmware upload (which never touches the SMC mailbox) stays free to
 * finish. AF_BUSY/AFE_FAIL, an active g_sm client or an existing claim refuse without changing state.
 *
 * The operation: GET_KEY_INFO (the existing 0x13 form) for the dataSize cross-check (4 for gP13 on this M5), then
 * READ_KEY 'gP13' (0x67503133) size 4; a <=4-byte reply carries the value in bits 63:32 and the returned length in
 * bits 31:16 (smc_result layout). Never WRITE_KEY/INITIALIZE/power/reset, never the ASC CPU page. Replies are matched
 * by id: a late or mismatched reply is dropped, never attributed to the new operation. One outstanding operation, a
 * bounded wait for the session to settle, a bounded per-operation timeout, no spin, no clock of its own (the caller
 * passes now_ms). Pure: no MMIO, no globals; the firmware seam (ui_mtp_probe.c, PCIE_WLAN=1) binds the io table.
 */
#ifndef APCIE_SMC_GP13_H
#define APCIE_SMC_GP13_H

#include "types.h"
#include "apcie_smcfn.h" /* enum apcie_pwr_state, struct apcie_fn_rec via apcie_t6050_params.h */

/* APCIE_SMC_KEY_GP13 comes from apcie_smcfn.h (the pKW4 rule scopes the raw-level answers to it) */
#define APCIE_SMC_GP13_SIZE 4u         /* GET_KEY_INFO dataSize for gP13 on this M5 (b-smckey-1 console.log:2564) */

/* Ownership snapshot of the input path's SMC session, filled by the ui_mtp_probe.c seam (or a host fake). */
enum apcie_smc_afe {
    APCIE_SMC_AFE_OFF = 0, /* the AFE reset never started: claiming could suppress the mandatory firmware load */
    APCIE_SMC_AFE_BUSY,    /* APON..LOW: the AFE reset still needs the SMC */
    APCIE_SMC_AFE_FAIL,
    APCIE_SMC_AFE_DONE,    /* settled: the AFE reset no longer needs the SMC */
};
struct apcie_smc_snap {
    u8 afe;     /* enum apcie_smc_afe */
    u8 sm;      /* the host-triggered g_sm client state; SM_OFF == 0 */
    u8 sm_out;  /* the host-triggered client has an outstanding operation */
    u8 claimed; /* the one-way latch is already taken */
    u8 next_id; /* next free SMC message id (g_af_id & 15) */
    u64 win;    /* the SMC shared window PA (AFE_DONE only) */
};

/* The one-way claim decision (pure): true only when the AFE is DONE, the host-triggered client is SM_OFF with no
 * outstanding op and the latch is free. Anything else refuses without changing state. */
bool apcie_smc_claim_ok(const struct apcie_smc_snap *s);

enum apcie_smc_claim_res {
    APCIE_SMC_CLAIMED = 0,
    APCIE_SMC_CLAIM_BUSY,    /* transient (the AFE reset is still running): a bounded wait may retry */
    APCIE_SMC_CLAIM_REFUSED, /* settled but not claimable, or already claimed */
};

/* The io table the state machine runs on: the firmware seam (ui_mtp_probe.c, PCIE_WLAN=1) binds it to the real
 * mailbox through apcie_smc_gp13_bind_io; host tests fake it. */
struct apcie_smc_io {
    void *ctx;
    int (*send)(void *ctx, u64 msg);          /* post to SMC endpoint 0x20; 0 ok, nonzero stuck */
    int (*pop)(void *ctx, u32 *ep, u64 *msg); /* 1 popped, 0 empty, negative error */
    u32 (*key_info_size)(void *ctx);          /* dataSize byte of the shared window after a GET_KEY_INFO reply */
    /* APCIE_SMC_CLAIM_*; on APCIE_SMC_CLAIMED, *out holds the adopted window and next free id */
    u8 (*claim)(void *ctx, struct apcie_smc_snap *out);
    /* the shared-window u32 write at window offset 0, before a WRITE_KEY send (stage 3, plan WU5-3);
     * stage 0 (read-only) never calls it; the firmware seam binds it to the mapped window page */
    int (*win_wr32)(void *ctx, u64 win, u32 val);
};

enum apcie_gp13_st {
    APCIE_GP13_IDLE = 0, /* init state; step touches nothing */
    APCIE_GP13_WAIT,     /* waiting for the session to settle (bounded by APCIE_GP13_WAIT_MS) */
    APCIE_GP13_INFO,     /* GET_KEY_INFO outstanding */
    APCIE_GP13_READ,     /* READ_KEY outstanding */
    APCIE_GP13_DONE,
    APCIE_GP13_ERR,
};

enum apcie_gp13_rc {
    APCIE_GP13_OK = 0,
    APCIE_GP13_RC_REFUSED = 1, /* the session claim was refused (AFE off/fail, g_sm active, already claimed) */
    APCIE_GP13_RC_TIMEOUT = 2, /* the bounded wait or a bounded operation expired */
    APCIE_GP13_RC_SEND = 3,    /* the mailbox send or pop failed */
    APCIE_GP13_RC_SMC = 4,     /* the SMC answered with a nonzero result */
    APCIE_GP13_RC_SIZE = 5,    /* the dataSize cross-check is not 4, or the reply length is not 4 */
};

#define APCIE_GP13_WAIT_MS 4000u /* bound for the wait until the AFE settles (its own bound is 3 s + the 50 ms pulse) */
#define APCIE_GP13_OP_MS 1000u   /* per-operation bound (GET_KEY_INFO, READ_KEY) */

struct apcie_smc_gp13 {
    const struct apcie_smc_io *io;
    u32 t0, t_sent; /* now_ms of begin and of the outstanding send (the caller's clock) */
    u32 value;      /* the gP13 read value (DONE only) */
    u32 key_size;   /* the GET_KEY_INFO dataSize (DONE only) */
    u64 win;        /* the adopted SMC shared window PA */
    u8 st, rc, id, next_id, dropped;
};

void apcie_smc_gp13_init(struct apcie_smc_gp13 *c);
/* Starts the one-shot operation (WAIT). 0 on success; -1 when an operation is outstanding or already finished, or the
 * io table is incomplete. The first claim attempt happens in the first step. */
int apcie_smc_gp13_begin(struct apcie_smc_gp13 *c, const struct apcie_smc_io *io, u32 now_ms);
/* One non-blocking step: at most one claim, one send, or one bounded pop run. Returns
 * the state; IDLE/DONE/ERR are returned as they are and nothing is touched. */
u8 apcie_smc_gp13_step(struct apcie_smc_gp13 *c, u32 now_ms);
u32 apcie_smc_gp13_value(const struct apcie_smc_gp13 *c);    /* 0 unless DONE */
u32 apcie_smc_gp13_key_size(const struct apcie_smc_gp13 *c); /* 0 unless DONE */
u32 apcie_smc_gp13_rc(const struct apcie_smc_gp13 *c);       /* APCIE_GP13_OK unless ERR */
u32 apcie_smc_gp13_dropped(const struct apcie_smc_gp13 *c);  /* replies dropped: wrong id, wrong endpoint */
/* Classify a DONE result by the AppleSMC 'pKW4' rule (encoded ON 0x00800001 / OFF 0x00800000, gP13 raw
 * level 1/0, else UNKNOWN — see apcie_smcfn.h); UNKNOWN unless DONE. */
enum apcie_pwr_state apcie_smc_gp13_classify(const struct apcie_smc_gp13 *c, const struct apcie_fn_rec *rec);
/* The bring-up line: "pcipt-bringup: smc gP13=0x........ rc=0" on DONE; "pcipt-bringup: smc gP13=none rc=<n>" on any
 * other state (nonzero rc, no fabricated value). Writes at most cap bytes with a NUL; returns the full length. */
size_t apcie_smc_gp13_line(const struct apcie_smc_gp13 *c, char *buf, size_t cap);

/* Firmware seam (ui_mtp_probe.c, PCIE_WLAN=1 only): fills *io with the real mailbox/claim table. */
void apcie_smc_gp13_bind_io(struct apcie_smc_io *io);

#endif
