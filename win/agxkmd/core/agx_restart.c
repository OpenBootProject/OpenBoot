/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_restart.h. Pure. */
#include "agx_restart.h"
#include <string.h>

#if defined(_MSC_VER) && !defined(__clang__) /* this file is in the shared core since S2: the Windows build (cl) compiles it too */
static int leak_fmt(char *out, size_t cap, agx_leak_vfmt_fn vfmt, const char *fmt, ...);
#else
static int leak_fmt(char *out, size_t cap, agx_leak_vfmt_fn vfmt, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
#endif
static int leak_fmt(char *out, size_t cap, agx_leak_vfmt_fn vfmt, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vfmt(out, cap, fmt, ap);
    va_end(ap);
    return n;
}

const char *agx_rs_status_name(enum agx_rs_status s)
{
    return s == AGX_RS_KNOWN ? "KNOWN" : s == AGX_RS_OURS ? "OURS" : "CANDIDATE";
}

static void def(struct agx_rs_plan *p, enum agx_rs_id id, const char *name, const char *row, const char *q, enum agx_rs_status st, bool mandatory)
{
    struct agx_rs_step *s = &p->step[id];

    s->id = id;
    s->name = name;
    s->row = row;
    s->q = q;
    s->status = st;
    s->mandatory = mandatory;
    s->enabled = true;
    s->skip = false;
    s->why = "";
}

static void skip(struct agx_rs_plan *p, enum agx_rs_id id, const char *why)
{
    p->step[id].skip = true;
    p->step[id].enabled = false;
    p->step[id].why = why;
}

/* the step cannot run: mandatory ones refuse the whole plan, optional ones are reported as skipped */
static void off(struct agx_rs_plan *p, enum agx_rs_id id, const char *row, const char *q, const char *why)
{
    struct agx_rs_step *s = &p->step[id];

    s->enabled = false;
    s->row = row;
    s->q = q;
    s->why = why;
    if (!s->mandatory)
        s->skip = true;
}

void agx_rs_plan_build(struct agx_rs_plan *p, const struct agx_rs_in *in)
{
    memset(p, 0, sizeof *p);
    p->forced = in->forced;
    p->full = in->full;
    p->refuse_step = -1;

    def(p, AGX_RS_JOBS, "jobs-quiet", "E1", "-", AGX_RS_KNOWN, true);
    def(p, AGX_RS_PARKED, "not-parked", "B6", "Q15", AGX_RS_CANDIDATE, true);
    def(p, AGX_RS_DEVCTL, "devctl-power-down", "A23", "Q4", AGX_RS_CANDIDATE, false);
    def(p, AGX_RS_DISARM, "rx-disarm", "A25", "-", AGX_RS_KNOWN, true);
    def(p, AGX_RS_RTKIT1, "rtkit-pwr-role1", "A22a", "Q3", AGX_RS_CANDIDATE, false);
    def(p, AGX_RS_RTKIT0, "rtkit-pwr-role0", "A22a", "Q3", AGX_RS_CANDIDATE, false);
    def(p, AGX_RS_HALT1, "asc-halt-role1", "A24", "Q1/Q12", AGX_RS_CANDIDATE, true);
    def(p, AGX_RS_HALT0, "asc-halt-role0", "A21", "Q1/Q11", AGX_RS_CANDIDATE, true);
    def(p, AGX_RS_LIVE_CLEAR, "fw-live-clear", "C3", "-", AGX_RS_OURS, true);
    def(p, AGX_RS_UCTX, "user-ctx-records", "B3", "-", AGX_RS_OURS, true);
    def(p, AGX_RS_CTX0, in->cand_ctx0_clear ? "ctx0-record-clear" : "ctx0-record-keep", "A10", "Q7", in->cand_ctx0_clear ? AGX_RS_CANDIDATE : AGX_RS_OURS, true);
    def(p, AGX_RS_RENDER, "render-teardown", "B4", "-", AGX_RS_OURS, true);
    def(p, AGX_RS_RTBUF, "rtkit-buffers", "A22b", "-", AGX_RS_OURS, true);
    def(p, AGX_RS_BRINGUP, "bringup-teardown", "A11", "-", AGX_RS_OURS, true);
    def(p, AGX_RS_POWER, "power-domains-off", "A7", "Q5/Q13/Q14", AGX_RS_CANDIDATE, in->full);
    def(p, AGX_RS_SNAPSHOT, "fw-image-snapshot", "C10", "Q2", AGX_RS_CANDIDATE, false);
    def(p, AGX_RS_POOL, "pool-reset", "C5", "Q10", AGX_RS_OURS, true);
    def(p, AGX_RS_GFXRESET, "gfx-reset-pulse", "A21", "Q27/Q1", AGX_RS_CANDIDATE, true);
    def(p, AGX_RS_RESET, "struct-reset", "A3", "-", AGX_RS_OURS, true);

    /* preconditions (nothing touched yet): each refuses the whole plan through the first step */
    if (in->fault_latched)
        off(p, AGX_RS_JOBS, "C16", "-", "the monitor's MMIO fault latch is set, every register access would be dropped: reset the monitor");
    else if (!in->forced && in->e730 != 0)
        off(p, AGX_RS_JOBS, "B7", "-", "the recovery handshake state is not 0 (the firmware stopped itself or a recovery is pending): use `agxfw stop <mode> 1` (forced)");
    else if (!in->forced && in->sapt_fatal)
        off(p, AGX_RS_JOBS, "C15", "Q8", "the SAPT fatal latch is set: use `agxfw stop <mode> 1` (forced)");
    else if (!in->forced && in->crash)
        off(p, AGX_RS_JOBS, "D6", "-", "the firmware offered a crashlog with a CLHE record: use `agxfw stop <mode> 1` (forced)");
    else if (!in->forced && in->jobs)
        off(p, AGX_RS_JOBS, "E1", "-", "a ring entry is still in flight: wait (`agxfw poll`) or use `agxfw stop <mode> 1` (forced)");
    else if (in->forced)
        p->step[AGX_RS_JOBS].why = "forced: no wait for jobs";

    if (in->parked && !in->cand_parked)
        off(p, AGX_RS_PARKED, "B6", "Q15", "the GPU is idle-parked: boot without bit 0x200000, or build with AGX_STOP_PARKED=1 (the ASC windows may fault while parked)");
    else if (!in->parked)
        p->step[AGX_RS_PARKED].why = "GPU awake";

    /* the optional message steps */
    if (in->forced) {
        skip(p, AGX_RS_DEVCTL, "forced order: a hung firmware does not answer messages (A23, Q4)");
        skip(p, AGX_RS_RTKIT1, "forced order: a hung firmware does not answer messages (A22a, Q3)");
        skip(p, AGX_RS_RTKIT0, "forced order: a hung firmware does not answer messages (A22a, Q3)");
    } else {
        skip(p, AGX_RS_DEVCTL, in->cand_devctl ? "A23, Q4: AGX_STOP_DEVCTL=1 but no sender exists, the devctl message is incomplete in the inventory (flags and payload beyond +4)"
                                               : "A23, Q4: not implemented, the devctl message is incomplete in the inventory");
        if (!in->cand_rtkit_pwr) {
            skip(p, AGX_RS_RTKIT1, "A22a, Q3: build with AGX_STOP_RTKIT_PWR=1");
            skip(p, AGX_RS_RTKIT0, "A22a, Q3: build with AGX_STOP_RTKIT_PWR=1");
        }
    }
    if (!in->role1) {
        skip(p, AGX_RS_RTKIT1, "role 1 not booted");
        skip(p, AGX_RS_HALT1, "role 1 not booted");
    }
    if (!in->asc0) {
        skip(p, AGX_RS_RTKIT0, "gfx-asc never started");
        skip(p, AGX_RS_HALT0, "gfx-asc never started");
    }
    if (!in->fw_live)
        skip(p, AGX_RS_LIVE_CLEAR, "fw_live not set (the ladder never reached RUN)");

    /* the halts: mandatory when the ASC was started */
    if (!in->cand_asc_halt) {
        if (!p->step[AGX_RS_HALT1].skip)
            off(p, AGX_RS_HALT1, "A24", "Q1/Q12", "build with AGX_STOP_ASC_HALT=1 (CPU_CONTROL bit 4 halt, regs.h:187-197 recipe)");
        if (!p->step[AGX_RS_HALT0].skip)
            off(p, AGX_RS_HALT0, "A21", "Q1/Q11", "build with AGX_STOP_ASC_HALT=1 (CPU_CONTROL bit 4 halt, regs.h:187-197 recipe)");
    }

    if (!in->full)
        skip(p, AGX_RS_POWER, "soft stop: the GPU domains stay on (A7, Q5)");
    else if (!in->cand_power)
        off(p, AGX_RS_POWER, "A7", "Q5/Q13/Q14", "build with AGX_STOP_POWER=1 (agx_power_off path, maintainer decision), or use mode 0 (soft)");

    if (!in->cand_snapshot)
        skip(p, AGX_RS_SNAPSHOT, "C10, Q2: build with AGX_FW_SNAPSHOT=1 and the AGX_FW*_SNAP_PA/BYTES extents; the next boot restarts on a used image");
    else if (!in->snap_taken)
        skip(p, AGX_RS_SNAPSHOT, "C10, Q2: no snapshot was taken (extents 0 or boot before the flag): the next boot restarts on a used image");

    if (!in->cand_gfx_reset) {
        p->step[AGX_RS_GFXRESET].hidden = true;
        skip(p, AGX_RS_GFXRESET, "AGX_STOP_GFX_RESET=0");
    } else if (in->full) {
        skip(p, AGX_RS_GFXRESET, "full stop: the GFX domain is powered off, there is nothing to pulse (Q27)");
    } else if (!in->gfx_on) {
        off(p, AGX_RS_GFXRESET, "A7", "Q27", "the GFX PS word actual level is not 0xf (powered off or idle-parked): the reset pulse needs an active domain (pmgr.c:304 rule)");
    }

    for (unsigned i = 0, n = 0; i < AGX_RS_COUNT; i++) {
        struct agx_rs_step *s = &p->step[i];

        if (!s->hidden)
            p->num[i] = ++n;
        p->n = n;
        if (s->mandatory && !s->enabled && !s->skip) {
            p->refused = true;
            p->refused_mask |= 1u << i;
            if (p->refuse_step < 0)
                p->refuse_step = (int)i;
        }
        if (s->enabled && !s->skip)
            p->n_enabled++;
    }
}

bool agx_leak_clean(const struct agx_stop_leak *l)
{
    if (l->ttbat_user_valid != 0 || l->mm_extents != l->mm_extents_before || l->shl2_ours != l->shl2_before)
        return false;
    return l->keep_mem || l->pool_used_after_reset == l->pool_mark;
}

int agx_leak_line(char *out, size_t cap, agx_leak_vfmt_fn vfmt, const char *prefix, const struct agx_stop_leak *l)
{
    int n;

    if (cap)
        out[0] = 0;
    if (vfmt == NULL || cap == 0)
        return 0;
    n = leak_fmt(out, cap, vfmt,
                 "%sleak check: cycle %u: pool high-water 0x%llx, used 0x%llx before the reset and 0x%llx after, %u leaked free(s); shared-L2 entries ours %u; TTBAT user records valid %u (non-zero %u); mm extents %u: %s%s",
                 prefix, l->cycle, (unsigned long long)l->pool_high, (unsigned long long)l->pool_used_before_reset, (unsigned long long)l->pool_used_after_reset, l->leaked_frees,
                 l->shl2_ours, l->ttbat_user_valid, l->ttbat_user_nonzero, l->mm_extents, agx_leak_clean(l) ? "clean" : "LEAK",
                 l->keep_mem ? " (memory kept on request: the pool words grow by design)" : "");
    return n;
}

bool agx_leak_same(const struct agx_stop_leak *a, const struct agx_stop_leak *b)
{
    return a->pool_high == b->pool_high && a->pool_used_before_reset == b->pool_used_before_reset && a->pool_used_after_reset == b->pool_used_after_reset &&
           a->shl2_ours == b->shl2_ours && a->ttbat_user_valid == b->ttbat_user_valid && a->mm_extents == b->mm_extents;
}
