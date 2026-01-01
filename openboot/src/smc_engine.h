/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC request engine: asynchronous read-only requests over a non-blocking transport, matched to
 * replies by the 4-bit message ID, with a per-request timeout and a dead-transport rule (design
 * D§5.1.2). Pure: types.h and smc_proto.h only, the clock comes from the transport, no MMIO, no
 * printf, never sleeps or waits.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver.
 *
 * No write by construction: submit refuses every opcode except READ_KEY 0x10, GET_KEY_BY_INDEX
 * 0x12 and GET_KEY_INFO 0x13 (smc_op_allowed). WRITE_KEY, RW_KEY and INITIALIZE never pass
 * through the engine, unless an image opted one opcode in with smc_eng_allow_op (CPUPERF_FANS=1: the fan controller's write).
 *
 * ID states: FREE -> SENT (submit) -> DONE (matching reply) -> FREE (poll);
 *            SENT -> LOST (older than timeout_us) -> FREE (late reply with that ID).
 * A SENT or LOST ID is never handed out again, so a late reply cannot complete a newer request.
 * Dead (sticky until reboot): three consecutive timeouts, all 16 IDs LOST, or try_recv < 0. */
#ifndef SMC_ENGINE_H
#define SMC_ENGINE_H

#include "types.h"

#define SMC_ENG_EPERM (-1)
#define SMC_ENG_EIO (-5)
#define SMC_ENG_EBUSY (-16)
#define SMC_ENG_EINVAL (-22)
#define SMC_ENG_ETIMEDOUT (-110)

#define SMC_REQ_TIMEOUT_US 20000u /* UNRESOLVED U-B3: conservative until H2 measures latency */
#define SMC_ENG_PUMP_MAX 32u      /* messages drained per pump */
#define SMC_ENG_IDS 16u           /* 4-bit ID field [15:12] (PROVEN layout, D§5.1.1) */
#define SMC_ENG_DEAD_TIMEOUTS 3u  /* consecutive timeouts that make the engine dead */

struct smc_xport {
    bool (*try_send)(void *ctx, u64 msg);  /* false: mailbox full now; never waits */
    int (*try_recv)(void *ctx, u64 *msg);  /* 1: one endpoint-0x20 message; 0: none; <0: transport crashed */
    u64 (*now_us)(void *ctx);
    void *ctx;
};

enum smc_req_state { SMC_REQ_FREE, SMC_REQ_SENT, SMC_REQ_DONE, SMC_REQ_LOST };

struct smc_engine_ctr {
    u32 sent, done, err, timeouts, late, stray, notif, full, crashed, perm;
};

struct smc_engine {
    const struct smc_xport *x;
    u32 timeout_us;
    u8 next_id;
    u8 state[16];   /* enum smc_req_state per ID */
    u64 sent_us[16];
    u64 reply[16];
    u8 consecutive_timeouts;
    bool dead;
    u8 extra_op; /* one more opcode submit accepts besides the three reads (smc_eng_allow_op); 0 none */
    struct smc_engine_ctr ctr;
};

/* timeout_us 0 selects SMC_REQ_TIMEOUT_US; first_id (low 4 bits) is the first ID handed out, so
 * the session glue can skip the IDs the trackpad AFE session (or the own recipe's INITIALIZE) already used. */
void smc_eng_init(struct smc_engine *e, const struct smc_xport *x, u32 timeout_us, u8 first_id);
/* Changes the per-request timeout; 0 selects SMC_REQ_TIMEOUT_US. Refused (false, nothing changed) while any ID is SENT,
 * so no request in flight is judged by a limit it was not sent under. LOST IDs keep their state (a late reply still
 * frees them), DONE IDs are untouched. Used by the key probe (smc_probe.h) to lengthen the timeout for its walk only. */
bool smc_eng_set_timeout(struct smc_engine *e, u32 timeout_us);
/* Opt-in for ONE more opcode (the fan controller's SMC write, fanctl.c, CPUPERF_FANS=1 images only). Nothing in this file names a
 * write opcode and smc_op_allowed stays the three read opcodes; an engine nobody called this on refuses everything else with EPERM.
 * op 0 withdraws it. */
void smc_eng_allow_op(struct smc_engine *e, u8 op);
/* 0 (sent, *id set) | EIO dead | EPERM opcode | EINVAL ID bits set | EBUSY (no FREE ID, or
 * mailbox full: nothing sent, state unchanged) */
int smc_eng_submit(struct smc_engine *e, u64 cmd_without_id, u8 *id);
/* drain at most SMC_ENG_PUMP_MAX messages, then time out every SENT request older than timeout_us;
 * no-op on a dead engine */
void smc_eng_pump(struct smc_engine *e);
/* 1 done, RESULT 0 | 0 pending | EIO (RESULT != 0; or SENT on a dead engine, which turns the ID
 * LOST) | ETIMEDOUT (the ID is or just became LOST) | EINVAL (FREE or out-of-range ID). On 1 and on
 * the RESULT != 0 EIO the reply word is stored in *reply and the ID is freed. */
int smc_eng_poll(struct smc_engine *e, u8 id, u64 *reply);
/* Synchronous: submit (EBUSY retried with pump until timeout_us), then pump + poll until done or
 * timed out. Spins, never sleeps. 0 (reply in *reply) | EIO | ETIMEDOUT | EPERM | EINVAL | EBUSY
 * (never sent within timeout_us). */
int smc_eng_run(struct smc_engine *e, u64 cmd_without_id, u64 *reply);

#endif
