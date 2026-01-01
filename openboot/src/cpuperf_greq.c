/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See cpuperf_greq.h. */

#include "cpuperf_greq.h"
#include "cpuperf_raise.h"
#include <stdio.h>

_Static_assert(CPUPERF_GREQ_BIAS_MAX_MC == CPUPERF_BIAS_MAX_MC, "the debug core's range check and the guard's are one range");

bool cpuperf_greq_serve(struct cpuperf_svc *s, struct cpuperf_greq *g, const struct cpuperf_raise_io *io)
{
    u64 w;
    u32 seq, kind;
    s32 old, v;
    int rc = -22;
    char line[160];

    if (!g->req || !g->ack)
        return false;
    w = __atomic_load_n(g->req, __ATOMIC_ACQUIRE);
    seq = cpuperf_greq_seq(w);
    if (!seq || seq == g->done)
        return false;
    g->done = seq;
    kind = cpuperf_greq_kind(w);
    if (kind == CPUPERF_GREQ_BIAS) {
        if (cpuperf_bias_valid(cpuperf_greq_val(w), &v)) {
            old = s->bias_mc;
            s->bias_mc = v; /* the guard reads it at its next round (guard_bias_samples) */
            snprintf(line, sizeof line, "cpuperf: bias %d -> %d mC (TEST ONLY; posted by the debug core, request %u, applied by the guard host; the next round steps with it)", old, v, seq);
            rc = 0;
        } else {
            snprintf(line, sizeof line, "cpuperf: bias refused: %d mC is outside +-%d (request %u)", cpuperf_greq_val(w), CPUPERF_BIAS_MAX_MC, seq);
        }
        io->say(io->ctx, line);
    } else if (kind == CPUPERF_GREQ_UNLATCH) {
        rc = cpuperf_unlatch_exec(s, io) < 0 ? -22 : 0; /* prints its own lines */
    } else if (kind == CPUPERF_GREQ_RESTART) {
        if (g->restart) { /* the debug core waits for this ack, then for the reset: the restart itself does not return on hardware */
            snprintf(line, sizeof line, "cpuperf: restart requested by the debug core (request %u), platform restart", seq);
            io->say(io->ctx, line);
            __atomic_store_n(g->ack, cpuperf_greq_pack(seq, kind, CPUPERF_GREQ_RC_RESTARTING), __ATOMIC_RELEASE);
            g->restart();
            rc = 0; /* returned: only a host test gets here */
        } else {
            rc = CPUPERF_GREQ_RC_NO_RESTART;
        }
    } else {
        snprintf(line, sizeof line, "cpuperf: guard request %u of unknown kind %u ignored", seq, kind);
        io->say(io->ctx, line);
    }
    __atomic_store_n(g->ack, cpuperf_greq_pack(seq, kind, rc), __ATOMIC_RELEASE);
    return true;
}
