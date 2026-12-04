/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Bounded apcie bring-up engine, stages 0, 1 and 3 (stream D, plan WU5-2/WU5-3; stage 2 calls
 * apcie_t6050_ctrl, plan WU5-12): the host-tested engine behind D-34 (the gP13 read), D-36
 * (the reviewed PMGR stage 1) and the module power write of recon R5-Q3. Pure: no MMIO, no
 * globals, no clock of its own; every
 * input arrives through the io seams below, so the host tests fake them and WU5-6 binds the live ADT
 * (apcie_t6050_params_read), the live PMGR records (pmgr_ps_info_id), the guarded MMIO and the settled SMC
 * session (apcie_smc_gp13's io table and the stage-3 shared-window write). This task wires nothing into
 * production: the Makefile hook is WU5-6's.
 *
 * Stage 0 reads gP13 through the WU5-5 asynchronous client, pumped with the caller's clock in bounded
 * APCIE_BRINGUP_S0_PUMP_MS steps; the client's own bounds (APCIE_GP13_WAIT_MS settle, APCIE_GP13_OP_MS per
 * operation) are preserved, and the classification is the pKW4 rule: ON/OFF/UNKNOWN. OFF/UNKNOWN are refusals
 * for the later launch decision (D1-7), never reasons to write gP13; the WRITE_KEY of stage 3 is WU5-3's
 * (the apcie_smc_pwr client — this engine never builds the message itself). A clean stage 0 preserves the
 * adopted window and next free id for stage 3. Lines: the exact `pcipt-bringup: smc gP13=... rc=...` of
 * WU5-5 plus a separate `pcipt-bringup: stage0 ...` result line.
 *
 * Stage 1 is the reviewed row set of the plan over the live records: the six prerequisite reads
 * in WU5-16 order (FAB6_SOC, APCIE_GP, ANS, APCIE_ST0, APCIE_ST1, FAB7_SOC; a parent off stops the stage
 * before any write), the WU5-15 planner (apcie_t6050_ps_rows) for the write rows, ApplePMGR's per-word rule
 * (apcie_ps_next: skip an on word, stop on bit 28 with TARGET != 0xf, WRITE A = w & 0xeffffcff then
 * WRITE B = (A & 0xfffffcf0) | 0xf with 10 us polls bounded at APCIE_PS_WAIT_US per wait). Only the seven ids
 * 143, 144, 145, 156, 179, 180, 182 may be written, at most two stores each (14 total), every store carries
 * TARGET 0xf and nothing is ever switched off. The three `_A` guard words are read between the PHY_SW writes
 * and the AUS5 writes; then the 14 gate words with a PS word plus FAB6/FAB7 are read back. Success prints
 * `pcipt-bringup: stage1 ps <w> writes, <r> words read back, active`; any stop, fault, SError or timeout
 * returns a nonzero status and prints no active claim. No DART, RC, PHY, AUS5-top or port word is touched
 * here (the D-36 DART answer comes from the WU5-7 probe after stage 1).
 *
 * Stages 2..6 stop at the first unavailable dependency. Stage 2 is the controller rows of
 * apcie_t6050_ctrl (plan WU5-12, the D-36 answer): the six AUS5 PS words re-read, all active ->
 * the AXI2AF read-only diff and the `_apcieGPInit`/RC-enable rows with bounded polls; any inactive
 * word is a named refusal (stage 1 owns every PS write). Stage 3 is module power (plan WU5-3,
 * the exact recon R5-Q3 order): admitted only on a clean stage-0 DONE with key size 4 and the live
 * pKW4 fn_reset record; both PERST pre-checks (the port +0x82c bit 0 and the fn_perst pin word
 * output-low) read clean BEFORE any SMC write; then the seeded one-shot power
 * client writes the live on-value to the shared window and sends WRITE_KEY size 4 (already-ON:
 * readback only), the readback must classify ON, and one delay_ms(100) follows on every pass.
 * No MMIO store exists in stage 3 and nothing is ever powered off. Stages 4..6 print the named
 * dependency refusals (wu5-9/wu5-8, wu5-9, wu5-4); stage_max runs 0..N and never executes past
 * the first refusal. There are no speculative rows.
 *
 * Bounds: the S1 wait budget is the seven words' WRITE A/B waits, APCIE_BRINGUP_S1_BOUND_US = 112 ms, inside
 * the plan's 1 s bring-up budget. The S0 bounds (the 4000 ms settle and the 2 x 1000 ms operation bounds of
 * the WU5-5 client, plus one pump step) and the S3 bounds (2 x 1000 ms client operations plus one pump step)
 * are documented separately and are not part of that sum.
 */
#ifndef APCIE_T6050_BRINGUP_H
#define APCIE_T6050_BRINGUP_H

#include "types.h"
#include "apcie_smc_gp13.h"     /* struct apcie_smc_io, APCIE_GP13_WAIT_MS/_OP_MS, enum apcie_pwr_state */
#include "apcie_smc_pwr.h"      /* the stage-3 power client and the pre-check policy (plan WU5-3) */
#include "apcie_t6050_params.h" /* struct apcie_prop_ops, struct apcie_fn_rec */
#include "apcie_t6050_ps.h"     /* APCIE_PS_WAIT_US */

#define APCIE_BRINGUP_STAGE_MAX 6u /* stages 0..6 of the plan; 4..6 are named refusals in this task */

/* The S1 wait budget: 7 PS words x (WRITE A wait + WRITE B wait) of APCIE_PS_WAIT_US (112 ms) <= 1 s. */
#define APCIE_BRINGUP_S1_BOUND_US (7u * 2u * APCIE_PS_WAIT_US)

/* The S0 pump: one state-machine step every APCIE_BRINGUP_S0_PUMP_MS of the caller's clock; the engine bound
 * is the WU5-5 client's own (4000 ms settle + 2 x 1000 ms operations) plus one pump step. */
#define APCIE_BRINGUP_S0_PUMP_MS  10u
#define APCIE_BRINGUP_S0_BOUND_MS (APCIE_GP13_WAIT_MS + 2u * APCIE_GP13_OP_MS + APCIE_BRINGUP_S0_PUMP_MS)

/* The S3 pump: one power-client step every APCIE_BRINGUP_S3_PUMP_MS; the engine bound is the client's own
 * (at most 2 x APCIE_GP13_OP_MS: WRITE_KEY then READ_KEY) plus one pump step. */
#define APCIE_BRINGUP_S3_PUMP_MS  10u
#define APCIE_BRINGUP_S3_BOUND_MS (2u * APCIE_GP13_OP_MS + APCIE_BRINGUP_S3_PUMP_MS)

/* The smallest reply room the engine runs with; with less, nothing is read or written. */
#define APCIE_BRINGUP_MIN_CAP 8192u

enum apcie_bringup_status {
    APCIE_BRINGUP_OK = 0,
    APCIE_BRINGUP_BAD_IO,     /* a NULL seam or too little reply room: nothing read or written */
    APCIE_BRINGUP_BAD_PARAMS, /* the ADT read, the record closure or the planner failed: nothing written */
    APCIE_BRINGUP_FAULT,      /* a guarded access faulted; nothing after it was touched */
    APCIE_BRINGUP_SERROR,     /* an SError after an access; nothing after it was touched */
    APCIE_BRINGUP_TIMEOUT,    /* a PS word did not read ACTUAL 0xf within APCIE_PS_WAIT_US */
    APCIE_BRINGUP_PARENT_OFF, /* a prerequisite or `_A` guard read off: the writes it protects did not run */
    APCIE_BRINGUP_UNRESOLVED, /* bit 28 set with TARGET != 0xf: no PROVEN sequence (ApplePMGR panics here) */
    APCIE_BRINGUP_REFUSED,    /* a store outside the seven-id allow-list, or a stage's named dependency refusal */
};

/* Every input of the engine. WU5-6 binds: smc to the settled trackpad SMC session (apcie_smc_gp13's io
 * table, plus the stage-3 shared-window write), rd/wr32 to the guarded MMIO (0 done, 1 fault with *esr,
 * 2 SError pending), udelay to the busy wait, ps_info to pmgr_ps_info_id (die 0), reg_info to the apcie0
 * ADT reg translation (adt_get_reg, for the stage-2 controller rows and the stage-3 port +0x82c read),
 * gpio_reg_info to the gpio0 "reg" translation (the stage-3 fn_perst pin word), props to the live ADT
 * (apcie_t6050_params_ops_adt), now_ms and delay_ms to the boot clock. Host tests fake them all. */
struct apcie_bringup_io {
    void *ctx;
    const struct apcie_smc_io *smc;
    u32 (*now_ms)(void *ctx);
    void (*delay_ms)(void *ctx, u32 ms);
    int (*rd)(void *ctx, u64 pa, u32 width, u64 *val, u64 *esr);
    int (*wr32)(void *ctx, u64 pa, u32 val, u64 *esr);
    void (*udelay)(void *ctx, u32 us);
    int (*ps_info)(void *ctx, u16 id, u64 *ps_addr, u8 *flags, u16 parents[4]);
    /* The apcie0 ADT reg entry `index` translated to a CPU base (and size) exactly as adt_get_reg
     * translates it for the live ADT (WU5-12 stage 2 takes every controller address from here;
     * reg_info(i) != 0 with *base == 0 or a failure marks the entry absent). */
    int (*reg_info)(void *ctx, u32 index, u64 *base, u64 *len);
    /* The gpio0 "reg" translation of the same live-ADT form (stage 3 reads the fn_perst pin word
     * from gpio0 reg[0] + pin*4; an absent node or entry fails closed, nothing written). */
    int (*gpio_reg_info)(void *ctx, u32 index, u64 *base, u64 *len);
    const struct apcie_prop_ops *props;
};

struct apcie_bringup_res {
    int status; /* enum apcie_bringup_status */
    u8 stage;   /* the last stage run or refused */
    u8 gp13;    /* enum apcie_pwr_state: the FINAL classification — the stage-3 readback when the run
                 * reached stage 3, the stage-0 classification when it stopped at stage_max <= 2.
                 * Under PCIE_WLAN_PWR_LINK it is history only (the gates read pwr/link). */
    u16 writes; /* S1 PS stores (<= 14); stages 3/4 add none (stage 4's port stores are logged, not counted) */
    u8 pwr;     /* the power-link experiment (PCIE_WLAN_PWR_LINK): stage-3 WRITE_KEY ack + the one
                 * 100 ms delay ran; 0 in default/RWPROBE builds */
    u8 link;    /* stage-4 LINKSTS bit0 witness; 0 in default/RWPROBE builds */
};

/* True only for the seven stage-1 write ids: 143, 144, 145, 156, 179, 180, 182. */
bool apcie_bringup_write_id_allowed(u16 id);

/* The named dependency refusal of a later stage (4..6; 0, 1, 2, 3 and > APCIE_BRINGUP_STAGE_MAX have
 * none: 0/1 run, 2 is the controller rows, 3 is module power), without the trailing newline;
 * returns the full length (0 for a stage that has none). */
size_t apcie_bringup_refusal_line(u32 stage, char *buf, size_t cap);

/* Run stages 0..stage_max (clamped to APCIE_BRINGUP_STAGE_MAX) in order, stopping at the first stop, fault,
 * SError, timeout, refusal or failed read; later stages print nothing. The lines go to buf (NUL-terminated;
 * a cut text still ends in a newline). res (may be NULL) gets status/stage/gp13/writes. Returns the length. */
size_t apcie_bringup_run(const struct apcie_bringup_io *io, u32 stage_max, char *buf, size_t cap,
                         struct apcie_bringup_res *res);

/* The WU5-6 launch gate (pure). Default: true only when the engine ran clean (status APCIE_BRINGUP_OK) and the
 * stage-0/final gP13 classification is ON; it is the only result that may lead to the WLAN hand-over. Under
 * PCIE_WLAN_PWR_LINK: true only for a clean engine AND the stage-3 power witness (res.pwr) — gp13 is history. */
bool apcie_bringup_launch_ok(const struct apcie_bringup_res *res);

/* Status-only engine-health predicate (pure): true only for APCIE_BRINGUP_OK. */
bool apcie_bringup_engine_ok(const struct apcie_bringup_res *res);

/* The post-bring-up DART probe gate (pure). Default: engine OK AND gP13 confirmed ON — 2J showed that
 * engine-clean + UNKNOWN is not safe to probe (the run went dark immediately after pcipt-probe: start).
 * Under PCIE_WLAN_PWR_LINK: engine OK AND res.pwr AND res.link — the DART probe additionally requires the
 * trained-link witness. UNKNOWN/OFF and every error/refusal fail closed in every build. */
bool apcie_bringup_probe_ok(const struct apcie_bringup_res *res);

#endif
