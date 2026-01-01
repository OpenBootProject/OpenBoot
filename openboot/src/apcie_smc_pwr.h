/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* WLAN stage 3 module power (stream D, plan WU5-3): the bounded one-shot gP13 power client, seeded
 * with the stage-0 adopted SMC window and next free message id — it never claims (the one-way
 * latch of apcie_smc_gp13 stays taken; a second claim would refuse, so nobody claims again).
 *
 * Two shapes, both pure over the apcie_smc_io table (no MMIO, no globals, no clock of its own):
 *
 *  - do_write (stage-0 class OFF or UNKNOWN): the exact live fn_reset on-value
 *    (apcie_pkw4_value(rec, 1): 0x00800001 on the M5, recon R5-Q3 1.2) goes to the shared window
 *    through win_wr32 at window offset 0 BEFORE the WRITE_KEY send (the window-data convention of
 *    openboot smc.c:173-179 cross-checked against macOS _writeKeyWithSMC); then WRITE_KEY(key, 4).
 *    The reply is matched by id; a nonzero SMC result is an error. Exactly one write attempt, ever:
 *    a nack is never retried and never undone (macOS panics here, CEN powerOn 0xebe0-0xef74).
 *  - readback only (stage-0 class ON): no window write, no WRITE_KEY; READ_KEY(key, 4) alone.
 *
 * The READ_KEY value is the stage-3 result; the engine classifies it with apcie_pkw4_classify and
 * only APCIE_PWR_ON passes. Replies are matched by id like the gp13 client: a late, mismatched or
 * other-endpoint reply is dropped, never attributed; a notification is ignored. One outstanding
 * operation, bounded by APCIE_GP13_OP_MS per operation, no spin. The pre-check policy words of
 * the plan are the two pure predicates at the bottom (host-tested; no MMIO here).
 */
#ifndef APCIE_SMC_PWR_H
#define APCIE_SMC_PWR_H

#include "types.h"
#include "apcie_smc_gp13.h" /* struct apcie_smc_io, APCIE_GP13_OP_MS */

enum apcie_pwr_st {
    APCIE_PWR_IDLE = 0, /* init state; step touches nothing */
    APCIE_PWR_SEND,     /* first step: the window write (do_write) and the first send */
    APCIE_PWR_WACK,     /* WRITE_KEY result outstanding (do_write only) */
    APCIE_PWR_READ,     /* READ_KEY outstanding */
    APCIE_PWR_DONE,
    APCIE_PWR_ERR,
    APCIE_PWR_RW_SEND,  /* 2M query: first step: win_wr32(win, cmd) then the RW_KEY send */
    APCIE_PWR_RW_READ,  /* 2M query: RW_KEY reply outstanding */
};

enum apcie_pwr_rc {
    APCIE_PWR_OK = 0,
    APCIE_PWR_RC_TIMEOUT, /* a bounded operation expired */
    APCIE_PWR_RC_SEND,    /* the window write, the mailbox send or pop failed */
    APCIE_PWR_RC_SMC,     /* the SMC answered with a nonzero result */
    APCIE_PWR_RC_SIZE,    /* the READ_KEY returned length is not 4 */
};

struct apcie_smc_pwr {
    const struct apcie_smc_io *io;
    u64 win;         /* the adopted SMC shared window PA (seeded; never re-claimed) */
    u32 key;         /* the live fn_reset key (gP13 on the M5) */
    u32 on_value;    /* the live fn_reset on-value (0x00800001 on the M5) */
    u32 cmd;         /* the 2M query: the RW command word written to the window */
    u32 t_sent;      /* now_ms of the outstanding send (the caller's clock) */
    u32 value;       /* the gP13 readback value (DONE only) */
    u8 st, rc, id;   /* id: the write id; the readback runs at (id + 1) & 15 */
    u8 do_write;     /* WRITE_KEY + readback, or readback only */
    u8 do_readback;  /* false: the WRITE_KEY ack alone completes the operation */
    u8 dropped;      /* replies dropped: wrong id, wrong endpoint */
    /* the 2M diagnostic (stage3-2m-rc4-analysis step 1): the last id-matched RW reply's raw
     * result byte and its independently decoded WSIZE/SIZE, preserved before the rc mapping so
     * a refusal can print the wire facts (0 unless an RW reply was matched) */
    u8 raw, wsize, rsize;
};

/* Starts the one-shot operation. 0 on success; -1 when an operation is outstanding or already
 * finished, or the io table is incomplete (send/pop always; win_wr32 when do_write). Seeded: no
 * claim happens here or anywhere in this module. do_write=false is the already-ON shape.
 * do_readback (default true) completes on the WRITE_KEY ack alone when false — the power-link
 * experiment (PCIE_WLAN_PWR_LINK) uses this: the macOS write-ack is the power witness and no
 * READ_KEY follows. */
int apcie_smc_pwr_begin(struct apcie_smc_pwr *c, const struct apcie_smc_io *io, u64 win, u8 first_id,
                        u32 key, u32 on_value, bool do_write, bool do_readback, u32 now_ms);
/* One non-blocking step: at most one window write, one send, or one bounded pop run. Returns the
 * state; IDLE/DONE/ERR are returned as they are and nothing is touched. */
u8 apcie_smc_pwr_step(struct apcie_smc_pwr *c, u32 now_ms);
/* The 2M read-only RW_KEY query (plan 2026-11-15-wlan-2m; reviewed): window offset 0 receives
 * `cmd` (CMD_INPUT 0x02000000 — no output-value semantics) before one RW_KEY(id, key, 4, 4)
 * send; the reply's length is SIZE [23:16] with WSIZE [31:24] checked independently, so a reply
 * with 0x0404 in [31:16] is valid. Proves protocol support only — the value is not a power
 * state and the caller must not classify it. Same seeds, bounds and drop discipline. */
int apcie_smc_pwr_rw_begin(struct apcie_smc_pwr *c, const struct apcie_smc_io *io, u64 win, u8 first_id,
                           u32 key, u32 cmd, u32 now_ms);
#define APCIE_SMC_RW_CMD_INPUT 0x02000000u /* the macSMC GPIO RW command word: input-state query (macsmc.c) */

u32 apcie_smc_pwr_value(const struct apcie_smc_pwr *c);   /* 0 unless DONE */
u32 apcie_smc_pwr_raw(const struct apcie_smc_pwr *c);   /* the raw [7:0] result byte of the last id-matched RW reply (0 none) */
u32 apcie_smc_pwr_wsize(const struct apcie_smc_pwr *c); /* its WSIZE [31:24] (0 none) */
u32 apcie_smc_pwr_size(const struct apcie_smc_pwr *c);  /* its SIZE [23:16] (0 none) */
u32 apcie_smc_pwr_raw_value(const struct apcie_smc_pwr *c); /* its data word [63:32] (diagnostic; 0 unless a reply was matched) */
u32 apcie_smc_pwr_rc(const struct apcie_smc_pwr *c);      /* APCIE_PWR_OK unless ERR */
u32 apcie_smc_pwr_dropped(const struct apcie_smc_pwr *c); /* replies dropped: wrong id, wrong endpoint */

/* ---------------- the stage-3 pre-check policy: word level only ---------------- */

/* The fn_perst pin word (gpio0 reg[0] + pin*4): output-low is DATA b0 = 0 and MODE b3:1 = 1 —
 * the state the plan proves for pin 80 (word 0x00076a02), PERST# held before module power. */
bool apcie_pwr_pin80_output_low(u32 w);
/* The port register +0x82c (reg_info(16) base): bit 0 is the RC's own PERST; 0 = asserted, the
 * state the plan requires before the gP13 write. Powering the module with PERST# released is
 * outside the macOS order: refuse, write nothing. */
bool apcie_pwr_perst_asserted(u32 w82c);

#endif
