/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Guard test requests from the debug core (`cpuperf bias`, `cpuperf unlatch`) to the guard's host, for the stages in which the main core serves no mailbox command (a running guest:
 * main_stage IN_UEFI). Same shape as the G-TS switch gts_enable: the debug core writes one mailbox word, the host reads it. The host of the guard is whichever core runs
 * cpuperf_svc_poll (the EL2 service core, or the vCPU that holds the tick host's step lock), and it serves the request at the top of that poll (struct cpuperf_svc pre_poll), so a
 * request never overlaps the guard's step, the applier or the dead-man judgement. Pure: no clock, no MMIO, no printf (the lines go to the caller's io).
 *
 * RESTART is the one request that does not come back: the host stores the ack CPUPERF_GREQ_RC_RESTARTING first, then calls restart.
 *
 * Words (mailbox guard_req written by the debug core, guard_ack written by the host): bits 63:40 seq (1..0xffffff, wraps past 0), 39:32 kind, 31:0 a signed value (the request: the bias
 * in milli-C, 0 for unlatch; the ack: 0 done, negative errno-like for a refusal). One 64-bit store each, so a reader never sees half a request. A newer request replaces one the host
 * has not read yet; the ack names the seq it answers. TEST-ONLY semantics are unchanged: the bias is added to every guard reading (guard_bias_samples), range +-100000 mC, cleared at every
 * boot and hand-over (it lives in struct cpuperf_svc).
 */
#ifndef CPUPERF_GREQ_H
#define CPUPERF_GREQ_H

#include "types.h"

#define CPUPERF_GREQ_BIAS    1u
#define CPUPERF_GREQ_UNLATCH 2u
#define CPUPERF_GREQ_RESTART 3u  /* the monitor's `reboot`: the host runs the platform restart (smc_restart.h) instead of the debug core's watchdog write */
/* The ack value of a RESTART the host has taken over: the restart does not return on hardware, so this is the only answer a live host gives. The debug core
 * reads it as "the SMC restart is running, its own fallback is the host's"; no ack, or a negative one (-38: this host has no restart), sends the debug core's watchdog write. */
#define CPUPERF_GREQ_RC_RESTARTING 1
#define CPUPERF_GREQ_RC_NO_RESTART (-38)
#define CPUPERF_GREQ_BIAS_MAX_MC 100000 /* equals CPUPERF_BIAS_MAX_MC (cpuperf_raise.h; checked in cpuperf_greq.c) */

static inline u64 cpuperf_greq_pack(u32 seq, u32 kind, s32 val)
{
    return ((u64)(seq & 0xffffffu) << 40) | ((u64)(kind & 0xffu) << 32) | (u32)val;
}
static inline u32 cpuperf_greq_seq(u64 w)
{
    return (u32)(w >> 40);
}
static inline u32 cpuperf_greq_kind(u64 w)
{
    return (u32)(w >> 32) & 0xffu;
}
static inline s32 cpuperf_greq_val(u64 w)
{
    return (s32)(u32)w;
}

/* The debug core's side: refuse (-22, nothing stored) an unknown kind or a bias outside the range, else store the next request (one release store) and return 0 with *seq_out its seq.
 * req is the mailbox word guard_req; only the monitor posts, so the seq comes from the word itself (it survives a debug-core restart). */
static inline int cpuperf_greq_post(u64 *req, u32 kind, s64 val, u32 *seq_out)
{
    u32 seq;

    if (kind == CPUPERF_GREQ_UNLATCH || kind == CPUPERF_GREQ_RESTART)
        val = 0;
    else if (kind != CPUPERF_GREQ_BIAS || val < -CPUPERF_GREQ_BIAS_MAX_MC || val > CPUPERF_GREQ_BIAS_MAX_MC)
        return -22;
    seq = (cpuperf_greq_seq(__atomic_load_n(req, __ATOMIC_ACQUIRE)) + 1u) & 0xffffffu;
    if (!seq)
        seq = 1;
    __atomic_store_n(req, cpuperf_greq_pack(seq, kind, (s32)val), __ATOMIC_RELEASE);
    *seq_out = seq;
    return 0;
}

/* The host's side: the state it keeps (the words are the mailbox's; either NULL: no mailbox, nothing served) and the one call. */
struct cpuperf_svc;
struct cpuperf_raise_io;
struct cpuperf_greq {
    u64 *req, *ack; /* the mailbox words, accessed only through __atomic builtins */
    u32 done; /* the last seq served */
    void (*restart)(void); /* RESTART: the platform restart as the guard's host runs it (smc_restart.h platform_restart_hosted); NULL: refused with CPUPERF_GREQ_RC_NO_RESTART. Does not return on hardware. */
};

/* If guard_req holds a seq not served yet: serve it (bias: validate, set s->bias_mc, say what changed; unlatch: cpuperf_unlatch_exec, which checks, says and clears), then store the ack
 * word. true = a request was served. Must run on the core that calls cpuperf_svc_poll, outside of it. */
bool cpuperf_greq_serve(struct cpuperf_svc *s, struct cpuperf_greq *g, const struct cpuperf_raise_io *io);

#endif
