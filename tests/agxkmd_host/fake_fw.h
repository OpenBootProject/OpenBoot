// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* A scripted gfx-asc behind fake_os, for end-to-end host runs of the ladder (Tasks 9 and 17). It plays the firmware side of the RTKit
 * mailbox the core talks to; the word formats are the ones test_rtkit.c already scripts (see agx_rtkit.h [PROVEN]).
 *
 * The firmware "runs" once the host has written CPU_CONTROL with RUN set (agx_asc_start's last device write); before that the outbox
 * reads empty. Script, every step driven by a host word, never by a count:
 *   RUN written            -> HELLO (min 11, max 12) on ep 0
 *   host HELLO_ACK         -> EP_ROLLCALL, group 1, bits 0 and 1 (eps 0x20 and 0x21), done bit, on ep 0
 *   host rollcall reply    -> nothing (the core does not wait for anything after it)
 *   host START_EP 0x20/0x21-> recorded, nothing sent (the core waits for no ack; the observation has no START_EP ack, so none is invented)
 *   host AP_PWR_STATE      -> recorded, nothing sent (the core waits for no ack)
 *   host init word on 0x20 -> the ready word 0x0009<<48 on ep 0x20, but only when both endpoints were started and the word is
 *                             0x81<<48 | a 44-bit address; otherwise a protocol error is counted and no ready word follows
 *   host 0x89 ack on 0x21  -> recorded
 * Mechanics: the model watches the fake_os write log (so it sees the value of every host word) and the reads of OUTBOX0_CTRL and
 * OUTBOX0_DATA0 (the first poll the core makes after a write; DATA0 is the last read of a pair and pops the word). It does not model
 * the interrupt line, the FIFO depth beyond FAKE_FW_QUEUE, or any other register. One firmware per process at a time (the read hook
 * has no context pointer), plus at most one second firmware on another ASC base (fake_fw_attach2). */
#ifndef FAKE_FW_H
#define FAKE_FW_H

#include <stdint.h>
#include "fake_os.h"
#include "agx_uat.h"

#define FAKE_FW_QUEUE 8

struct fake_fw {
    fake_os *f;
    uint64_t asc;                 /* ASC core block base (dev.asc_base) */
    unsigned stage;               /* 0 waiting for RUN, 1 HELLO sent, 2 rollcall sent, 3 ready sent */
    uint64_t sent[64][2];         /* every host word, in order: {word0, word1}; nsent counts them all, only the first 64 are kept */
    unsigned nsent;
    uint64_t init_va;             /* the 44-bit address A of the init word; the firmware reads the block at agx_fwcpu_init_va(A) (slot 2, plan AU4-4) */
    unsigned init_words;          /* init words seen */
    unsigned acks;                /* 0x89 acks seen on ep 0x21 */
    unsigned started_eps;         /* bit 0: START_EP 0x20 seen, bit 1: START_EP 0x21 seen */
    unsigned protocol_errors;     /* a host word the script did not expect (wrong order, wrong ep, init before START_EP) */
    unsigned no_ready;            /* test switch: record the init word but never send the ready word (a firmware that hangs) */
    /* the state-block ring slots. Set after fake_fw_attach (like no_ready). With uat == NULL a devctl kick is only counted. */
    struct agx_uat *uat;          /* the UAT the host programmed: the firmware's own view of GPU VAs (ctx AGX_UAT_CTX_FW) */
    unsigned devctl_kicks;        /* 0x84000000000011 kicks on ep 0x21 seen after the ready word */
    unsigned devctl_entries;      /* devctl entries the kicks consumed (read -> tail) */
    uint32_t last_opcode;         /* opcode of the newest consumed devctl entry */
    unsigned events_posted;       /* type-1 event entries posted */
    unsigned ring_errors;         /* a slot or ring address the firmware could not translate, or a ring state it could not follow */
    /* WORK-SUBMISSION-RE.md section 6 model (Stage A and B), set after fake_fw_attach: with uat set, a CL DataMaster kick
     * (0x0083000000000002) walks CL ring k = 0 from the state block's descriptor 2, then each entry's P/H/array from H+0x00 to the
     * entry's end index, takes record 0xf (queue id and queue FW VA, as F:0xfffffc000001248c case 0xf) and stores P+0x1c, H+0x30,
     * H+0x00 := end, then cfi and read := write. With gfx set too, an addKicks pair ([gfx+0x4090] = q << 44 | 0x20080000021018, then
     * [gfx+0x4098] = count) consumes count kick entries of that queue from TS 1 on: a type-0x11 record behind entry +0x10 has its value
     * (+0x14) stored at the address in +0x04, then one type-1 event with bit +0x18 and the mailbox word 0x42 << 48 on ep 0x20 follow. */
    uint64_t gfx;
    unsigned dm_kicks, dm_entries, cfg_records, nops, wake_kicks;
    uint32_t ksm_q;               /* queue of the newest record 0xf */
    uint64_t ksm_qfwva;           /* its queue FW VA (record +0x10); 0 = no queue configured */
    unsigned cl_skips;            /* type-3 records completed behind a skip entry */
    uint64_t ksm_ts;              /* next TS the model consumes (starts at 1) */
    uint64_t pend_4090;
    /* GFX1 bring-up: a second instance (fake_fw_attach2) and the order of what both saw. seq values come from one counter shared by both
     * instances (reset by fake_fw_attach), bumped when the host pops a ready word and when an instance sees its first 0x89 ack. */
    unsigned ready_pop_seq;       /* when the host read this firmware's ready word (0 = never) */
    unsigned ack_seq;             /* when this firmware saw its first 0x89 ack (0 = never) */
    /* Task E (`agxfw stop`): the halt model, off by default (halt_mode 0 = a write that clears CPU_CONTROL bit 4 is only logged, as before). Set after fake_fw_attach.
     *  halt_mode 1: the ASC honours the halt candidate (agx_regs.h:187-197): a CPU_CONTROL write with RUN clear stops the script (outbox emptied, the endpoints forget they were
     *               started), IDLE_STATUS (asc+0x8000) then reads 1 (idle) unless idle_never is set; a later RUN write starts the script again (HELLO once more).
     *  halt_mode 2: the ASC does not halt: CPU_CONTROL reads RUN set whatever the host wrote (the FAILED path).
     * pwr_ack: answers AP_PWR_STATE QUIESCED (0xb<<52 | state, ack of the same type) and IOP_PWR_STATE (6<<52 | state, ack 7<<52 | state) after the ready word, as rtkit.c:702-753 expects. */
    unsigned halt_mode, idle_never, pwr_ack;
    /* Task E (GFX reset pulse, the task notes 5(c)): run_dead = a halted ASC ignores RUN (the hardware result of rs3) until fake_fw_reset (the PMGR reset pulse) was seen; cpu_status = the value
     * CPU_STATUS reads once the ASC was halted (0x6d), 0x6a after the reset (the iBoot-halted value of docs/mtp-bringup.md). Off by default. */
    unsigned run_dead, ignored_runs, cpu_status;
    unsigned halts, runs;         /* halts honoured, RUN writes that started the script */
    unsigned halted;              /* the ASC is halted now (halt_mode 1) */
    unsigned ap_quiesced, iop_quiesced;
    /* Task E (AGX_STOP_RTKIT_WAKE): the wake word IOP_PWR_STATE 0x220 (rtkit.c:527-532). wake_mode 0: the word is recorded (wakes, wake_stage = the stage it met) and ignored, HELLO comes anyway;
     * wake_mode 1: a firmware halted after it acked the quiesce messages sits quiesced: the next RUN sends nothing until the wake word arrives, then it answers the ack (7<<52 | 0x220) and HELLO. */
    unsigned wake_mode, wakes, wake_stage, wake_pending;
    /* internal */
    size_t scanned;               /* write-log entries already looked at */
    uint64_t pend_w0;             /* the latest INBOX0_DATA0 write (word0 of the item whose DATA1 write completes it) */
    uint64_t q[FAKE_FW_QUEUE][2]; /* firmware -> host, oldest first */
    unsigned qn;
};

/* Hook the firmware into f (f->on_read; a hook already set is called first) and start looking at the write log from now on. */
void fake_fw_attach(struct fake_fw *fw, fake_os *f, uint64_t asc_base); /* zeroes *fw: set switches (no_ready) after it */
/* A second firmware on another ASC base of the same f (gfx1-asc), after fake_fw_attach: both are served by the same hooks. */
void fake_fw_attach2(struct fake_fw *fw, fake_os *f, uint64_t asc_base);

/* Lifetime rule: *fw is usually a test's stack variable, and the hooks and the static "active" point at it. Call this at the end of every
 * test that called fake_fw_attach: it clears the hooks of fw->f and the statics (for the first instance: both instances; for the second:
 * that one only). The firmware preserves OUTBOX0_CTRL bit 0 (the host's
 * gate) when it rewrites the pending count, so the gate reads back as the host wrote it. */
void fake_fw_detach(struct fake_fw *fw);
/* Forget the host write log (fake_os keeps at most FAKE_OS_MAX_WRITES): a test that runs many boots in one process calls this between cycles, when the firmware has seen every write. */
void fake_fw_log_reset(struct fake_fw *fw);
/* the PMGR reset pulse reached this ASC: it runs again on RUN and CPU_STATUS reads the reset value */
void fake_fw_reset(struct fake_fw *fw);
/* Hardware fact (run rs2-a-1): once the firmware is running, the qword at hand-off +0x08 reads the builder's value with its low 16-bit field raised by one. With q8 set, the first
 * instance does that when it sees its first 0x89 ack. NULL (the default, and after fake_fw_detach) = the fake leaves the page alone. */
void fake_fw_set_handoff(uint64_t *q8);

/* The firmware's case-4 (barrier) decision, VR3 Q5 [PROVEN] fw 0xfffffc00000126c4-0x12770, 0x12ad8-0x12af8, 0x1361c-0x1362c, 0x1f708-0x1f710.
 * Returns 1 (done) or 0 (parked). Done when (int32_t)(value - stamp_word) < 1. Else last = (q_state == 1 ? q_last_key : default_time + 0xffffffffff);
 * when bit 39 of (last - ts) is clear: old = *c_slot, *c_slot = -2, and if old != -2 *dm_word = ((uint64_t)old << 32) | 0x40000d0000 and
 * *dm_emitted = 1 (else 0); done. Otherwise: no waiter -> 0, waiter -> (waiter_34 != 0). *dm_emitted is set to 0 on every call. */
int fake_fw_barrier_eval(const void *rec, uint32_t stamp_word, uint8_t q_state, uint64_t q_last_key, uint64_t default_time,
                         int32_t *c_slot, int have_waiter, uint32_t waiter_34, uint64_t *dm_word, int *dm_emitted);

#endif
