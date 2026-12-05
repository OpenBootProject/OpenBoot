/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_fwboot.h. Every hardware fact used here is the core's (win/gpu/agxkmd/core, each constant with its source there); this file adds
 * the EL2 inputs, the outcome report and the read-only state block. */
#include "agx_fwboot.h"
#include "agx_asc_mbox.h"
#include "agx_power.h"
#include "agx_regs.h"
#include "agx_render_replay.h"
#include "agx_render_clear.h"
#include "agx_dvfs.h"
#include "agx_crash.h"
#include "agx_gpu_job.h"
#include "agx_gpu_submit.h"
#include "agx_rplfile.h"
#include "agx_rtqfile.h"
#include "agx_rndbench.h"
#include "agx_multi.h"
#include <stdarg.h>
#include <string.h>

/* struct agx_gpu (core) holds AGX_GPU_UCTX_N user contexts, the monitor addresses AGX_FWBOOT_UCTX_N of them (8 with AGX_MULTI): both must agree (openboot/Makefile passes the core value) */
_Static_assert(AGX_FWBOOT_UCTX_N == AGX_GPU_UCTX_N, "AGX_GPU_UCTX_N must be 8 with AGX_MULTI=1 and 3 otherwise (openboot/Makefile, tests/agx_el2_host/Makefile)");

#define LOG(s, ...) agx_log(&(s)->os.os, __VA_ARGS__)

/* AGX_DIAG=1 (openboot/Makefile): the read-only diagnostics that were written to rule hypotheses in or out and are not needed to boot the GPU, run a job or recover it
 * (recover read-outs, the DVFS wake trace and utilisation sampler, render buffer dumps / poke, the render pointer and register read-outs). Off by default: the EL2
 * image has no room for them (tidy-report.md). The commands stay; a gated one says so. */
#ifndef AGX_DIAG
#define AGX_DIAG 0
#endif
/* Task E (`agxfw stop` / restart; the task notes, the task notes): every step whose correctness on hardware is UNKNOWN is a build flag, default 0 (openboot/Makefile, host tests
 * tests/agx_el2_host/Makefile AGX_STOP_ALL=1). With a flag at 0 the plan (agx_restart.c) refuses the command before anything is touched, naming the inventory row and question.
 *  AGX_STOP_ASC_HALT 1  Q1/Q12: the halt recipe of agx_regs.h:187-197 on gfx1-asc then gfx-asc, bounded wait on IDLE_STATUS, read-back verdict
 *  AGX_STOP_RTKIT_PWR 1 Q3:     AP_PWR_STATE QUIESCED then IOP_PWR_STATE quiesced with bounded ack waits, role 1 then role 0 (openboot/src/rtkit.c:702-753, rtkit_pwr.h)
 *  AGX_STOP_DEVCTL 1    Q4:     accepted but not implemented (the devctl power-down message is incomplete in the inventory); the step says so
 *  AGX_STOP_POWER 1     Q5:     `agxfw stop 1` powers the GPU domains off through agx_power_off_stopped (agx_power_off minus the firmware drain wait), D-6 for this call only
 *  AGX_STOP_PARKED 1    Q15:    stop without waking an idle-parked GPU (the ASC windows may fault while parked)
 *  AGX_STOP_CTX0_CLEAR 1 Q7:    stop removes the ctx-0 record (SPTM remove + CPU TLBI) instead of keeping it (candidate A: same root PAs, record kept)
 *  AGX_STOP_UAT_FULL 1  Q6:     the boot after a stop may take the never-run full UAT programming path when 0xd08000 reads 0
 *  AGX_FW_SNAPSHOT 1    Q2/C10: copy of the two firmware images before the first RUN, restored before a re-RUN (extents: struct agx_gpu_in fw_snap_*) */
#ifndef AGX_STOP_ASC_HALT
#define AGX_STOP_ASC_HALT 0
#endif
#ifndef AGX_STOP_RTKIT_PWR
#define AGX_STOP_RTKIT_PWR 0
#endif
#ifndef AGX_STOP_GFX_RESET
#define AGX_STOP_GFX_RESET 0 /* Q27: 1 = the m1n1 reset pulse on the GFX PS word after the soft stop's teardown, 2 = macOS' longer sequence (the task notes 5(c)2, 5(c)3; agx_power.c agx_power_gfx_reset_pulse) */
#endif
#ifndef AGX_PWR_ON_CLR11
#define AGX_PWR_ON_CLR11 0 /* the power-up candidates of the task notes 5(b) live in core/agx_power.c (same macros); named here for the plan line */
#endif
#ifndef AGX_PWR_ON_DIS10
#define AGX_PWR_ON_DIS10 0
#endif
#ifndef AGX_PWR_OFF_NORET
#define AGX_PWR_OFF_NORET 0
#endif
#ifndef AGX_PWR_ON_WAIT_MS
#define AGX_PWR_ON_WAIT_MS 0 /* the power-up candidates live in core/agx_power.c (same macros); named here for the plan line */
#endif
#ifndef AGX_PWR_ON_ORDER
#define AGX_PWR_ON_ORDER 0
#endif
#ifndef AGX_PWR_PARENTS
#define AGX_PWR_PARENTS 0
#endif
#ifndef AGX_HANDOFF_KEEP
#define AGX_HANDOFF_KEEP 0
#endif
#ifndef AGX_STOP_RTKIT_WAKE
#define AGX_STOP_RTKIT_WAKE 0 /* Q3 candidate: the IOP_PWR_STATE 0x220 wake word before HELLO, only after a stop that quiesced the RTKit (openboot/src/rtkit.c:524-533, rtkit_pwr.h:17) */
#endif
#ifndef AGX_STOP_DEVCTL
#define AGX_STOP_DEVCTL 0
#endif
#ifndef AGX_STOP_POWER
#define AGX_STOP_POWER 0
#endif
#ifndef AGX_STOP_PARKED
#define AGX_STOP_PARKED 0
#endif
#ifndef AGX_STOP_CTX0_CLEAR
#define AGX_STOP_CTX0_CLEAR 0
#endif
#ifndef AGX_STOP_UAT_FULL
#define AGX_STOP_UAT_FULL 0
#endif
#ifndef AGX_FW_SNAPSHOT
#define AGX_FW_SNAPSHOT 0
#endif
/* the later-wake demand reset (agx_dvfs.h): 0 off, 1 short job (refuted on hardware, fp-wr1: PB+0xbd4 stays 1300), 2 host write of PB+0xbd4 (proven, fp-wr2); `agxfw dvfs 13 <mode>` changes it */
#ifndef AGX_WAKE_RESET_DEFAULT
#define AGX_WAKE_RESET_DEFAULT AGX_WAKE_RESET_WORD
#endif
/* AGX_WAKE_RESET_KERN / _FALLBACK (the short job of mode 1): core/agx_gpu_job.h (S10) */

static void wake_reset_after(struct agx_fwboot *s);

static int prepare(struct agx_fwboot *s, const struct agx_el2_io *io, const struct agx_gpu_in *in, void *pool, uint64_t pool_pa,
                   size_t pool_bytes, char *log, size_t log_cap)
{
    struct agx_restart_keep rk;
    char *olog;
    size_t olen;
    unsigned olines, odropped;
    _Bool keep_log;

    if (s == NULL || in == NULL || in->gfx_base == 0 || in->asc_base == 0)
        return -1;
    rk = s->rk; /* Task E: what a stop leaves for the next boot survives the wipe (C1, C13) */
    olog = s->os.log;
    olen = s->os.log_len;
    olines = s->os.log_lines;
    odropped = s->os.log_dropped;
    keep_log = rk.keep_log && olog != NULL && olog == log;
    memset(s, 0, sizeof *s);
    s->rk = rk;
    s->rk.keep_log = 0;
    if (agx_os_el2_init(&s->os, io, pool, pool_pa, pool_bytes, keep_log ? NULL : log, log_cap) != 0)
        return -1;
    if (keep_log) { /* `agxfw restart`: the stop's lines stay in front of the boot's */
        s->os.log = log;
        s->os.log_cap = log_cap;
        s->os.log_len = olen;
        s->os.log_lines = olines;
        s->os.log_dropped = odropped;
    }
    s->in = *in;
    s->g.dev.os = &s->os.os;
    s->g.dev.gfx_base = in->gfx_base;
    s->g.dev.gfx_len = in->gfx_len;
    s->g.dev.asc_base = in->asc_base;
    return 0;
}

static void report_fault(struct agx_fwboot *s)
{
    if (s->os.fault)
        LOG(s, "agxfw: access fault latched: %s 0x%llx (code %d); every later access was dropped\n", s->os.fault_wr ? "write" : "read",
            (unsigned long long)s->os.fault_pa, s->os.fault_rc);
    if (s->os.budget_out)
        LOG(s, "agxfw: time budget spent: the waits after it did not sleep\n");
}

/* The IOP's own crashlog buffer (offered on RTKit ep 1; a second offer after the first means the firmware crashed, as in Asahi's
 * rtkit.c). ASC PA == CPU PA for the GFX firmware segments, so the buffer is read through map_phys. On the M5 (header version 0x303,
 * hardware run gpu-real-m1d) the 'CLHE' header is {u32 fourcc, version, size, flags} + 16 zero bytes and every section starts with
 * {u32 fourcc, pad, version, size}: 'Cstr' the panic text, 'Cver' the RTKit build, 'Crg8' the register file (offsets from the section start: x0 at +0x18 + 8n, lr +0x108, sp +0x110,
 * pc +0x118, FAR +0x340, ESR +0x350; checked against the lq5-e2 crash: section at +0x0c0, pc word at +0x1d8, ESR at +0x410; agx_dvfs.h decodes it), 'Csts' the call stack, 'Cmbx' the mailbox history, 'Ccdp' the segment map. The words (bounded) and every
 * printable run are logged; the host decodes the sections. Reads only. */
#define CL_BYTES AGX_CRASH_BYTES

/* S12: the parse is core/agx_crash.c (agx_crash_parse, agx_crash_text_runs); what is printed, and its order, stays here */
struct cl_text_ctx {
    struct agx_fwboot *s;
    const char *who, *what;
};

static void cl_text_line(void *ctx, const char *line)
{
    const struct cl_text_ctx *t = ctx;

    LOG(t->s, "agxfw %scrashlog %s: %s\n", t->who, t->what, line);
}

static void cl_text(struct agx_fwboot *s, const char *who, const char *what, const uint8_t *p, size_t n)
{
    struct cl_text_ctx t = {s, who, what};

    (void)agx_crash_text_runs(p, n, cl_text_line, &t);
}

static void crashlog_of(struct agx_fwboot *s, const struct agx_rtkit_offer *o, const char *who)
{
    const uint8_t *p;
    struct agx_crash c;

    if (!o->seen)
        return;
    p = agx_os_el2_map_phys(&s->os.os, o->addr, CL_BYTES);
    if (p == NULL) {
        LOG(s, "agxfw %scrashlog: buffer 0x%llx+0x%x not readable at EL2, not dumped\n", who, (unsigned long long)o->addr, CL_BYTES);
        return;
    }
    if (!agx_crash_parse(p, CL_BYTES, &c)) {
        LOG(s, "agxfw %scrashlog: no CLHE header at 0x%llx (first words 0x%08x 0x%08x): printable runs follow\n", who,
            (unsigned long long)o->addr, (unsigned)c.first[0], (unsigned)c.first[1]);
        cl_text(s, who, "raw", p, CL_BYTES);
        return;
    }
    LOG(s, "agxfw %scrashlog: CLHE at 0x%llx version %u size 0x%x flags 0x%x\n", who, (unsigned long long)o->addr,
        (unsigned)c.version, (unsigned)c.size, (unsigned)c.flags);
    /* the bytes themselves first (bounded): the M5 header is version 0x303 and its section walk is not the public one, so the
     * raw words and every printable run are the answer the host decodes (hardware run gpu-real-m1c) */
    for (uint32_t q = 0; q < c.limit && q < AGX_CRASH_DUMP_MAX; q += 32)
        LOG(s, "agxfw %scrashlog +0x%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", who, (unsigned)q, (unsigned)agx_crash_word(p, CL_BYTES, q),
            (unsigned)agx_crash_word(p, CL_BYTES, q + 4), (unsigned)agx_crash_word(p, CL_BYTES, q + 8), (unsigned)agx_crash_word(p, CL_BYTES, q + 12),
            (unsigned)agx_crash_word(p, CL_BYTES, q + 16), (unsigned)agx_crash_word(p, CL_BYTES, q + 20), (unsigned)agx_crash_word(p, CL_BYTES, q + 24),
            (unsigned)agx_crash_word(p, CL_BYTES, q + 28));
    cl_text(s, who, "text", p, c.limit);
    /* the verdict in one line: a 'Crg8' register section with a pc means the firmware took an exception (offsets in the comment above) */
    if (c.crashed)
        LOG(s, "agxfw %scrashlog: FIRMWARE CRASHED: pc 0x%08x%08x lr 0x%08x%08x far 0x%08x%08x esr 0x%08x x0 0x%08x%08x x4 0x%08x%08x\n", who, (unsigned)(c.pc >> 32),
            (unsigned)c.pc, (unsigned)(c.lr >> 32), (unsigned)c.lr, (unsigned)(c.far_addr >> 32), (unsigned)c.far_addr, (unsigned)c.esr, (unsigned)(c.x0 >> 32),
            (unsigned)c.x0, (unsigned)(c.x4 >> 32), (unsigned)c.x4);
}

void agx_fwboot_crashlog(struct agx_fwboot *s)
{
    crashlog_of(s, &s->g.rtkit.crashlog_offer, "");
    if (s->g.bu.fw1 != NULL && s->g.fw1.stage)
        crashlog_of(s, &s->g.fw1.rtkit.crashlog_offer, "gfx1 ");
}

/* Has GFX1 crashed? Its crashlog buffer holds 'CLHE' only after a crash (the boot offer leaves the 0xef fill). Reads only, DRAM only:
 * 1 crashed (*o decoded), 0 not, -1 'CLHE' without a usable register section, -2 not knowable (role 1 not booted, no offer, unmapped). */
static int gfx1_crash(struct agx_fwboot *s, struct agx_dvfs_crash *o)
{
    return agx_gpu_gfx1_crash(&s->g, o); /* S10: core/agx_gpu_job.c */
}

/* one line for the dvfs read-outs: the abort the quantum caused on hardware (quantum-freeze-report.md) is named */
static int gfx1_crash_line(struct agx_fwboot *s)
{
    struct agx_dvfs_crash o;
    int r = gfx1_crash(s, &o);

    if (r == 1)
        LOG(s, "agxfw gfx1 CRASHED: pc %llx lr %llx sp %llx far %llx esr %08x x8 %llx x9 %llx x10 %llx%s\n", (unsigned long long)o.pc,
            (unsigned long long)o.lr, (unsigned long long)o.sp, (unsigned long long)o.far_addr, (unsigned)o.esr, (unsigned long long)o.x8,
            (unsigned long long)o.x9, (unsigned long long)o.x10,
            o.pc == AGX_DVFS_F1_PC_AFR_LIM ? " = F1:0x1a8a4 AFR-domain limiter, F1 0x1030ec[PB+0x78 - 1] with PB+0x78 = 0 (boot +0x400000 avoids it)" : "");
    else
        LOG(s, "agxfw gfx1 crash: %s\n", r == 0 ? "none (no CLHE record)" : r == -1 ? "CLHE record without a register section" : "not knowable (role 1 not booted or no buffer)");
    return r;
}


#ifndef STOP_ACK_WAIT_US
#define STOP_ACK_WAIT_US  50000u  /* per RTKit power-state ack */
#endif
#if AGX_STOP_RTKIT_WAKE
/* Q3 candidate (AGX_STOP_RTKIT_WAKE): the wake word of a restart. A firmware whose RTKit was quiesced by our stop (AP_PWR_STATE + IOP_PWR_STATE sent and acked) may sit in the quiesced
 * state and want IOP_PWR_STATE 0x220 instead of a fresh HELLO. The word is the monitor's own RTKit driver's, sent on a restart "to wake up a possibly sleeping IOP": openboot/src/rtkit.c:84
 * (RTKIT_POWER_INIT = 0x220), :527-532 (type IOP_PWR_STATE, state 0x220, endpoint 0, sent right after asc_cpu_start and before the HELLO receive), openboot/src/rtkit_pwr.h:17 and :32-35
 * (rtkit_pwr_iop_msg). The AGX bring-up comment at agx_rtkit.c:425 ("0x0220 belongs to wake-from-quiesce") is the same fact. Called by the ladder after each role's RUN and before the HELLO wait:
 * one bounded wait for one word; if that word is not an IOP_PWR_STATE ack (type 7) it is the HELLO (or anything else) and is handed back to agx_rtkit_boot untouched. */
static void wake_cb(void *ctx, agx_dev *dev, unsigned role)
{
    struct agx_fwboot *s = ctx;
    const uint64_t word = (uint64_t)AGX_RTKIT_MGMT_IOP_PWR_STATE << 52 | 0x220u;
    uint64_t m0 = 0, m1 = 0;
    agx_status st;

    if (!s->g.dev.restart_boot)
        return; /* a first boot: nothing was quiesced */
    if (!s->rk.pwr_acked[role]) {
        LOG(s, "agxfw boot: rtkit wake role %u: skipped: the stop before it did not send and get acked the power-state messages (AGX_STOP_RTKIT_PWR), a wake word to a freshly restarted core is not wanted (Q3 candidate)\n", role);
        return;
    }
    s->rk.wake_sent[role] = 0;
    s->rk.wake_ack_seen[role] = 0;
    st = agx_mbox_send(dev, word, AGX_RTKIT_EP_MGMT, STOP_ACK_WAIT_US);
    if (st != AGX_OK) {
        LOG(s, "agxfw boot: rtkit wake role %u: not sent (status %d) (Q3 candidate)\n", role, (int)st);
        return;
    }
    s->rk.wake_sent[role] = 1;
    s->rk.wake_word[role] = word;
    st = agx_mbox_recv(dev, &m0, &m1, STOP_ACK_WAIT_US);
    if (st == AGX_OK && (m1 & AGX_RTKIT_EP_MASK) == AGX_RTKIT_EP_MGMT && agx_rtkit_msg_type(m0) == AGX_RTKIT_MGMT_POWER_ACK) {
        s->rk.wake_ack_seen[role] = 1;
        s->rk.wake_ack[role] = m0;
        LOG(s, "agxfw boot: rtkit wake role %u: sent 0x%llx, ack 0x%llx (Q3 candidate)\n", role, (unsigned long long)word, (unsigned long long)m0);
        return;
    }
    if (st == AGX_OK && dev->rtkit != NULL) { /* not the ack: the HELLO the firmware sent anyway, kept for agx_rtkit_boot */
        dev->rtkit->stash_valid = 1;
        dev->rtkit->stash_m0 = m0;
        dev->rtkit->stash_m1 = m1;
        s->rk.wake_ack[role] = m0;
        LOG(s, "agxfw boot: rtkit wake role %u: sent 0x%llx, ack none within %u ms (the word 0x%llx came first and is kept for the HELLO wait) (Q3 candidate)\n", role,
            (unsigned long long)word, STOP_ACK_WAIT_US / 1000u, (unsigned long long)m0);
        return;
    }
    LOG(s, "agxfw boot: rtkit wake role %u: sent 0x%llx, ack none within %u ms (Q3 candidate)\n", role, (unsigned long long)word, STOP_ACK_WAIT_US / 1000u);
}
#endif

/* Task E: the start of a boot. The first boot of a session takes the firmware image snapshot (AGX_FW_SNAPSHOT; C10, Q2) before anything can RUN them; a boot that follows a
 * successful stop restores it, marks the core's restart switches (agx.h restart_boot: C6 accept our own ctx record, Q6 no full UAT programming) and says what it is. The ASCs
 * are halted at this point (the stop verified it), the RVBAR "loaded" bit is read by agx_asc_start (C9). */
static void boot_restart_begin(struct agx_fwboot *s)
{
    const _Bool restart = s->rk.stopped_ok;

    s->rk.boots++;
#if AGX_FW_SNAPSHOT
    {
        unsigned want = 0, have = 0;

        for (unsigned i = 0; i < 2; i++) {
            uint64_t pa = s->in.fw_snap_pa[i], n = s->in.fw_snap_bytes[i];
            void *buf = s->in.fw_snap_buf[i], *view;

            if (n == 0)
                continue;
            want++;
            view = pa != 0 && buf != NULL ? agx_os_el2_map_phys(&s->os.os, pa, n) : NULL;
            if (view == NULL) {
                LOG(s, "agxfw boot: firmware image %u snapshot 0x%llx+0x%llx: no buffer or not readable at EL2, no snapshot (C10, Q2)\n", i, (unsigned long long)pa, (unsigned long long)n);
                continue;
            }
            if (!s->rk.snap_done[i]) {
                memcpy(buf, view, n);
                s->rk.snap_done[i] = 1;
                LOG(s, "agxfw boot: firmware image %u snapshot taken: 0x%llx+0x%llx before the first ASC RUN (C10, Q2)\n", i, (unsigned long long)pa, (unsigned long long)n);
            } else if (restart) {
                memcpy(view, buf, n);
                agx_dcache_clean(&s->os.os, view, n);
                LOG(s, "agxfw boot: firmware image %u restored from the snapshot: 0x%llx+0x%llx (C10, Q2)\n", i, (unsigned long long)pa, (unsigned long long)n);
            }
            have += s->rk.snap_done[i];
        }
        s->rk.snap_taken = want != 0 && have == want;
    }
#endif
    if (!restart)
        return;
    s->rk.stopped_ok = 0;
    s->g.dev.restart_boot = 1;
    s->g.dev.restart_uat_full_ok = AGX_STOP_UAT_FULL;
    if (s->rk.pulsed) { /* the pulse reset the GPU block: what it left in the window is in the log before the ladder reads it */
        LOG(s, "agxfw boot: restart after stop #%u (soft + GFX reset pulse): the extended block before the ladder follows (UAT enable 0xd08000 = 0 would make the attach path refuse: A10, Q6, AGX_STOP_UAT_FULL)\n", s->rk.cycles);
        (void)agx_fwboot_stat_ext(s);
    }
    LOG(s, "agxfw boot: restart after stop #%u (%s): the ladder runs again, ctx-0 record rule C6, handoff pair C8, fresh RTKit state C11\n", s->rk.cycles,
        s->rk.stopped_full ? "full, GPU domains were powered off" : "soft, GPU domains stayed on");
    if (!s->rk.snap_taken)
        LOG(s, "agxfw boot: WARNING: no firmware image snapshot (AGX_FW_SNAPSHOT=%d, extents 0x%llx / 0x%llx): the firmware restarts on a used image (C10, Q2)\n", AGX_FW_SNAPSHOT,
            (unsigned long long)s->in.fw_snap_bytes[0], (unsigned long long)s->in.fw_snap_bytes[1]);
}

int agx_fwboot_boot(struct agx_fwboot *s, const struct agx_el2_io *io, const struct agx_gpu_in *in, void *pool, uint64_t pool_pa,
                    size_t pool_bytes, char *log, size_t log_cap)
{
    struct agx_bringup *b;

    if (s != NULL && s->attempted)
        return -1; /* one attempt per boot: the firmware may be live (Ruling D-11), nothing is rebuilt under it */
    if (pool_bytes < AGX_FWBOOT_POOL_MIN || prepare(s, io, in, pool, pool_pa, pool_bytes, log, log_cap) != 0)
        return -1;
    b = &s->g.bu;
    boot_restart_begin(s);
    /* S5: the device wiring and the input mapping are agx_gpu_setup (core/agx_gpu.c) */
    if (agx_gpu_setup(&s->g, &s->os.os, in, pool_pa + pool_bytes) != 0)
        return -1;
#if AGX_STOP_RTKIT_WAKE
    b->pre_hello = wake_cb;
    b->pre_hello_ctx = s;
#endif

    LOG(s, "agxfw: boot: gpu 0x%llx asc 0x%llx handoff 0x%llx+0x%llx shl2 0x%llx+0x%llx pool 0x%llx+0x%llx\n",
        (unsigned long long)in->gfx_base, (unsigned long long)in->asc_base, (unsigned long long)in->handoff_pa,
        (unsigned long long)in->handoff_size, (unsigned long long)in->shl2_pa, (unsigned long long)in->shl2_size,
        (unsigned long long)pool_pa, (unsigned long long)pool_bytes);
    LOG(s, "agxfw: bring-up inputs (expected values, not captured facts): shl2_write_ok %u, rtkit_buf_flags 0x%x, regwin_fwva 0x%llx\n",
        (unsigned)in->shl2_write_ok, (unsigned)in->rtkit_buf_flags, (unsigned long long)in->regwin_fwva);
    LOG(s, "agxfw: init magic 0x%llx%s\n", (unsigned long long)(in->init_magic ? in->init_magic : AGX_INIT_MAGIC),
        in->init_magic ? " (supplied for the resident image)" : " (the core's default)");
    LOG(s, "agxfw: roles: %s\n", in->fw1_boot ? "0 and 1 (gfx1-asc too, macOS init words)" :
                                  in->fw1_absent ? "0 only, fw1_absent words" : "0 only, macOS init words");
    s->attempted = 1;
    agx_os_el2_budget(&s->os, in->budget_us);
    s->st = agx_gpu_bringup(&s->g);
    report_fault(s);
    agx_os_el2_budget(&s->os, 0);
    if (s->g.ready) {
        agx_gpu_after_ready(&s->g, AGX_WAKE_RESET_DEFAULT);
        if (s->g.ksm_on)
            LOG(s, "agxfw: ksm q0 fw 0x%llx gpu 0x%llx cq0 gpu 0x%llx stamp 0x%llx rec 0x%llx\n",
                (unsigned long long)s->g.ksm.b[AGX_KSM_B_QUEUE].fwva, (unsigned long long)s->g.ksm.b[AGX_KSM_B_QUEUE].gpu,
                (unsigned long long)s->g.ksm.b[0].gpu, (unsigned long long)s->g.ksm.b[AGX_KSM_B_STAMP].fwva,
                (unsigned long long)s->g.ksm.b[AGX_KSM_B_REC].fwva);
        LOG(s, "agxfw: READY: reached %d, rings %s, pool high-water 0x%llx of 0x%llx\n", (int)b->reached, s->g.rings ? "bound" : "not bound",
            (unsigned long long)s->os.pool_high, (unsigned long long)pool_bytes);
        if (b->fw1 != NULL)
            LOG(s, "agxfw: gfx1 READY: rvbar 0x%llx, init block 0x%llx\n", (unsigned long long)s->g.fw1.rvbar,
                (unsigned long long)agx_fwinit_block1_gpu_va(&s->g.fw));
        return 0;
    }
    if (b->stop != NULL && (strcmp(b->stop, "agx_power_on") == 0 || strcmp(b->stop, "agx_rtkit_boot") == 0 || strcmp(b->stop, "gfx1 agx_rtkit_boot") == 0))
        (void)agx_fwboot_stat_ext(s); /* the failed restart: the extended ASC / PMGR block once, so that no extra command is needed */
    if (b->stop != NULL && strcmp(b->stop, "agx_power_on") == 0) /* the GFX power-up did not reach its level: all eight power words, read only (rs2-0.4-1) */
        agx_power_dump_words(&s->g.dev, "boot stopped at agx_power_on", "all domains");
    LOG(s, "agxfw: STOP at %s: status %d, reached %d, fw_live %u, asc_started %u, pool high-water 0x%llx\n", b->stop ? b->stop : "?",
        (int)s->st, (int)b->reached, (unsigned)s->g.uat.fw_live, (unsigned)s->g.dev.asc_started, (unsigned long long)s->os.pool_high);
    if (b->fw1 != NULL && s->g.fw1.stage)
        LOG(s, "agxfw: gfx1 stage: rvbar 0x%llx asc_started %u rtkit state %d ready word %u\n", (unsigned long long)s->g.fw1.rvbar,
            (unsigned)s->g.fw1.dev.asc_started, (int)s->g.fw1.rtkit.state, (unsigned)s->g.fw1.rtkit.ready_seen);
    agx_fwboot_crashlog(s); /* a firmware that stopped answering usually said why */
    return 1;
}

int agx_fwboot_poll(struct agx_fwboot *s, uint32_t ms)
{
    uint32_t polls = 0, events = 0, drained = 0;
    agx_status last = AGX_OK;

    if (s == NULL || !s->g.ready)
        return -1;
    for (uint32_t i = 0; i < ms && !s->os.fault && !s->g.dev.sapt_fatal; i++) {
        uint32_t ev = 0;
        agx_status st = agx_gpu_poll_rtkit(&s->g, &ev);

        if (st != last) {
            LOG(s, "agxfw: poll %u: rtkit poll status %d\n", (unsigned)i, (int)st);
            last = st;
        }
        events += ev;
        if (s->g.rings)
            drained += agx_gpu_drain_both(&s->g);
        polls++;
        agx_udelay(&s->os.os, 1000);
    }
    s->polls += polls;
    s->events += events;
    s->drained += drained;
    LOG(s, "agxfw: poll: %u ms, %u gfx event word(s), %u ring entr%s; totals %u/%u/%u; faults %u chan errors %u other %u%s\n",
        (unsigned)polls, (unsigned)events, (unsigned)drained, drained == 1 ? "y" : "ies", (unsigned)s->polls, (unsigned)s->events,
        (unsigned)s->drained, (unsigned)s->g.fwr.faults, (unsigned)s->g.fwr.chan_errors, (unsigned)s->g.fwr.other,
        s->g.dev.sapt_fatal ? "; SAPT fault latched" : "");
    report_fault(s);
    return 0;
}

static void log_rings(struct agx_fwboot *s, const char *when)
{
    const struct agx_chan_ring *r = &s->g.chans.ring[AGX_CHAN_RING_DEVCTL(0)];

    if (r->hdr)
        LOG(s, "agxfw rings %s: devctl read %u cfi %u write %u\n", when, (unsigned)r->hdr->read, (unsigned)r->hdr->cfi,
            (unsigned)r->hdr->write);
    for (unsigned i = 0; s->g.rings && i < AGX_FWR_COUNT; i++)
        LOG(s, "agxfw rings %s: fw ring %u consumed %u proto_err %u stopped %u\n", when, i, (unsigned)s->g.fwr.ring[i].consumed,
            (unsigned)s->g.fwr.ring[i].proto_err, (unsigned)s->g.fwr.ring[i].stopped);
}

int agx_fwboot_devctl(struct agx_fwboot *s, uint32_t opcode, uint32_t ms)
{
    uint64_t fence = 0;
    uint32_t drained = 0, events = 0, i;
    agx_status st, pst = AGX_EAGAIN;

    if (s == NULL || !s->g.ready)
        return -1;
    log_rings(s, "before");
    st = agx_submit_devctl(&s->g.dev, &s->g.sub, opcode, NULL, &fence);
    if (st != AGX_OK) {
        LOG(s, "agxfw devctl: opcode 0x%x not submitted: status %d\n", (unsigned)opcode, (int)st);
        report_fault(s);
        return 1;
    }
    LOG(s, "agxfw devctl: opcode 0x%x submitted, fence %llu\n", (unsigned)opcode, (unsigned long long)fence);
    for (i = 0; i < ms && !s->os.fault && !s->g.dev.sapt_fatal; i++) {
        uint32_t ev = 0;

        (void)agx_gpu_poll_rtkit(&s->g, &ev);
        events += ev;
        if (s->g.rings)
            drained += agx_gpu_drain_both(&s->g);
        pst = agx_submit_poll(&s->g.dev, &s->g.sub);
        if (pst != AGX_EAGAIN && !s->g.sub.pending)
            break;
        agx_udelay(&s->os.os, 1000);
    }
    if (s->g.rings) /* what the firmware posted with or after the completion */
        drained += agx_gpu_drain_both(&s->g);
    log_rings(s, "after");
    LOG(s, "agxfw devctl: %s after %u ms: poll status %d, fence completed %llu of %llu, %u gfx event word(s), %u ring entr%s%s\n",
        !s->g.sub.pending && s->g.sub.fence_completed >= fence ? "COMPLETED" : "NOT completed", (unsigned)i, (int)pst,
        (unsigned long long)s->g.sub.fence_completed, (unsigned long long)fence, (unsigned)events, (unsigned)drained,
        drained == 1 ? "y" : "ies", s->g.dev.sapt_fatal ? "; SAPT fault latched" : "");
    s->events += events;
    s->drained += drained;
    report_fault(s);
    if (s->g.sub.pending || s->g.sub.fence_completed < fence) {
        agx_fwboot_crashlog(s);
        return 1;
    }
    return 0;
}

int agx_fwboot_stat_only(struct agx_fwboot *s, const struct agx_el2_io *io, const struct agx_gpu_in *in, void *pool,
                         uint64_t pool_pa, size_t pool_bytes, char *log, size_t log_cap)
{
    if (s != NULL && s->attempted)
        return 0; /* the booted state is the one to look at */
    return prepare(s, io, in, pool, pool_pa, pool_bytes, log, log_cap);
}

static void stat_reg(struct agx_fwboot *s, const char *name, uint64_t pa, unsigned width)
{
    uint64_t v = width == 64 ? agx_rd64(&s->os.os, pa) : agx_rd32(&s->os.os, pa);

    if (s->os.fault)
        return;
    if (width == 64)
        LOG(s, "agxfw stat %s 0x%llx = 0x%016llx\n", name, (unsigned long long)pa, (unsigned long long)v);
    else
        LOG(s, "agxfw stat %s 0x%llx = 0x%08x\n", name, (unsigned long long)pa, (unsigned)v);
}

/* The UAT fault pair, decoded as the kext's getMMUFaultInfo does (kext): bit 0 valid, bits 3:1 reason, bits 16:9 requestor
 * (kG17BifRequestorInfo index; 0xdb = gKSM_DSFR, 0xda = gKSM_DSFW), bits 22:17 context, VA = (address word & 0x3ffffffffff) << 6. */
static void stat_uat_fault(struct agx_fwboot *s)
{
    static const char *const reason[] = {"Page Invalid", "AF fault", "Write Only", "Read Only", "No Access", "<invalid>"};
    uint64_t f = agx_rd64(&s->os.os, s->g.dev.gfx_base + 0xd8c0), a = agx_rd64(&s->os.os, s->g.dev.gfx_base + 0xd8c8);
    unsigned r = (unsigned)(f >> 1) & 7;

    if (s->os.fault)
        return;
    LOG(s, "agxfw stat fault 0x%llx = 0x%016llx\n", (unsigned long long)(s->g.dev.gfx_base + 0xd8c0), (unsigned long long)f);
    LOG(s, "agxfw stat fault_addr 0x%llx = 0x%016llx\n", (unsigned long long)(s->g.dev.gfx_base + 0xd8c8), (unsigned long long)a);
    if (f & 1)
        LOG(s, "agxfw stat fault: %s, requestor 0x%x, ctx %u, va 0x%llx\n", reason[r > 4 ? 5 : r], (unsigned)(f >> 9) & 0xff,
            (unsigned)(f >> 17) & 0x3f, (unsigned long long)((a & 0x3ffffffffffULL) << 6));
}

static const uint64_t *stat_map(struct agx_fwboot *s, const char *name, uint64_t pa, size_t bytes)
{
    const uint64_t *p = pa ? agx_os_el2_map_phys(&s->os.os, pa, bytes) : NULL;

    if (p == NULL)
        LOG(s, "agxfw stat %s 0x%llx: not readable at EL2, skipped\n", name, (unsigned long long)pa);
    return p;
}

int agx_fwboot_stat(struct agx_fwboot *s)
{
    uint64_t g, a;
    uint32_t ps;
    const uint64_t *p;

    if (s == NULL || s->os.io == NULL)
        return -1;
    g = s->g.dev.gfx_base;
    a = s->g.dev.asc_base;
    report_fault(s);
    if (s->os.fault)
        return 0; /* the latch drops every access; the fault line above is the state */
    ps = agx_rd32(&s->os.os, g + AGX_PMGR_PS_OFF_GFX);
    LOG(s, "agxfw stat ps_gfx 0x%llx = 0x%08x\n", (unsigned long long)(g + AGX_PMGR_PS_OFF_GFX), (unsigned)ps);
    stat_reg(s, "ps_afr", g + AGX_PMGR_PS_OFF_AFR, 32);
    stat_reg(s, "ps_gpx", g + AGX_PMGR_PS_OFF_GPX, 32);
    if (s->os.fault || (ps & 0xf0) != 0xf0) {
        LOG(s, "agxfw stat: GFX domain not on, no GPU-window read\n");
        report_fault(s);
        return 0;
    }
    stat_reg(s, "asc_cpu_control", a + AGX_ASC_CPU_CONTROL, 32);
    stat_reg(s, "asc_cpu_status", a + AGX_ASC_CPU_STATUS, 32);
    stat_reg(s, "asc_idle", a + AGX_ASC_IDLE_STATUS, 32);
    stat_reg(s, "asc_inbox_ctrl", a + AGX_ASC_INBOX0_CTRL, 32);
    stat_reg(s, "asc_outbox_ctrl", a + AGX_ASC_OUTBOX0_CTRL, 32);
    stat_reg(s, "rvbar", g + AGX_OFF_ASC_GFX_RVBAR, 64);
    stat_reg(s, "gfx1_cpu_control", g + AGX_OFF_ASC_GFX1 + AGX_ASC_CPU_CONTROL, 32);
    stat_reg(s, "gfx1_cpu_status", g + AGX_OFF_ASC_GFX1 + AGX_ASC_CPU_STATUS, 32);
    stat_reg(s, "gfx1_idle", g + AGX_OFF_ASC_GFX1 + AGX_ASC_IDLE_STATUS, 32);
    stat_reg(s, "gfx1_inbox_ctrl", g + AGX_OFF_ASC_GFX1 + AGX_ASC_INBOX0_CTRL, 32);
    stat_reg(s, "gfx1_outbox_ctrl", g + AGX_OFF_ASC_GFX1 + AGX_ASC_OUTBOX0_CTRL, 32);
    stat_reg(s, "gfx1_rvbar", g + AGX_OFF_ASC_GFX1_REG1, 64);
    stat_reg(s, "perf_state", g + 0xd4c004, 32); /* GFX1's perf-state word (F1:0x487f4), 0 = GPU off */
    stat_reg(s, "perf_doms", g + 0xd4c034, 32);  /* its domain mask (F1:0x487dc) */
    stat_reg(s, "afr", g + 0xd06160, 32);        /* AGX_CR_FNDR_AFR_GLB_PERF_STATE_CONTROL (F1:0x28510) */
    /* core power read-back: GCPMS on = 0xefffc / 0 (F1:0xf950:172-180), 0xbc08 bit 0 and the role-1 flags +0x18 = 1 after the
     * domain poll (:113), hw+0x38 = 1, hw+0x78 = the AFR state actually set. G+0xd4c034 reading 0 after power-on is the acknowledged latch, not "off". */
    stat_reg(s, "gcpms_d10000", g + 0xd10000, 32);
    stat_reg(s, "gcpms_d10010", g + 0xd10010, 32);
    stat_reg(s, "bc08", g + 0xbc08, 32);
    if (s->g.fw.res[AGX_FWRES_T1].va != NULL && s->g.fw.res[AGX_FWRES_T2].va != NULL) {
        const volatile uint32_t *hw = (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW]);
        const volatile uint32_t *fl = (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T2].va + s->g.fw.t2_off[AGX_FWINIT_T2_FLAGS_ROLE1]);

        LOG(s, "agxfw stat role1 flags+0x18 = 0x%08x, hw+0x38 = 0x%08x, hw+0x78 = 0x%08x, hw+0xa8 = 0x%08x\n", (unsigned)fl[0x18 / 4], (unsigned)hw[0x38 / 4],
            (unsigned)hw[0x78 / 4], (unsigned)hw[0xa8 / 4]);
    }
    stat_reg(s, "uat_enable", g + 0xd08000, 32);
    stat_reg(s, "uat_ttba", g + 0xd0802c, 32);
    stat_reg(s, "uat_perm_a", g + AGX_MMU_UAT_CFG_A, 32); /* iBoot: 0x3680d8; read as 2 bits per leaf permission index (agx_uat.h, GPU_RW) */
    stat_reg(s, "uat_perm_b", g + AGX_MMU_UAT_CFG_B, 32);
    stat_uat_fault(s);
    if (!s->os.fault) {
        uint64_t ttbat = ((uint64_t)(agx_rd32(&s->os.os, g + 0xd0802c) & 0x0fffffffu)) << 14;

        if ((p = stat_map(s, "ttbat", ttbat, 16)) != NULL)
            LOG(s, "agxfw stat ttbat 0x%llx ctx0 = 0x%016llx 0x%016llx\n", (unsigned long long)ttbat, (unsigned long long)p[0],
                (unsigned long long)p[1]);
    }
    if ((p = stat_map(s, "shl2", s->in.shl2_pa, AGX_UAT_PAGE)) != NULL) {
        unsigned n = 0;

        for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++) {
            if (p[i] == 0)
                continue;
            if (n++ < 16)
                LOG(s, "agxfw stat shl2[0x%x] = 0x%016llx\n", i, (unsigned long long)p[i]);
        }
        LOG(s, "agxfw stat shl2: %u non-zero entr%s\n", n, n == 1 ? "y" : "ies");
    }
    if (s->in.fwroot_pa != 0 && (p = stat_map(s, "fwroot", s->in.fwroot_pa, 24)) != NULL)
        LOG(s, "agxfw stat fwroot 0x%llx = 0x%016llx 0x%016llx 0x%016llx\n", (unsigned long long)s->in.fwroot_pa,
            (unsigned long long)p[0], (unsigned long long)p[1], (unsigned long long)p[2]);
    if ((p = stat_map(s, "handoff", s->in.handoff_pa, 32)) != NULL)
        LOG(s, "agxfw stat handoff 0x%llx = 0x%016llx 0x%016llx 0x%016llx 0x%016llx\n", (unsigned long long)s->in.handoff_pa,
            (unsigned long long)p[0], (unsigned long long)p[1], (unsigned long long)p[2], (unsigned long long)p[3]);
    LOG(s, "agxfw stat: attempted %u ready %u reached %d stop %s status %d sapt_fatal %u\n", (unsigned)s->attempted, (unsigned)s->g.ready,
        (int)s->g.bu.reached, s->g.bu.stop ? s->g.bu.stop : "-", (int)s->st, (unsigned)s->g.dev.sapt_fatal);
    if (s->g.bu.fw1 != NULL)
        LOG(s, "agxfw stat gfx1: stage %u asc_started %u ready word %u acked %u\n", (unsigned)s->g.fw1.stage, (unsigned)s->g.fw1.dev.asc_started,
            (unsigned)s->g.fw1.rtkit.ready_seen, (unsigned)s->g.fw1.rtkit.gfx_ready);
    stat_reg(s, "gpc_pstate", g + 0xe01000, 32); /* gate 9: GPC perf state = bits 3:0, as the kext reads it; last on purpose (a Fender-gated read may fault and latch) */
    report_fault(s);
    return 0;
}


/* ---- Task E READOUT: the extended read-only block ---- */
static void bits_list(char *dst, size_t cap, uint32_t v)
{
    size_t n = 0;

    for (int b = 31; b >= 0 && n + 4 < cap; b--)
        if (v >> b & 1) {
            if (n)
                dst[n++] = ',';
            if (b >= 10)
                dst[n++] = (char)('0' + b / 10);
            dst[n++] = (char)('0' + b % 10);
        }
    if (!n)
        dst[n++] = '-';
    dst[n] = 0;
}

struct ext_row {
    const char *name;
    uint64_t pa;
};

/* one guarded 32-bit read; 0 = value in *v, 1 = faulted (the latch drops everything after) */
static int ext_rd(struct agx_fwboot *s, const char *name, uint64_t pa, uint32_t *v)
{
    *v = agx_rd32(&s->os.os, pa);
    if (s->os.fault) {
        LOG(s, "agxfw stat ext %s 0x%llx fault\n", name, (unsigned long long)pa);
        return 1;
    }
    return 0;
}

static void ext_ps(struct agx_fwboot *s, const char *name, uint64_t pa, uint32_t v)
{
    char b[48];

    bits_list(b, sizeof b, v);
    /* the layout the task notes section 1 confirms (m1n1 pmgr.c:11-20): 31 RESET, 28 AUTO_ENABLE, 27:24 PS_AUTO, 19:16 min, 11 status (m1n1 PARENT_OFF / macOS ack pending: unsettled),
     * 10 DEV_DISABLE, 9 WAS_CLKGATED, 8 WAS_PWRGATED, 7:4 actual, 3:0 target */
    LOG(s, "agxfw stat ext %s 0x%llx = 0x%08x: target 0x%x actual 0x%x b11(status) %u b10(DEV_DISABLE) %u b9(WAS_CLKGATED) %u b8(WAS_PWRGATED) %u min 0x%x auto 0x%x b28(AUTO_ENABLE) %u b31(RESET) %u; bits set %s\n", name,
        (unsigned long long)pa, (unsigned)v, (unsigned)(v & 0xf), (unsigned)(v >> 4 & 0xf), (unsigned)(v >> 11 & 1), (unsigned)(v >> 10 & 1), (unsigned)(v >> 9 & 1), (unsigned)(v >> 8 & 1),
        (unsigned)(v >> 16 & 0xf), (unsigned)(v >> 24 & 0xf), (unsigned)(v >> 28 & 1), (unsigned)(v >> 31 & 1), b);
}

static int ext_asc(struct agx_fwboot *s, const char *who, uint64_t a, uint64_t rvbar_pa)
{
    uint32_t cc, st, id, ib, ob;
    uint64_t rv;
    char b[48];

    if (ext_rd(s, "cpu_control", a + AGX_ASC_CPU_CONTROL, &cc) || ext_rd(s, "cpu_status", a + AGX_ASC_CPU_STATUS, &st) || ext_rd(s, "idle_status", a + AGX_ASC_IDLE_STATUS, &id) ||
        ext_rd(s, "inbox0_ctrl", a + AGX_ASC_INBOX0_CTRL, &ib) || ext_rd(s, "outbox0_ctrl", a + AGX_ASC_OUTBOX0_CTRL, &ob))
        return 1;
    rv = agx_rd64(&s->os.os, rvbar_pa);
    if (s->os.fault) {
        LOG(s, "agxfw stat ext %s rvbar 0x%llx fault\n", who, (unsigned long long)rvbar_pa);
        return 1;
    }
    LOG(s, "agxfw stat ext %s cpu_control 0x%x: RUN(4) %u bit5(unresolved) %u\n", who, (unsigned)cc, (unsigned)(cc >> 4 & 1), (unsigned)(cc >> 5 & 1));
    bits_list(b, sizeof b, st);
    LOG(s, "agxfw stat ext %s cpu_status 0x%x: no bit is named in our tree (agx_regs.h: boot-ROM codes 0x6a/0x6c/0x6d UNRESOLVED); bits set %s\n", who, (unsigned)st, b);
    bits_list(b, sizeof b, id);
    LOG(s, "agxfw stat ext %s idle_status 0x%x: bits 1:0 = %u (nonzero = idle, INFERRED); bits set %s\n", who, (unsigned)id, (unsigned)(id & 3), b);
    LOG(s, "agxfw stat ext %s inbox0_ctrl 0x%x: FULL(16) %u EMPTY(17) %u; low 16 bits 0x%x (bit 0 meaning INFERRED)\n", who, (unsigned)ib, (unsigned)(ib >> 16 & 1), (unsigned)(ib >> 17 & 1), (unsigned)(ib & 0xffff));
    LOG(s, "agxfw stat ext %s outbox0_ctrl 0x%x: ENABLE(0) %u OVERFLOW(18) %u EMPTY(17) %u pending(23:20) %u\n", who, (unsigned)ob, (unsigned)(ob & 1), (unsigned)(ob >> 18 & 1), (unsigned)(ob >> 17 & 1),
        (unsigned)(ob >> 20 & 15));
    LOG(s, "agxfw stat ext %s rvbar 0x%016llx: loaded(0) %u address bits 0x%llx\n", who, (unsigned long long)rv, (unsigned)(rv & 1), (unsigned long long)(rv & ~1ull));
    return 0;
}

static int ext_main(struct agx_fwboot *s)
{
    /* the eight words of the `agxpwr` probe (openboot/src/dbg/dbg_agxpwr.c agxpwr_words[]), readable with GFX off (hardware run rs3-p3-c) */
    const uint64_t g = s != NULL ? s->g.dev.gfx_base : 0;
    /* GPU-window words named in agx_regs.h, the ones the `agxpwr` probe table reads first, then the ones no run has read yet */
    static const struct { const char *name; uint32_t off; } win[] = {
        {"uat_enable", AGX_MMU_UAT_MMU_ENABLE}, {"uat_ttba", AGX_MMU_UAT_TTBA_ROOT}, {"chip_info_0", AGX_GFX_CHIP_INFO_0}, {"chip_info_1", AGX_GFX_CHIP_INFO_1}, {"chip_info_2", AGX_GFX_CHIP_INFO_2}, {"chip_info_3", AGX_GFX_CHIP_INFO_3},
        {"chip_info_4", AGX_GFX_CHIP_INFO_4}, {"chip_info_5", AGX_GFX_CHIP_INFO_5}, {"uat_cfg_j", AGX_MMU_UAT_CFG_J}, {"uat_cfg_i", AGX_MMU_UAT_CFG_I},
        /* not read by any run yet: */
        {"uat_cfg_c", AGX_MMU_UAT_CFG_C}, {"uat_cfg_d", AGX_MMU_UAT_CFG_D}, {"uat_cfg_e", AGX_MMU_UAT_CFG_E}, {"uat_cfg_f", AGX_MMU_UAT_CFG_F}, {"uat_cfg_g", AGX_MMU_UAT_CFG_G},
        {"uat_cfg_h", AGX_MMU_UAT_CFG_H}, {"fender_dyn_gate", AGX_GFX_FENDER_DYN_GATE}, {"sapt_err_status_0", AGX_MMU_SAPT_ERR_STATUS_0}, {"sapt_field_1", AGX_MMU_SAPT_FIELD_1},
        {"sapt_field_2", AGX_MMU_SAPT_FIELD_2}, {"sapt_field_3", AGX_MMU_SAPT_FIELD_3}, {"chip_cfg_0", AGX_GFX_CHIP_CFG_BLOCK}, {"chip_cfg_4", AGX_GFX_CHIP_CFG_BLOCK + 4},
        {"chip_cfg_8", AGX_GFX_CHIP_CFG_BLOCK + 8}, {"chip_cfg_c", AGX_GFX_CHIP_CFG_BLOCK + 12},
    };
    struct ext_row pw[8];
    uint32_t v, ps = 0;

    if (s == NULL || s->os.io == NULL)
        return -1;
    if (s->os.fault) {
        LOG(s, "agxfw stat ext: the access latch is set (0x%llx), nothing read\n", (unsigned long long)s->os.fault_pa);
        return 0;
    }
    pw[0] = (struct ext_row){"ps_gfx", g + AGX_PMGR_PS_OFF_GFX};
    pw[1] = (struct ext_row){"ps_gpx", g + AGX_PMGR_PS_OFF_GPX};
    pw[2] = (struct ext_row){"ps_afr", g + AGX_PMGR_PS_OFF_AFR};
    pw[3] = (struct ext_row){"ps_cs", g + 0xe80108u};
    pw[4] = (struct ext_row){"die_700000", 0x2380700000ull};
    pw[5] = (struct ext_row){"die_708000", 0x2380708000ull};
    pw[6] = (struct ext_row){"die_710000", 0x2380710000ull};
    pw[7] = (struct ext_row){"die_f04000", 0x2300f04000ull};
    LOG(s, "agxfw stat ext: group A, PMGR island words (readable with GFX off)\n");
    for (unsigned i = 0; i < 8; i++) {
        if (ext_rd(s, pw[i].name, pw[i].pa, &v))
            return 0;
        if (i == 0)
            ps = v;
        if (i < 4)
            ext_ps(s, pw[i].name, pw[i].pa, v);
        else
            LOG(s, "agxfw stat ext %s 0x%llx = 0x%08x\n", pw[i].name, (unsigned long long)pw[i].pa, (unsigned)v);
    }
    if ((ps & AGX_PMGR_PS_ACTUAL_MASK) != AGX_PMGR_PS_ACTUAL_MASK) {
        LOG(s, "agxfw stat ext: GFX domain not on (ps_gfx 0x%08x), group B (ASC windows) and group C (GPU window) skipped (C16)\n", (unsigned)ps);
        return 0;
    }
    LOG(s, "agxfw stat ext: group B, ASC windows (GFX on only)\n");
    if (ext_asc(s, "gfx-asc", s->g.dev.asc_base, g + AGX_OFF_ASC_GFX_RVBAR) || ext_asc(s, "gfx1-asc", g + AGX_OFF_ASC_GFX1, g + AGX_OFF_ASC_GFX1_REG1))
        return 0;
    LOG(s, "agxfw stat ext: group C, GPU-window words named in agx_regs.h (GFX on only, the unproven ones last)\n");
    for (unsigned i = 0; i < sizeof win / sizeof win[0]; i++) {
        if (ext_rd(s, win[i].name, g + win[i].off, &v))
            return 0;
        LOG(s, "agxfw stat ext %s 0x%llx = 0x%08x\n", win[i].name, (unsigned long long)(g + win[i].off), (unsigned)v);
    }
    return 0;
}

/* the PMGR devices of the task notes section 3 that are GFX-named but not ADT parents of GFX (group 4 = ADT reg #46 at 0x2380600000, group 5 = reg #49 at 0x2388300000), PS words in the PMGR island,
 * readable with GFX off per that file but NEVER read by any run: group A2, printed last so that a faulting read cannot hide the proven groups; guarded, a fault ends the group */
static int ext_a2(struct agx_fwboot *s)
{
    static const struct { const char *name; uint64_t pa; } w[] = {
        {"PMS_GFX", 0x2380600100ull}, {"AIC_GFX", 0x2380600108ull}, {"PMS_GFX_C1PPT", 0x2380600110ull}, {"SOC_DPE_GFX", 0x2380600118ull}, {"B2B_CTRL_GFX", 0x2380600128ull},
        {"FAB1_AFIGW", 0x2380600190ull}, {"FPPT_GFX", 0x2380600198ull}, {"FAB1_PIOGW", 0x23806001a0ull}, {"FAB2_SOC", 0x23806001b8ull}, {"SBR_GFX", 0x23806001e8ull},
        {"DEBUG_GFX_GATED", 0x2388300058ull}, {"NUB_GFX_AON", 0x2388300060ull}, {"NUB_GFX_GPIO", 0x2388300068ull}, {"NUB_GFX_FABRIC", 0x2388300078ull},
        {"DEBUG_GFX_SWITCH", 0x2388300080ull}, {"NUB_GFX_SRAM", 0x2388304000ull},
    };
    uint32_t v;

    if (s->os.fault)
        return 1;
    LOG(s, "agxfw stat ext: group A2, GFX-named PMGR devices that are not parents of GFX (POWER-PARENTS.md section 3; never read before)\n");
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) {
        if (ext_rd(s, w[i].name, w[i].pa, &v))
            return 1;
        ext_ps(s, w[i].name, w[i].pa, v);
    }
    return 0;
}

int agx_fwboot_stat_ext(struct agx_fwboot *s)
{
    int rc = ext_main(s);

    if (rc == 0 && s != NULL && !s->os.fault)
        (void)ext_a2(s);
    return rc;
}

/* ---- WORK-SUBMISSION-RE.md section 6, Stage A and Stage B (static RE, nothing proven on hardware) ----
 * Choices the document leaves open, each a GUESS to flip after a hardware run: queue q = channel slot = stamp index KQ = 0; priority x = 0
 * (also the CL ring k); record 0xf +0x66 (queue vt+0x1e0) = 0; NOP +0x1c (channel+0x38) = 0; first prevTS = 0; the GPU window base of the
 * KSM registers = dev.gfx_base; 0x4090/0x4098/0x21068 are 64-bit stores, the addKicks count a 32-bit store; the enable bit is a plain store
 * of bit q (no read-modify-write). */
#define KQ AGX_KSM_Q0

static volatile uint32_t *ksm_w(struct agx_fwboot *s, unsigned buf, uint32_t off)
{
    return (volatile uint32_t *)((uint8_t *)s->g.ksm.b[buf].va + off);
}


/* The GPU power registers a firmware-driven power-up moves (perf state, domain mask, AFR, GFX PMGR state: the ones `stat` reads), sampled
 * every pump step: a change is logged with the step, at most 16 per command. Shows a power-up that is over before `stat` reads. */
static void pw_sample(struct agx_fwboot *s, uint32_t step)
{
    static const uint32_t off[AGX_FWBOOT_PW_REGS] = {0xd4c004, 0xd4c034, 0xd06160, AGX_PMGR_PS_OFF_GFX};
    uint32_t v[AGX_FWBOOT_PW_REGS];
    _Bool diff = 0;

    for (unsigned i = 0; i < AGX_FWBOOT_PW_REGS; i++) {
        /* idle power-off (boot +0x200000): the GPU may be in state 0 between jobs; only the PMGR PS word (its own island, readable with the
         * domain off, agx_power.h) is read then, the GPU-window words read 0 (gpu-power-report.md safety rule) */
        v[i] = s->g.fw.params.pwr_idle_off && off[i] != AGX_PMGR_PS_OFF_GFX ? 0 : agx_rd32(&s->os.os, s->g.dev.gfx_base + off[i]);
        diff |= v[i] != s->pw_last[i];
        s->pw_last[i] = v[i];
    }
    if (diff && s->pw_logs < 16) {
        s->pw_logs++;
        LOG(s, "agxfw power @%u ms: perf %08x doms %08x afr %08x ps_gfx %08x\n", (unsigned)step, (unsigned)v[0], (unsigned)v[1],
            (unsigned)v[2], (unsigned)v[3]);
    }
}

/* up to ms 1-ms steps of outbox polling and ring draining until done; returns the steps taken (the loop is agx_gpu_wait in the core; the power sampler is its step hook) */
static void pw_step(void *ctx, uint32_t i)
{
    pw_sample((struct agx_fwboot *)ctx, i);
}

static uint32_t pump(struct agx_fwboot *s, uint32_t ms, agx_gpu_done_fn done, uint32_t *events)
{
    s->pw_logs = 0;
    return agx_gpu_wait(&s->g, ms, done, pw_step, s, events, &s->drained);
}


static void log_dm(struct agx_fwboot *s, const char *when)
{
    const agx_chan_record *h = s->g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_CL, 0)].hdr;
    volatile uint32_t *p = ksm_w(s, AGX_KSM_B_REC, 0);

    const uint8_t *e730 = (const uint8_t *)s->g.fw.res[AGX_FWRES_T2].va + s->g.fw.t2_off[AGX_FWINIT_T2_E730];
    uint32_t e71c;

    memcpy(&e71c, e730 + 0xe71c, 4); /* the firmware writes 1 here when it enters its power-up step (text 0x24194) */
    LOG(s, "agxfw dmring %s: read %u write %u H0 %u H30 %u H40 %u P1c %u e71c %u fw1_absent %u\n", when, (unsigned)h->read,
        (unsigned)h->write, (unsigned)p[AGX_KSM_PG_H / 4], (unsigned)p[(AGX_KSM_PG_H + 0x30) / 4], (unsigned)p[(AGX_KSM_PG_H + 0x40) / 4],
        (unsigned)p[0x1c / 4], (unsigned)e71c, (unsigned)s->g.fw.params.fw1_absent);
}

/* the run names its failure: the crashlog (when offered) and the UAT fault words */
static int ksm_end(struct agx_fwboot *s, _Bool ok)
{
    report_fault(s);
    if (ok)
        return 0;
    agx_fwboot_crashlog(s);
    stat_uat_fault(s);
    return 1;
}

/* The KSM block as the hardware shows it (static pass 2026-11-17, register meanings there): enable bitmap, queue q's config / TS words
 * through the indirect port (selector q<<44 | 0x2008<<40 | reg at +0x4090, data at +0x4098), completion queue 0 base and count, the
 * block status and interrupt status. Reads, plus the selector stores of the port. */
static void ksm_hwstat(struct agx_fwboot *s, const char *when)
{
    agx_os *os = &s->os.os;
    uint64_t g = s->g.dev.gfx_base, v[3];
    static const uint32_t reg[3] = {0x21008, 0x21010, 0x21020};

    if (!agx_gpu_regs_ok(&s->g)) {
        LOG(s, "agxfw ksm %s: GPU registers not read (idle-off, firmware reports the GPU off)\n", when);
        return;
    }

    for (unsigned i = 0; i < 3; i++) {
        agx_wr64(os, g + AGX_KSM_DOORBELL_A_OFF, ((uint64_t)KQ << 44) | 0x20080000000000ULL | reg[i]);
        v[i] = agx_rd64(os, g + AGX_KSM_DOORBELL_B_OFF);
    }
    LOG(s, "agxfw ksm %s: en %llx q.cfg %llx q.10 %llx q.20 %llx\n", when, (unsigned long long)agx_rd64(os, g + 0x21038),
        (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2]);
    LOG(s, "agxfw ksm %s: cq0 %llx cnt %llx st %llx irq %llx ev %llx pd %llx\n", when, (unsigned long long)agx_rd64(os, g + 0x21148),
        (unsigned long long)agx_rd64(os, g + 0x21168), (unsigned long long)agx_rd64(os, g + 0x21208),
        (unsigned long long)agx_rd64(os, g + 0x21240), (unsigned long long)agx_rd64(os, g + 0x211b8),
        (unsigned long long)agx_rd64(os, g + 0xc148));
}

/* GPU power-up from the host (static pass 2026-11-17 on armfw1_g17x 3514.60.8: this is what the role-1 firmware does when role 0
 * asks it to power the GPU, F1:0xf950 steps 2-5; no PMP/SMC message, no state only GFX1 holds). Run gpu-real-m3d: without it the
 * KSM block counts kicks and never executes them. Whether the AP may write the perf-state page is what this command decides.
 *   reads: perf state +0xd4c004, domain word +0xd4c034, CHIP_INFO_2 +0xd04010 (N = cores * clusters), AFR +0xd06160
 *   AFR:   only if its state reads 0: +0xd06160 = 0x11, poll (& 0x1f) == 1
 *   GPU:   +0xd4c004 = pstate | 0x10 (32-bit), poll (& 0x1f) == pstate          <- the deciding write
 *   doms:  poll (+0xd4c034 & 0xffff) == (1 << N) - 1, then +0xd4c034 = mask (32-bit), +0x58d0 = 0 (64-bit); handoff +0x648 (u8) = 1
 * Returns 0 when the perf state reads back pstate, 1 otherwise, -1 when no firmware is ready. */
static _Bool gpuon_poll(struct agx_fwboot *s, uint64_t pa, uint32_t mask, uint32_t want, uint32_t *last)
{
    for (unsigned i = 0; i < 2000; i++) { /* 20 ms */
        *last = agx_rd32(&s->os.os, pa);
        if ((*last & mask) == want || s->os.fault)
            break;
        agx_udelay(&s->os.os, 10);
    }
    return (*last & mask) == want && !s->os.fault;
}

int agx_fwboot_gpuon(struct agx_fwboot *s, uint32_t pstate)
{
    agx_os *os;
    uint64_t g;
    uint32_t ps, dom, ci2, afr, n, mask, v = 0;
    _Bool ok;
    uint8_t *h;

    if (s == NULL || !s->g.ready)
        return -1;
    if (pstate < 1 || pstate > 15)
        return 1;
    os = &s->os.os;
    g = s->g.dev.gfx_base;
    ps = agx_rd32(os, g + 0xd4c004);
    dom = agx_rd32(os, g + 0xd4c034);
    ci2 = agx_rd32(os, g + 0xd04010);
    afr = agx_rd32(os, g + 0xd06160);
    n = ((ci2 >> 8) & 0xff) * ((ci2 >> 16) & 0xf);
    mask = n && n < 16 ? (1u << n) - 1 : 0;
    LOG(s, "agxfw gpuon before: pstate %x doms %x chip2 %x (n %u) afr %x pd %llx\n", (unsigned)ps, (unsigned)dom, (unsigned)ci2, (unsigned)n,
        (unsigned)afr, (unsigned long long)agx_rd64(os, g + 0xc148));
    if ((afr & 0xf) == 0) {
        agx_wr32(os, g + 0xd06160, 0x11);
        ok = gpuon_poll(s, g + 0xd06160, 0x1f, 1, &v);
        LOG(s, "agxfw gpuon afr: wrote 0x11, reads %x (%s)\n", (unsigned)v, ok ? "ok" : "not reached");
    }
    agx_wr32(os, g + 0xd4c004, pstate | 0x10);
    ok = gpuon_poll(s, g + 0xd4c004, 0x1f, pstate, &v);
    LOG(s, "agxfw gpuon pstate: wrote %x, reads %x (%s)\n", (unsigned)(pstate | 0x10), (unsigned)v, ok ? "ok" : "NOT reached");
    if (ok && mask) {
        _Bool dok = gpuon_poll(s, g + 0xd4c034, 0xffff, mask, &v);

        LOG(s, "agxfw gpuon doms: status %x want %x (%s)\n", (unsigned)v, (unsigned)mask, dok ? "ok" : "not reached");
        agx_wr32(os, g + 0xd4c034, mask);
        agx_wr64(os, g + 0x58d0, 0);
        h = agx_os_el2_map_phys(os, s->in.handoff_pa, 0x4000);
        if (h != NULL)
            *(volatile uint8_t *)(h + 0x648) = 1;
    }
    LOG(s, "agxfw gpuon after: pstate %x doms %x afr %x pd %llx st %llx\n", (unsigned)agx_rd32(os, g + 0xd4c004),
        (unsigned)agx_rd32(os, g + 0xd4c034), (unsigned)agx_rd32(os, g + 0xd06160), (unsigned long long)agx_rd64(os, g + 0xc148),
        (unsigned long long)agx_rd64(os, g + 0x21208));
    report_fault(s);
    return ok ? 0 : 1;
}

int agx_fwboot_dmring(struct agx_fwboot *s, uint32_t ms, uint32_t etype)
{
    uint32_t ev = 0, t;
    agx_status st;

    if (s == NULL || !s->g.ready || !s->g.ksm_on)
        return -1;
    if (etype > 2)
        return 1;
    LOG(s, "agxfw dmring: entry type %u\n", (unsigned)etype);
    log_dm(s, "before");
    /* S6: the send, the wait and the dm_done latch are agx_gpu_queue_setup (core/agx_gpu.c); the latch is taken BEFORE log_dm(after) (the old monitor read dm_done after it; log_dm reads memory only), and the line below prints the latched g.dm_done */
    s->pw_logs = 0;
    st = agx_gpu_queue_setup(&s->g, etype, ms, pw_step, s, &ev, &s->drained, &t);
    if (st != AGX_OK) {
        LOG(s, "agxfw dmring: not sent: %d\n", (int)st);
        return ksm_end(s, 0);
    }
    log_dm(s, "after");
    LOG(s, "agxfw dmring: %s after %u ms, %u gfx event(s)\n", s->g.dm_done ? "COMPLETED" : "NOT completed", (unsigned)t, (unsigned)ev);
    return ksm_end(s, s->g.dm_done);
}

/* One more kick word on ep 0x21 after a Stage A that did not complete: 0x80<<48 | type<<48 | low, type 3 (DataMaster kick, low = k<<2 |
 * dm) or 5 (the kext's ring-empty request) only - the firmware's handler accepts 3,4,5,6,7,9 and aborts on anything else (F:0x253a0).
 * Polls like Stage A and reports the same words; a walk of the pending entry completes Stage A for this boot. */
int agx_fwboot_kick(struct agx_fwboot *s, uint32_t type, uint32_t low, uint32_t ms)
{
    uint32_t ev = 0, t;
    agx_status st;

    if (s == NULL || !s->g.ready || !s->g.ksm_on)
        return -1;
    if (type != 3 && type != 5) {
        LOG(s, "agxfw kick: type %u refused (3 or 5)\n", (unsigned)type);
        return 1;
    }
    st = agx_rtkit_send_kick(&s->g.dev, 0, 0x0080000000000000ULL | ((uint64_t)type << 48) | (low & 0xffffu));
    t = pump(s, ms, agx_gpu_dm_done, &ev);
    log_dm(s, "kick");
    s->g.dm_done = agx_gpu_dm_done(&s->g);
    LOG(s, "agxfw kick: type %u low 0x%x sent %d: %s after %u ms, %u gfx event(s)\n", (unsigned)type, (unsigned)low, (int)st,
        s->g.dm_done ? "COMPLETED" : "NOT completed", (unsigned)t, (unsigned)ev);
    return s->g.dm_done ? 0 : 1;
}

/* kind 0: the NOP job (record 0x11). kind 0x100 | ctx: a type-3 CL record the hardware skips (agx_ksm_cl_skip_send), context id ctx. */
static int nop_run(struct agx_fwboot *s, uint32_t ms, uint32_t kind)
{
    uint32_t ev = 0, t, m[4];
    agx_status st;

    if (s == NULL || !s->g.ready || !s->g.ksm_on)
        return -1;
    if (!s->g.dm_done) {
        LOG(s, "agxfw nop: refused: no completed dmring in this boot\n");
        return 1;
    }
    if (((kind >> 16) & 7) > 6 || (((kind >> 16) & 7) >= 3 && (!s->g.ksm.gen_layout || (kind & 0x700) != 0x400))) {
        LOG(s, "agxfw nop: refused: kind 0x%x (0x30400 = iota, 0x40400 = copy, 0x50400 = addk (out[i] = i + 0x1000), 0x60400 = mulk (out[i] = i * 3 + 7), all four only after `agxfw boot 78`; 0x10400 / 0x20400 = store)\n", (unsigned)kind);
        return 1;
    }
    (void)agx_gpu_next_stamp(&s->g);
    LOG(s, "agxfw nop: stamp 0x%08x before, value 0x%08x ts %u%s\n", (unsigned)*ksm_w(s, AGX_KSM_B_STAMP, 4 * KQ), (unsigned)s->g.nop_v,
        (unsigned)s->g.ksm.ts, (kind & 0x700) == 0x400 ? " (type-3 CL record, CDM Launch of `stop`, RUN)" : (kind & 0x300) == 0x300 ? " (type-3 CL record with register lists, RUN)" : (kind & 0x300) == 0x200 ? " (type-3 CL record with register lists, skipped)" : kind & 0x100 ? " (type-3 CL record, skipped by the hardware)" : "");
    ksm_hwstat(s, "before");
    if (agx_gpu_hw_config_once(&s->g))
        ksm_hwstat(s, "configured");
    if ((((kind & 0x700) >= 0x200 && (kind & 0x700) <= 0x500)) && (kind & 0xff) != 0 && !(s->g.ctx_att >> (kind & 0x3f) & 1)) {
        /* a user context id: install its TTBAT pair (the same tables as ctx 0, format of the analysis notes), once per boot */
        st = agx_gpu_ctx_attach(&s->g, kind & 0xff);
        LOG(s, "agxfw nop: ctx %u TTBAT pair installed: status %d\n", (unsigned)(kind & 0xff), (int)st);
    }
    st = agx_gpu_nop_send(&s->g, kind);
    if (st != AGX_OK) {
        LOG(s, "agxfw nop: not sent: %d\n", (int)st);
        return ksm_end(s, 0);
    }
    t = pump(s, ms, agx_gpu_nop_done, &ev);
    if (s->g.rings)
        s->drained += agx_gpu_drain_both(&s->g);
    agx_fwring_take_stamps(&s->g.fwr, m);
    LOG(s, "agxfw nop: stamp 0x%08x after %u ms, %u gfx event(s); type-1 mask %08x %08x %08x %08x; type-4 %u type-7 %u other %u\n",
        (unsigned)*ksm_w(s, AGX_KSM_B_STAMP, 4 * KQ), (unsigned)t, (unsigned)ev, (unsigned)m[0], (unsigned)m[1], (unsigned)m[2],
        (unsigned)m[3], (unsigned)s->g.fwr.faults, (unsigned)s->g.fwr.chan_errors, (unsigned)s->g.fwr.other);
    if (s->g.fwr1.bound)
        LOG(s, "agxfw gfx1 rings: type-4 %u (%08x %08x %08x %08x) type-7 %u other %u, event ring consumed %u stopped %u\n", (unsigned)s->g.fwr1.faults,
            (unsigned)s->g.fwr1.last_fault[0], (unsigned)s->g.fwr1.last_fault[1], (unsigned)s->g.fwr1.last_fault[2], (unsigned)s->g.fwr1.last_fault[3],
            (unsigned)s->g.fwr1.chan_errors, (unsigned)s->g.fwr1.other, (unsigned)s->g.fwr1.ring[AGX_FWR_EVENT].consumed,
            (unsigned)s->g.fwr1.ring[AGX_FWR_EVENT].stopped);
    ksm_hwstat(s, "after");
    if (kind & 0x700) {
        volatile uint32_t *c = ksm_w(s, AGX_KSM_B_CL, 0);

        LOG(s, "agxfw nop cl: rec+0xff9 %x +0xf2c %08x%08x notifier +0xc %u +0x20 %x +0x24 %x tsq %08x%08x fault count %u\n",
            (unsigned)(c[0xff8 / 4] >> 8), (unsigned)c[0xf30 / 4], (unsigned)c[0xf2c / 4], (unsigned)c[(AGX_KSM_CL_NOTIFIER + 0xc) / 4],
            (unsigned)c[(AGX_KSM_CL_NOTIFIER + 0x20) / 4], (unsigned)c[(AGX_KSM_CL_NOTIFIER + 0x24) / 4],
            (unsigned)c[(AGX_KSM_CL_TSQ + 4) / 4], (unsigned)c[AGX_KSM_CL_TSQ / 4], (unsigned)c[(AGX_KSM_CL_TSQ + 0x14) / 4]);
    }
    if (kind & 0x70000) {
        volatile uint32_t *o = ksm_w(s, AGX_KSM_B_OUT, 0);
        const uint32_t cls = (kind >> 16) & 7;

        if (cls >= 3) { /* M3C-20/21/22: iota / copy / addk / mulk, 64 threads */
            const enum agx_kernel kn = cls == 3 ? AGX_KERNEL_IOTA : cls == 4 ? AGX_KERNEL_COPY : cls == 5 ? AGX_KERNEL_ADDK : AGX_KERNEL_MULK;
            uint32_t stray = 0, bad = agx_ksm_kernel_check(&s->g.ksm, kn, &stray);

            LOG(s, "agxfw nop out: [0] 0x%08x [1] 0x%08x [2] 0x%08x [3] 0x%08x [62] 0x%08x [63] 0x%08x [64] 0x%08x\n", (unsigned)o[0], (unsigned)o[1], (unsigned)o[2], (unsigned)o[3],
                (unsigned)o[62], (unsigned)o[63], (unsigned)o[64]);
            LOG(s, "agxfw nop %s: %u of 64 words wrong, %u stray words of 960 (expect %s): %s\n", kn == AGX_KERNEL_IOTA ? "iota" : kn == AGX_KERNEL_ADDK ? "addk" : kn == AGX_KERNEL_MULK ? "mulk" : "copy", (unsigned)bad, (unsigned)stray,
                kn == AGX_KERNEL_IOTA ? "out[i] == i" : kn == AGX_KERNEL_ADDK ? "out[i] == i + 0x1000" : kn == AGX_KERNEL_MULK ? "out[i] == i * 3 + 7" : "out[i] == in[i] = 0x1000 + i", bad == 0 && stray == 0 ? "PASS" : "FAIL");
        } else
            LOG(s, "agxfw nop out: [0] 0x%08x [1] 0x%08x [2] 0x%08x [3] 0x%08x (expect 0x12345678 in [0])\n", (unsigned)o[0], (unsigned)o[1], (unsigned)o[2], (unsigned)o[3]);
    }
    LOG(s, "agxfw nop: %s\n", agx_gpu_nop_done(&s->g) ? "COMPLETED" : "NOT completed");
    return ksm_end(s, agx_gpu_nop_done(&s->g));
}


/* ---- GPU recovery (static RE 2026-11-19: kext AGXAccelerator::restartWorkQueue + armfw vendor function/2a4f4) ----
 * The firmware owns the reset. Handshake on the 0xe730 region: +0x4ad0 u64 device-recovery count, +0x4ae0 u32 state (0 run, 1 firmware stopped, 2 host
 * acknowledged, 3 firmware reset done, back to 0 = host releases), +0x4af0 u32 host-requested flag. Host side of a hang: mailbox word 0x86<<48 | count
 * on endpoint 0x21 (role 0), the firmware sets 4af0 = 1, 4ae0 = 1, count++, spins for 2, clears its channel state tables, sets 3, spins for 0. */
#define REC_CNT AGX_GPU_REC_CNT
#define REC_ST AGX_GPU_REC_ST
#define REC_HOST AGX_GPU_REC_HOST
#define REC_PROG AGX_GPU_REC_PROG

/* the handshake itself is agx_gpu_recover in the core (S7); these are the monitor's names for its word readers */
static volatile uint8_t *rec_blk(struct agx_fwboot *s)
{
    return agx_gpu_rec_blk(&s->g);
}

static uint64_t rec_cnt(struct agx_fwboot *s)
{
    return agx_gpu_rec_cnt(&s->g);
}

static uint32_t rec_u32(struct agx_fwboot *s, uint32_t off)
{
    return agx_gpu_rec_u32(&s->g, off);
}

static void rec_log(struct agx_fwboot *s, const char *when)
{
    LOG(s, "agxfw recover %s: count %u state %u host %u progress %u\n", when, (unsigned)rec_cnt(s), (unsigned)rec_u32(s, REC_ST), (unsigned)rec_u32(s, REC_HOST),
        (unsigned)rec_u32(s, REC_PROG));
}

/* Round 2: firmware globals read from the roles' private data (read-only). The ADT's gfx-data-base 0x10002520000 holds role 0's rw data starting at its VA
 * 0x50000 (the _RTK_EXT_SHD_DTA crashlog at VA 0x110000 = 0x100025e0000 confirms), gfx1-data-base 0x100025e8000 holds role 1's starting at its VA 0x54000
 * (crashlog 0x1000269c000 at VA 0x108000). Names: role 0 F0 0x1087c0.. semaphores (kernel objects: 0 idle, 1 signalled, >3 a waiter), 0x1089e8 event flags
 * (|= 7 channels, 0x1000000 recovery start, 0x2000000 recovery end), 0x108a40 recovery-in-progress, 0x108ce8 sampler flags; role 1 F1 0x101230 event flags (type 0xb =
 * 0x400000000, type 6 = 0x400, type 7 = 0x8000), 0x101248 stopped, 0x100dd0.. remote semaphores (idx 2 = 0x100de0). */
#define FW0_PA(va) (0x10002520000ULL + ((va) - 0x50000ULL))
#define FW1_PA(va) (0x100025e8000ULL + ((va) - 0x54000ULL))

#if AGX_DIAG
static void rec_fwmem(struct agx_fwboot *s, const char *when)
{
    static const uint32_t sem0[] = {0x1087c0, 0x1087c8, 0x1087d0, 0x1087d8, 0x1087e0, 0x1087e8, 0x1087f0, 0x1087f8, 0x108800, 0x108808};
    static const uint32_t var0[] = {0x1089e8, 0x108a38, 0x108a40, 0x108a44, 0x108a48, 0x108a50, 0x108c48, 0x108ce8, 0x109230, 0x109234, 0x109268, 0x109248};
    static const uint32_t var1[] = {0x101230, 0x101240, 0x101248, 0x102218, 0x102270, 0x100dd0, 0x100dd8, 0x100de0, 0x100de8, 0x100e98};
    const volatile uint64_t *p;

    if ((p = stat_map(s, "fw0-data", FW0_PA(0x108000), 0x2000)) != NULL) {
        for (unsigned i = 0; i < sizeof sem0 / sizeof sem0[0]; i++)
            LOG(s, "agxfw recfw0 %s: sem %x = %llx\n", when, (unsigned)sem0[i], (unsigned long long)p[(sem0[i] - 0x108000) / 8]);
        for (unsigned i = 0; i < sizeof var0 / sizeof var0[0]; i++)
            LOG(s, "agxfw recfw0 %s: var %x = %llx\n", when, (unsigned)var0[i], (unsigned long long)p[(var0[i] - 0x108000) / 8]);
    }
    /* thread handles (F0 0x108c50 agx_recovery, 0x108cf0 agx_sampler, 0x1089f0 agx_scheduler, 0x108af8 agx_pwr_metrics_server): the object, when its VA lies in the data image */
    if ((p = stat_map(s, "fw0-data", FW0_PA(0x108000), 0x2000)) != NULL) {
        static const uint32_t thr[] = {0x108c50, 0x1089f0, 0x108cf0, 0x108af8};

        for (unsigned i = 0; i < sizeof thr / sizeof thr[0]; i++) {
            uint64_t v = p[(thr[i] - 0x108000) / 8], o = v & 0xffffffffffULL;
            const volatile uint64_t *q;

            LOG(s, "agxfw recthr %s: handle %x = %llx\n", when, (unsigned)thr[i], (unsigned long long)v);
            if (o >= 0x50000 && o + 0x200 <= 0x118000 && (q = stat_map(s, "fw0-thread", FW0_PA(o), 0x200)) != NULL)
                for (unsigned w = 0; w < 0x200 / 8; w += 4)
                    LOG(s, "agxfw recthr %s: %x+%x: %016llx %016llx %016llx %016llx\n", when, (unsigned)thr[i], w * 8, (unsigned long long)q[w],
                        (unsigned long long)q[w + 1], (unsigned long long)q[w + 2], (unsigned long long)q[w + 3]);
        }
    }
    /* the agx_recovery thread's stack (object 0xff6c8: stack size 0x1000, +0x38 = 0xfe360, +0x48 = 0xff378): every qword that looks like a signed text pointer
     * (low 40 bits below the text end, signature bits set), as VA: low 20 bits; the lowest address with one is the deepest frame */
    if ((p = stat_map(s, "fw0-stack", FW0_PA(0xfe000), 0x2000)) != NULL)
        for (unsigned w = 0; w < 0x2000 / 8; w++) {
            uint64_t v = p[w];

            if ((v & 0xffffffffffULL) >= 0x1000 && (v & 0xffffffffffULL) < 0x4d000 && (v >> 40) != 0 && (v >> 40) != 0xfffffc)
                LOG(s, "agxfw recstk %s: %x: %llx -> text %x\n", when, (unsigned)(0xfe000 + w * 8), (unsigned long long)v, (unsigned)(v & 0xfffff));
        }
    if (s->g.fw1.dev.asc_started && (p = stat_map(s, "fw1-data", FW1_PA(0x100000), 0x4000)) != NULL)
        for (unsigned i = 0; i < sizeof var1 / sizeof var1[0]; i++)
            LOG(s, "agxfw recfw1 %s: var %x = %llx\n", when, (unsigned)var1[i], (unsigned long long)p[(var1[i] - 0x100000) / 8]);
}

/* Round 2: both roles' view of the handshake and of GFX1's power block while role 0 sits at state 2 (reads only). Role 0 waits there for GFX1's
 * 0x1d/idx 2 reply to its IOP messages 0xb (power cycle) and 7 (resume); GFX1 does the power cycle (F1:0x2b73c, event 0x22). */
static void rec_probe(struct agx_fwboot *s, const char *when)
{
    const volatile uint32_t *hw = (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW]);
    const volatile uint32_t *f1 = (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T2].va + s->g.fw.t2_off[AGX_FWINIT_T2_FLAGS_ROLE1]);
    const volatile uint32_t *f0 = (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T2].va + s->g.fw.t2_off[AGX_FWINIT_T2_FLAGS_ROLE0]);
    const volatile uint32_t *r1 = (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T2].va + s->g.fw.t2_off[AGX_FWINIT_T2_780]);
    const volatile uint32_t *e7 = (const volatile uint32_t *)rec_blk(s);
    uint64_t g = s->g.dev.gfx_base;

    LOG(s, "agxfw recprobe %s: gfx1 hw +0c %u +10 %u +38 %u +5c %u +78 %u +a4 %u +a8 %u | flags1 +10 %u +14 %u +18 %u | flags0 +10 %u +14 %u +18 %u\n", when,
        (unsigned)hw[0xc / 4], (unsigned)hw[0x10 / 4], (unsigned)hw[0x38 / 4], (unsigned)hw[0x5c / 4], (unsigned)hw[0x78 / 4], (unsigned)hw[0xa4 / 4],
        (unsigned)hw[0xa8 / 4], (unsigned)f1[0x10 / 4], (unsigned)f1[0x14 / 4], (unsigned)f1[0x18 / 4], (unsigned)f0[0x10 / 4], (unsigned)f0[0x14 / 4],
        (unsigned)f0[0x18 / 4]);
    LOG(s, "agxfw recprobe %s: r1+784 %u r1+788 0x%08x%08x | e730 +e71c %u +e720 %u +4ad0 %u +4ae0 %u +4af0 %u +4b00 %u\n", when, (unsigned)r1[0x784 / 4],
        (unsigned)r1[0x78c / 4], (unsigned)r1[0x788 / 4], (unsigned)e7[0xe71c / 4], (unsigned)e7[0xe720 / 4], (unsigned)e7[0x4ad0 / 4], (unsigned)e7[0x4ae0 / 4],
        (unsigned)e7[0x4af0 / 4], (unsigned)e7[0x4b00 / 4]);
    {
        const volatile uint64_t *d1 = s->g.fw1.dev.asc_started ? stat_map(s, "fw1-data", FW1_PA(0x100000), 0x4000) : NULL;
        const volatile uint64_t *h8 = (const volatile uint64_t *)hw;

        /* gpu-real-recover-15: GFX1 crashed in F1:0xec18 at F:0xf538 `ldr x8,[x8,#0x160]`, FAR 0x160: a pointer read from [x21+0x5a0] was 0. x21 is either the
         * power block (hw+0x5a0) or F1 global 0x102ca8 (F1:0xf950 uses the global with the same +0x160 offset) */
        LOG(s, "agxfw recprobe %s: hw+590 %llx hw+598 %llx hw+5a0 %llx hw+5a8 %llx | F1 g102ca0 %llx g102ca8 %llx g102cb0 %llx\n", when, (unsigned long long)h8[0x590 / 8],
            (unsigned long long)h8[0x598 / 8], (unsigned long long)h8[0x5a0 / 8], (unsigned long long)h8[0x5a8 / 8],
            (unsigned long long)(d1 ? d1[(0x102ca0 - 0x100000) / 8] : 0), (unsigned long long)(d1 ? d1[(0x102ca8 - 0x100000) / 8] : 0),
            (unsigned long long)(d1 ? d1[(0x102cb0 - 0x100000) / 8] : 0));
    }
    if (strcmp(when, "before") == 0) { /* F1's pointer globals (0x1029b0 GCPMS registers, 0x102ca8): non-zero qwords of 0x102700..0x102d00 */
        const volatile uint64_t *d1 = s->g.fw1.dev.asc_started ? stat_map(s, "fw1-data", FW1_PA(0x100000), 0x4000) : NULL;

        LOG(s, "agxfw recprobe %s: gfx_base 0x%llx\n", when, (unsigned long long)g);
        for (unsigned a = 0x102700; d1 != NULL && a < 0x102d00; a += 8)
            if (d1[(a - 0x100000) / 8] != 0)
                LOG(s, "agxfw recprobe %s: F1 %x = %llx\n", when, a, (unsigned long long)d1[(a - 0x100000) / 8]);
    }
    stat_reg(s, "rp_asc0_status", s->g.dev.asc_base + AGX_ASC_CPU_STATUS, 32);
    stat_reg(s, "rp_asc0_idle", s->g.dev.asc_base + AGX_ASC_IDLE_STATUS, 32);
    stat_reg(s, "rp_asc0_inbox", s->g.dev.asc_base + AGX_ASC_INBOX0_CTRL, 32);
    stat_reg(s, "rp_asc0_outbox", s->g.dev.asc_base + AGX_ASC_OUTBOX0_CTRL, 32);
    stat_reg(s, "rp_asc1_status", g + AGX_OFF_ASC_GFX1 + AGX_ASC_CPU_STATUS, 32);
    stat_reg(s, "rp_asc1_idle", g + AGX_OFF_ASC_GFX1 + AGX_ASC_IDLE_STATUS, 32);
    stat_reg(s, "rp_asc1_inbox", g + AGX_OFF_ASC_GFX1 + AGX_ASC_INBOX0_CTRL, 32);
    stat_reg(s, "rp_asc1_outbox", g + AGX_OFF_ASC_GFX1 + AGX_ASC_OUTBOX0_CTRL, 32);
    /* the F2F mailbox between the roles (F0:0x1bb04: own = wrapper + 0x4000, peer = wrapper + 0x800000 + 0x4000): the same control registers as the main mailbox's
     * +0x110 (A2I) / +0x114 (I2A) at +0x4000; bit 17 = empty. Control registers only, never the data FIFO. */
    stat_reg(s, "rp_f2f0_a2i", s->g.dev.asc_base + 0x4110, 32);
    stat_reg(s, "rp_f2f0_i2a", s->g.dev.asc_base + 0x4114, 32);
    stat_reg(s, "rp_f2f1_a2i", g + AGX_OFF_ASC_GFX1 + 0x4110, 32);
    stat_reg(s, "rp_f2f1_i2a", g + AGX_OFF_ASC_GFX1 + 0x4114, 32);
    rec_fwmem(s, when);
}


/* Round 3: observation of the stall. Every watched word is sampled at 1 ms steps for the first 100 ms after the ack and every 100 ms after; a change is printed with
 * its time. Register words are real reads (strong evidence); words in the roles' RAM are read from the AP and may be stale (the ASC caches its stores: weaker). */
#define RW_MAX 48
struct rec_watch {
    const char *name[RW_MAX];
    uint64_t last[RW_MAX];
    _Bool seen[RW_MAX];
    unsigned n;
    const volatile uint64_t *fw0, *fw1; /* role-0 data at VA 0x108000.., role-1 data at VA 0x100000.. */
};

static uint64_t rw_val(struct agx_fwboot *s, struct rec_watch *w, unsigned i)
{
    const volatile uint8_t *e7 = rec_blk(s);
    const volatile uint32_t *r1 = (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T2].va + s->g.fw.t2_off[AGX_FWINIT_T2_780]);
    const volatile uint32_t *hw = (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW]);
    uint64_t g = s->g.dev.gfx_base;
    agx_os *os = &s->os.os;

    switch (i) {
    case 0: return agx_rd32(os, g + 0xd10010);
    case 1: return agx_rd32(os, g + 0xd10080);
    case 2: return agx_rd32(os, g + 0xd06160);
    case 3: return agx_rd32(os, g + 0xd4c004);
    case 4: return agx_rd32(os, g + 0x1e828);
    case 5: return agx_rd32(os, g + 0x59b0);
    case 6: return agx_rd32(os, g + 0x1e820);
    case 7: return agx_rd32(os, g + 0xd4c034);
    case 8: return agx_rd32(os, g + AGX_PMGR_PS_OFF_GFX);
    case 9: return agx_rd32(os, s->g.dev.asc_base + AGX_ASC_CPU_STATUS);
    case 10: return agx_rd32(os, g + AGX_OFF_ASC_GFX1 + AGX_ASC_CPU_STATUS);
    case 11: return agx_rd32(os, s->g.dev.asc_base + AGX_ASC_INBOX0_CTRL);
    case 12: return agx_rd32(os, s->g.dev.asc_base + AGX_ASC_OUTBOX0_CTRL);
    case 13: return agx_rd32(os, g + AGX_OFF_ASC_GFX1 + AGX_ASC_INBOX0_CTRL);
    case 14: return agx_rd32(os, g + AGX_OFF_ASC_GFX1 + AGX_ASC_OUTBOX0_CTRL);
    case 15: return agx_rd32(os, g + 0xd10000);
    case 16: return agx_rd32(os, g + 0x59c8);
    case 17: return agx_rd32(os, g + 0x9610);
    case 18: return agx_rd32(os, g + 0xbc08);
    case 19: return r1[0x784 / 4];
    case 20: return r1[0x788 / 4];
    case 21: return *(const volatile uint32_t *)(e7 + 0xe71c);
    case 22: return *(const volatile uint32_t *)(e7 + 0xe720);
    case 23: return rec_u32(s, REC_ST);
    case 24: return rec_u32(s, REC_PROG);
    case 25: return rec_cnt(s);
    case 26: return hw[0x38 / 4];
    case 27: return hw[0x10 / 4];
    case 28: return hw[0x78 / 4];
    case 29: return w->fw1 ? w->fw1[(0x101248 - 0x100000) / 8] : 0; /* GFX1 0x101248 stopped flag (type 6 handled) */
    case 30: return w->fw1 ? w->fw1[(0x101230 - 0x100000) / 8] : 0; /* GFX1 event word */
    case 31: return w->fw1 ? w->fw1[(0x102270 - 0x100000) / 8] : 0;
    case 32: return w->fw1 ? w->fw1[(0x100de0 - 0x100000) / 8] : 0; /* remote semaphore idx 2 */
    case 33: return w->fw0 ? w->fw0[(0x108a40 - 0x108000) / 8] : 0;
    case 34: return w->fw0 ? w->fw0[(0x1089e8 - 0x108000) / 8] : 0;
    case 35: return w->fw0 ? w->fw0[(0x1087d0 - 0x108000) / 8] : 0; /* sem idx 2 (GFX1 replies to 0xb / 7) */
    case 36: return w->fw0 ? w->fw0[(0x1087f8 - 0x108000) / 8] : 0; /* sampler */
    case 37: return w->fw0 ? w->fw0[(0x108800 - 0x108000) / 8] : 0; /* worker */
    case 38: return w->fw0 ? w->fw0[(0x108ce8 - 0x108000) / 8] : 0;
    case 39: return w->fw0 ? w->fw0[(0x108a50 - 0x108000) / 8] : 0;
    case 40: return w->fw1 ? w->fw1[(0x102e08 - 0x100000) / 8] : 0; /* GFX1 0x2850+0x1028 copy */
    case 41: return w->fw1 ? w->fw1[(0x102dc8 - 0x100000) / 8] : 0; /* 0x2850+0xfc0 copy */
    default: return 0;
    }
}

static const char *const rw_names[] = {"G+d10010", "G+d10080", "G+d06160", "G+d4c004", "G+1e828", "G+59b0", "G+1e820", "G+d4c034", "ps_gfx", "asc0_status", "asc1_status",
    "asc0_in", "asc0_out", "asc1_in", "asc1_out", "G+d10000", "G+59c8", "G+9610", "G+bc08", "r1+784", "r1+788", "e71c", "e720", "rec_state", "rec_prog", "rec_cnt",
    "gfx1_hw38", "gfx1_hw10", "gfx1_hw78", "F1:101248", "F1:101230", "F1:102270", "F1:100de0", "F0:108a40", "F0:1089e8", "F0:1087d0", "F0:1087f8", "F0:108800",
    "F0:108ce8", "F0:108a50", "F1:102e08", "F1:102dc8"};
#define RW_N (sizeof rw_names / sizeof rw_names[0])

static void rw_sample(struct agx_fwboot *s, struct rec_watch *w, uint32_t ms, _Bool all)
{
    for (unsigned i = 0; i < RW_N; i++) {
        uint64_t v = rw_val(s, w, i);

        if (s->os.fault)
            return;
        if (all || !w->seen[i] || v != w->last[i]) {
            LOG(s, "agxfw recwatch @%u ms: %s %s0x%llx%s\n", (unsigned)ms, rw_names[i], w->seen[i] ? "" : "= ", (unsigned long long)v,
                w->seen[i] ? " (changed)" : "");
            w->seen[i] = 1;
            w->last[i] = v;
        }
    }
}

/* the firmware's own log lines (text records of the role's log region: nine logs x 0x100 slots x 0xd8 bytes, record: u32 3 = valid, u32 sequence, u64 timestamp,
 * text from +0x10; fw F1:0x29f90 writes them) not printed before. There is no RTKit syslog endpoint on this firmware (roll-call announces 0, 1, 0x20, 0x21 only). */
static uint32_t rec_lognext[2][9]; /* per role and log: the next sequence number not printed yet */
static unsigned rec_lognmax = 200; /* lines per call; the DVFS read-out lowers it so the 64 KiB command log keeps room */
static _Bool rec_lognwait;          /* the DVFS read-out: only lines about waits, errors, aborts and the quantum (PIO poll, Error, abort, Quantum, timeout, "Waiting for space to add statistics": F1:0x1211c) */

static void rec_fwlog(struct agx_fwboot *s, unsigned role, uint32_t ms)
{
    const uint8_t *st, *rec;
    unsigned ent = role ? AGX_FWINIT_T2_STATE200_ROLE1 : AGX_FWINIT_T2_STATE200_ROLE0;
    unsigned nl = 0;

    if (role && !s->g.fw1.dev.asc_started)
        return;
    rec = (const uint8_t *)s->g.fw.res[AGX_FWRES_T2].va + s->g.fw.t2_off[ent];
    st = (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[role ? AGX_FWINIT_T1_STATE_ROLE1 : AGX_FWINIT_T1_STATE_ROLE0];
    agx_dcache_clean(&s->os.os, rec, 9 * 0x100 * 0xd8);
    agx_dcache_clean(&s->os.os, st, 0x300);
    if (ms == 0)
        LOG(s, "agxfw fwlog role %u: state +250 %u +1d0 %llx +1d8 %llx +200 %llx\n", role, (unsigned)*(const uint32_t *)(st + 0x250), (unsigned long long)*(const uint64_t *)(st + 0x1d0),
            (unsigned long long)*(const uint64_t *)(st + 0x1d8), (unsigned long long)*(const uint64_t *)(st + 0x200));
    {
        uint32_t top[9];

        memcpy(top, rec_lognext[role], sizeof top);
        for (unsigned i = 0; i < 9 * 0x100; i++) {
            const uint8_t *r = rec + (size_t)i * 0xd8;
            uint32_t tag, seq;
            char txt[201];

            memcpy(&tag, r, 4);
            memcpy(&seq, r + 4, 4);
            if (tag != 3 || seq >= 0x80000000u)
                continue;
            if (seq + 1 > top[i >> 8])
                top[i >> 8] = seq + 1;
            if (ms == 0 || seq < rec_lognext[role][i >> 8] || nl >= rec_lognmax)
                continue; /* the first call only sets the baseline */
            memcpy(txt, r + 0x10, 200);
            txt[200] = 0;
            if (rec_lognwait && !strstr(txt, "PIO") && !strstr(txt, "rror") && !strstr(txt, "abort") && !strstr(txt, "uantum") && !strstr(txt, "timeout") && !strstr(txt, "Waiting"))
                continue;
            for (unsigned k = 0; txt[k]; k++)
                if ((unsigned char)txt[k] < 0x20 || (unsigned char)txt[k] > 0x7e)
                    txt[k] = '?';
            LOG(s, "agxfw fwlog @%u ms role %u log %u slot %u seq %u: %s\n", (unsigned)ms, role, i >> 8, i & 0xff, (unsigned)seq, txt);
            nl++;
        }
        if (ms == 0)
            LOG(s, "agxfw fwlog role %u: baseline next seq %u %u %u %u %u %u %u %u %u\n", role, (unsigned)top[0], (unsigned)top[1], (unsigned)top[2], (unsigned)top[3],
                (unsigned)top[4], (unsigned)top[5], (unsigned)top[6], (unsigned)top[7], (unsigned)top[8]);
        memcpy(rec_lognext[role], top, sizeof top);
    }
}
#else
#define rec_probe(s, when) ((void)0)
#define rw_sample(s, w, ms, all) ((void)0)
#define rec_fwlog(s, role, ms) ((void)0)
#endif /* AGX_DIAG */

/* the monitor's side of agx_gpu_recover: every log line and AGX_DIAG watch of the old agx_fwboot_recover, at the place the core reports it */
struct rec_ctx {
    struct agx_fwboot *s;
#if AGX_DIAG
    struct rec_watch w;
#endif
};

static void rec_wait_begin(void *ctx)
{
    ((struct rec_ctx *)ctx)->s->pw_logs = 0;
}

static void rec_pw_step(void *ctx, uint32_t i)
{
    pw_sample(((struct rec_ctx *)ctx)->s, i);
}

static void rec_event(void *ctx, enum agx_gpu_rec_ev ev, uint32_t a)
{
    struct rec_ctx *c = ctx;
    struct agx_fwboot *s = c->s;

    switch (ev) {
    case AGX_GPU_REC_EV_BEFORE:
        rec_log(s, "before");
        rec_probe(s, "before");
        break;
    case AGX_GPU_REC_EV_REFUSED:
        LOG(s, "agxfw recover: refused: the handshake state is not 0\n");
        break;
    case AGX_GPU_REC_EV_SELF:
        LOG(s, "agxfw recover: the firmware already stopped itself (state 1, count %u): acking\n", (unsigned)rec_cnt(s));
        break;
    case AGX_GPU_REC_EV_LEVEL3: { /* experiment: give the two candidate NULL pointers (hw+0x5a0, F1 global 0x102ca8) a scratch target inside the power block */
        volatile uint64_t *hw = (volatile uint64_t *)((uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW]);
        uint64_t scratch = s->g.fw.res[AGX_FWRES_T1].fwva + s->g.fw.t1_off[AGX_FWINIT_T1_HW] + 0x7000;
        volatile uint64_t *d1 = s->g.fw1.dev.asc_started ? (volatile uint64_t *)stat_map(s, "fw1-data", FW1_PA(0x100000), 0x4000) : NULL;

        hw[0x5a0 / 8] = scratch;
        agx_dcache_clean(&s->os.os, (const void *)(hw + 0x5a0 / 8), 8);
        if (d1 != NULL)
            d1[(0x102ca8 - 0x100000) / 8] = scratch;
        LOG(s, "agxfw recover: level %u: hw+0x5a0 and F1 0x102ca8 set to 0x%llx (power block + 0x7000)\n", (unsigned)a, (unsigned long long)scratch);
        break;
    }
    case AGX_GPU_REC_EV_STOP_NOT_SENT:
        LOG(s, "agxfw recover: stop word not sent: %d\n", (int)a);
        break;
    case AGX_GPU_REC_EV_STOP_TIMEOUT:
        rec_log(s, "TIMEOUT waiting for the firmware stop");
        LOG(s, "agxfw recover: no stop after %u ms\n", (unsigned)a);
        break;
    case AGX_GPU_REC_EV_STOPPED:
        LOG(s, "agxfw recover: firmware stopped after %u ms\n", (unsigned)a);
        rec_probe(s, "stopped");
        break;
    case AGX_GPU_REC_EV_WATCH_OPEN:
#if AGX_DIAG
        c->w = (struct rec_watch){0};
        c->w.fw0 = stat_map(s, "fw0-data", FW0_PA(0x108000), 0x2000);
        c->w.fw1 = s->g.fw1.dev.asc_started ? stat_map(s, "fw1-data", FW1_PA(0x100000), 0x4000) : NULL;
#endif
        rw_sample(s, &c->w, 0, 1);
        rec_fwlog(s, 0, 0);
        rec_fwlog(s, 1, 0);
        break;
    case AGX_GPU_REC_EV_WATCH_STEP:
        rw_sample(s, &c->w, a, 0);
        if (a >= 100 && a % 100 == 0) {
            rec_fwlog(s, 0, a);
            rec_fwlog(s, 1, a);
        }
        break;
    case AGX_GPU_REC_EV_WATCH_END:
        rw_sample(s, &c->w, a, 0);
        rec_fwlog(s, 0, a);
        rec_fwlog(s, 1, a);
        break;
    case AGX_GPU_REC_EV_RESET_TIMEOUT:
        rec_log(s, "TIMEOUT waiting for the firmware reset");
        agx_fwboot_crashlog(s); /* GFX1 offered its crashlog again 1 ms after the ack (recover-13): print what it says */
        break;
    case AGX_GPU_REC_EV_RESET_DONE:
        LOG(s, "agxfw recover: firmware reset done after %u ms\n", (unsigned)a);
        break;
    case AGX_GPU_REC_EV_RECONFIGURED:
        ksm_hwstat(s, "reconfigured");
        break;
    case AGX_GPU_REC_EV_AFTER:
        rec_log(s, "after");
        break;
    case AGX_GPU_REC_EV_COMPLETE:
        LOG(s, "agxfw recover: level %u handshake COMPLETE\n", (unsigned)a);
        break;
    case AGX_GPU_REC_EV_RENDER_INVALID:
        LOG(s, "agxfw recover: render setup invalidated (doorbell words and queue registration): `agxfw render 3` before the next render\n");
        break;
    }
}

int agx_fwboot_recover(struct agx_fwboot *s, uint32_t level, uint32_t ms)
{
    struct rec_ctx c;
    struct agx_gpu_hooks h;

    if (s == NULL)
        return -1;
    c.s = s;
    h = (struct agx_gpu_hooks){rec_wait_begin, rec_pw_step, &s->drained, rec_event, &c};
    return agx_gpu_recover(&s->g, level, ms, &h);
}

static uint64_t dvfs_tick(struct agx_fwboot *s, const char *when); /* below, with the DVFS guard */
static void pwr_readout(struct agx_fwboot *s, const char *when);    /* below: GPU power state from DRAM only (gpu-power-report.md) */
#if AGX_DIAG
static void pwr_trace(struct agx_fwboot *s, uint32_t idx, uint64_t tk0, uint64_t tpre, uint32_t st_pre, uint32_t sub_pre);
static void trace_go(void *ctx);
static void util_readout(struct agx_fwboot *s, const char *when);
#else
#define util_readout(s, when) ((void)0)
#endif

/* M3C-23 `agxfw kern <first> [<count>]`: the table kernels first .. first + count - 1 (count 0 or past the end: to the end of the table), one job each on this boot, same
 * prerequisites as `nop 0x60400` (`agxfw boot 78`, a completed dmring). The index and name are logged BEFORE a job is sent, one verdict line per kernel, the first four wrong words of
 * a FAIL; a timeout or a type-4 fault ends the chain (no recovery exists yet) with the crashlog and the UAT fault words. Returns 0 when every job completed, 1 otherwise, -1 without a ready boot. */
static void log_uma(struct agx_fwboot *s, unsigned idx, const char *when)
{
    const volatile uint64_t *u = (const volatile uint64_t *)s->g.ksm.b[AGX_KSM_B_UMA].va;

    if (u)
        LOG(s, "agxfw kern %u uma %s: %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", idx, when, (unsigned long long)u[0], (unsigned long long)u[1], (unsigned long long)u[2],
            (unsigned long long)u[3], (unsigned long long)u[4], (unsigned long long)u[5], (unsigned long long)u[6], (unsigned long long)u[7]);
}

/* mem-pagelist-report.md: the UMA hardware view at a timeout. G+0x14000 = UMA descriptor table GPU VA, G+0x14010 = 0x1f (both written by GFX1 at init, F1:0x9c7c:1485-1514);
 * with flush (kern xp 24 | 1) the descriptor cache of slots 0 and 1 is flushed (PIO 0x14008 = slot << 8 | 1, as role 0 does, F0:0x1d184) and the two entries are read again:
 * a page cursor (word 1) that moves only after the flush means the hardware had pages out. Then the firmware event counters of both roles: an event the kext answers with a
 * devctl that we never answered (replies owed), heap requests (type 6) and the rest. */
static void log_mem(struct agx_fwboot *s, unsigned idx, const char *when, _Bool flush)
{
    agx_os *os = &s->os.os;
    uint64_t g = agx_gpu_regs_ok(&s->g) ? s->g.dev.gfx_base : 0; /* idle-off with the GPU off: no register reads */
    const volatile uint64_t *u = (const volatile uint64_t *)s->g.ksm.b[AGX_KSM_B_UMA].va;

    if (g)
        LOG(s, "agxfw kern %u umahw %s: 14000 %016llx 14010 %08x table %llx%s\n", idx, when, (unsigned long long)agx_rd64(os, g + 0x14000), (unsigned)agx_rd32(os, g + 0x14010),
            (unsigned long long)s->g.ksm.b[AGX_KSM_B_UMA].gpu, s->os.fault ? " (access fault)" : "");
    if (g && u && flush) {
        for (unsigned sl = 0; sl < 2; sl++)
            agx_wr32(os, g + 0x14008, sl << 8 | 1);
        (void)agx_rd32(os, g + 0x14010); /* read back: the posted writes have landed */
        for (unsigned sl = 0; sl < 2; sl++)
            LOG(s, "agxfw kern %u uma slot %u flushed: %016llx %016llx %016llx %016llx %016llx %016llx\n", idx, sl, (unsigned long long)u[sl * 8], (unsigned long long)u[sl * 8 + 1],
                (unsigned long long)u[sl * 8 + 2], (unsigned long long)u[sl * 8 + 4], (unsigned long long)u[sl * 8 + 5], (unsigned long long)u[sl * 8 + 7]);
    }
    LOG(s, "agxfw kern %u events %s: role 0 owed %u memreq %u other %u dropped %u faults %u | role 1 owed %u memreq %u other %u dropped %u faults %u\n", idx, when,
        (unsigned)s->g.fwr.replies_owed, (unsigned)s->g.fwr.memreqs, (unsigned)s->g.fwr.other, (unsigned)s->g.fwr.dropped_after_restart, (unsigned)s->g.fwr.faults,
        (unsigned)s->g.fwr1.replies_owed, (unsigned)s->g.fwr1.memreqs, (unsigned)s->g.fwr1.other, (unsigned)s->g.fwr1.dropped_after_restart, (unsigned)s->g.fwr1.faults);
#if AGX_GPUPH_LOG /* gate 23 (rt-fw-prep-report.md): the role-1 firmware's own perf-state residency (statistics type 0x19, 24 MHz ticks since the bind), a firmware-side witness of the DVFS ladder */
    for (unsigned k = 0; k < AGX_FWR_GPUPH_STATES; k++)
        if (s->g.fwr1.gpuph.ticks[k] || s->g.fwr1.gpuph.enter[k])
            LOG(s, "agxfw kern %u gpuph %s: state %u %s ticks %llu (%llu us) entered %u\n", idx, when, k, k ? "P" : "OFF", (unsigned long long)s->g.fwr1.gpuph.ticks[k],
                (unsigned long long)(s->g.fwr1.gpuph.ticks[k] / 24u), (unsigned)s->g.fwr1.gpuph.enter[k]);
    LOG(s, "agxfw kern %u gpuph %s: %u records (role 1), %u bad, now state %u\n", idx, when, (unsigned)s->g.fwr1.gpuph.n, (unsigned)s->g.fwr1.gpuph.bad, (unsigned)s->g.fwr1.gpuph.prev);
#endif
    if (s->g.fwr.memreqs || s->g.fwr1.memreqs)
        LOG(s, "agxfw kern %u newest type 6: role 0 %08x %08x %08x %08x %08x | role 1 %08x %08x %08x %08x %08x\n", idx, (unsigned)s->g.fwr.memreq[0], (unsigned)s->g.fwr.memreq[1],
            (unsigned)s->g.fwr.memreq[2], (unsigned)s->g.fwr.memreq[3], (unsigned)s->g.fwr.memreq[4], (unsigned)s->g.fwr1.memreq[0], (unsigned)s->g.fwr1.memreq[1], (unsigned)s->g.fwr1.memreq[2],
            (unsigned)s->g.fwr1.memreq[3], (unsigned)s->g.fwr1.memreq[4]);
}

#ifndef AGX_RT_DIAG
#define AGX_RT_DIAG 0
#endif
#if AGX_RT_DIAG
/* the analysis report: what a hung job is waiting for. Reads only, except the fault-bank selector d800 (restored), as rnd_log_te does. (1) the KSM slot masks role 0 samples
 * (G+0xc120 running, +0xc128 finished, F:0x1c504:158-159), the power request / acknowledge pair role 0 handshakes on (+0xc140 / +0xc148, F:0xe978:29-58) and the three
 * dynamic-power-gating user masks role 0 tests before it clears the unit requests 0x1738 / 0x17e0 / 0x17f0 (+0xc168 / +0xc178 / +0xc180, F:0xe978:64-73; 0x17e0 = the
 * ray-tracing unit's request, set by the job's register list). (2) the GPU interrupt words and every MMU fault bank (the plain fault line reads only the selected bank). */
static void log_rt_hang(struct agx_fwboot *s, unsigned idx)
{
    agx_os *os = &s->os.os;
    uint64_t g = agx_gpu_regs_ok(&s->g) ? s->g.dev.gfx_base : 0, sel0;
    unsigned nz = 0;

    if (!g)
        return;
    LOG(s, "agxfw kern %u rt ksm: c120 %llx c128 %llx c140 %llx c148 %llx c168 %llx c170 %llx c178 %llx c180 %llx%s\n", idx, (unsigned long long)agx_rd64(os, g + 0xc120),
        (unsigned long long)agx_rd64(os, g + 0xc128), (unsigned long long)agx_rd64(os, g + 0xc140), (unsigned long long)agx_rd64(os, g + 0xc148),
        (unsigned long long)agx_rd64(os, g + 0xc168), (unsigned long long)agx_rd64(os, g + 0xc170), (unsigned long long)agx_rd64(os, g + 0xc178),
        (unsigned long long)agx_rd64(os, g + 0xc180), s->os.fault ? " (access fault)" : "");
    sel0 = agx_rd64(os, g + 0xd800);
    LOG(s, "agxfw kern %u rt mmu: d800 %llx 10a00 %llx 10a08 %llx 10a10 %llx 10a18 %llx\n", idx, (unsigned long long)sel0, (unsigned long long)agx_rd64(os, g + 0x10a00),
        (unsigned long long)agx_rd64(os, g + 0x10a08), (unsigned long long)agx_rd64(os, g + 0x10a10), (unsigned long long)agx_rd64(os, g + 0x10a18));
    for (unsigned b = 0; b < 64; b++) {
        uint64_t f, a;

        agx_wr64(os, g + 0xd800, (uint64_t)(b >> 2 & 0xf) | (uint64_t)(b & 3) << 18);
        f = agx_rd64(os, g + 0xd8c0);
        a = agx_rd64(os, g + 0xd8c8);
        if (!f && !a)
            continue;
        nz++;
        LOG(s, "agxfw kern %u rt mmu bank src %u: d8c0 %llx d8c8 %llx (requestor 0x%x ctx %u va 0x%llx)\n", idx, b, (unsigned long long)f, (unsigned long long)a,
            (unsigned)(f >> 9) & 0xff, (unsigned)(f >> 17) & 0x3f, (unsigned long long)((a & 0x3ffffffffffULL) << 6));
    }
    agx_wr64(os, g + 0xd800, sel0);
    LOG(s, "agxfw kern %u rt mmu: %u of 64 banks hold a fault\n", idx, nz);
}
#endif

/* groups-hang-report.md: the core-enable mask GFX1 writes from the 0x2850 block +0x267c at power-up (F1:0x2a4e8: G+0xe01500 / +0xe01504 / +0xe01508, then +0xe01704 = 0 and
 * +0xe01780 low half 0xfe66) and the per-mGPU CDM core word F1:0x20ec0 programs once at init (G+0x1a800 = mGPU select, G+0x1a820 = 0x13e00 with bits 13:10 = cores - 1).
 * Reads only; logged at a timeout (GPU still powered, e71c = 1) and with kern xp 14 before / after every job. */
static void log_cores(struct agx_fwboot *s, unsigned idx, const char *when)
{
    agx_os *os = &s->os.os;
    uint64_t g = s->g.dev.gfx_base;
    uint32_t v[7];

    if (!g)
        return;
    if (!agx_gpu_regs_ok(&s->g)) {
        LOG(s, "agxfw kern %u cores %s: GPU registers not read (idle-off, firmware reports the GPU off)\n", idx, when);
        return;
    }
    v[0] = agx_rd32(os, g + 0xe01500);
    v[1] = agx_rd32(os, g + 0xe01504);
    v[2] = agx_rd32(os, g + 0xe01508);
    v[3] = agx_rd32(os, g + 0xe01704);
    v[4] = agx_rd32(os, g + 0xe01780);
    v[5] = agx_rd32(os, g + 0x1a800);
    v[6] = agx_rd32(os, g + 0x1a820);
    LOG(s, "agxfw kern %u cores %s: e01500 %08x e01504 %08x e01508 %08x e01704 %08x e01780 %08x | 1a800 %08x 1a820 %08x | d10000 %08x d10010 %08x%s\n", idx, when,
        (unsigned)v[0], (unsigned)v[1], (unsigned)v[2], (unsigned)v[3], (unsigned)v[4], (unsigned)v[5], (unsigned)v[6], (unsigned)agx_rd32(os, g + 0xd10000),
        (unsigned)agx_rd32(os, g + 0xd10010), s->os.fault ? " (access fault)" : "");
}

/* the monitor's counter (the bodies are agx_os_el2_cnt_now / _cnt_freq, the same functions as the agx_os now_ticks / tick_hz hooks; host tests: agx_test_cnt_hook).
 * Merge of a feature branch: its render 19 / recovery timing code calls these without an agx_os at hand. */
static inline uint64_t cnt_now(void) { return agx_os_el2_cnt_now(); }
static inline uint64_t cnt_freq(void) { return agx_os_el2_cnt_freq(); }

static _Bool never_done(struct agx_gpu *g)
{
    (void)g;
    return 0;
}

int agx_fwboot_rtq_load(struct agx_fwboot *s, uint32_t idx)
{
    const struct agx_q4_row *row = agx_q4_row(idx);
    char path[64], crct[16];
    uint64_t size = 0, csize = 0;
    uint32_t want = 0, got;
    struct agx_rtq *q;
    const char *why = NULL;
    int rc;

    if (row == NULL)
        return 1;
    agx_q4_install(idx, NULL); /* whatever was loaded for this id is gone from here on */
    if (s->rtq_id == idx)
        s->rtq_id = 0;
    agx_rtq_path(row->file, ".crc", path, sizeof path);
    rc = agx_rplfile_size(path, &csize);
    if (rc == -2) {
        LOG(s, "agxfw kern %u %s: no stick volume mounted by the USB host stack (carrier plugged into the M5? `usb2` state), nothing read\n", (unsigned)idx, row->name);
        return 1;
    }
    if (rc != 0 || csize < 8 || csize > sizeof crct) {
        LOG(s, "agxfw kern %u %s: %s missing or not 8..%u bytes (the sidecar is mandatory: tools/agx3asm/agxrtq-stage.sh writes it), nothing read\n", (unsigned)idx, row->name, path, (unsigned)sizeof crct);
        return 1;
    }
    if (agx_rplfile_read(path, 0, crct, (uint32_t)csize) != (int)csize || agx_rtq_parse_crc(crct, (size_t)csize, &want) != 0) {
        LOG(s, "agxfw kern %u %s: %s unreadable or not 8 hex digits\n", (unsigned)idx, row->name, path);
        return 1;
    }
    agx_rtq_path(row->file, ".rtq", path, sizeof path);
    rc = agx_rplfile_size(path, &size);
    if (rc != 0 || size < 0x140 || size > AGX_RTQ_MAX) {
        LOG(s, "agxfw kern %u %s: %s: %s (limit %u bytes), nothing read\n", (unsigned)idx, row->name, path, rc != 0 ? "no such file" : "size out of range", (unsigned)AGX_RTQ_MAX);
        return 1;
    }
    if (s->rtq_buf == NULL) {
        uint64_t pa;

        s->rtq_buf = agx_alloc_coherent(&s->os.os, AGX_RTQ_MAX + AGX_RTQ_WORK, 0x4000, &pa);
        if (s->rtq_buf == NULL) {
            LOG(s, "agxfw kern %u %s: the EL2 pool has no room for the %u-byte load buffer (pool used %llu high %llu of %llu)\n", (unsigned)idx, row->name, (unsigned)(AGX_RTQ_MAX + AGX_RTQ_WORK),
                (unsigned long long)s->os.pool_used, (unsigned long long)s->os.pool_high, (unsigned long long)s->os.pool_bytes);
            return 1;
        }
    }
    for (uint64_t off = 0; off < size; off += 0x100000u) {
        uint32_t n = size - off < 0x100000u ? (uint32_t)(size - off) : 0x100000u;

        if (agx_rplfile_read(path, off, (uint8_t *)s->rtq_buf + off, n) != (int)n) {
            LOG(s, "agxfw kern %u %s: %s: short read at %llu\n", (unsigned)idx, row->name, path, (unsigned long long)off);
            return 1;
        }
    }
    got = agx_rtq_crc32(0, s->rtq_buf, (size_t)size);
    if (got != want) {
        LOG(s, "agxfw kern %u %s: %s REFUSED (crc): %llu bytes, crc 0x%08x, sidecar 0x%08x\n", (unsigned)idx, row->name, path, (unsigned long long)size, got, want);
        return 1;
    }
    q = agx_rtq_open(s->rtq_buf, (size_t)size, (uint8_t *)s->rtq_buf + AGX_RTQ_MAX, AGX_RTQ_WORK, row->name, &why);
    if (q == NULL) {
        LOG(s, "agxfw kern %u %s: %s REFUSED (%s): not an AGXRTQ01 container of this build\n", (unsigned)idx, row->name, path, why);
        return 1;
    }
    if (q->scene != row->scene || q->variant != row->variant || q->api_size != row->api_size) {
        LOG(s, "agxfw kern %u %s: %s REFUSED (wrong scene): the container is scene %u variant %u structure size %u, the table row wants scene %u variant %u size %u\n", (unsigned)idx, row->name, path,
            (unsigned)q->scene, (unsigned)q->variant, (unsigned)q->api_size, (unsigned)row->scene, (unsigned)row->variant, (unsigned)row->api_size);
        return 1;
    }
    agx_q4_install(idx, &q->ent);
    s->rtq_id = idx;
    LOG(s, "agxfw kern %u %s: %s read: %llu bytes, crc 0x%08x matches the sidecar%s\n", (unsigned)idx, row->name, path, (unsigned long long)size, got,
        size == row->file_len && got == row->file_crc ? "" : " (note: not the file this table was generated with)");
    return 0;
}

/* S6b: the monitor's side of agx_gpu_compute_run. The core owns send, wait, drain, recovery and the single resend; everything the old kern_run printed or measured
 * around them is in these hooks (same text, same order, same measurements), over this struct on kern_run's stack. */
struct kern_ctx {
    struct agx_fwboot *s;
    uint32_t first, ms, gap_ms, xp, grp, mem;
    _Bool cores_log, fakehang;
    unsigned idx, kidx;
    const struct agx_ktab_ent *e;
    unsigned ran, hung, real;
    uint32_t t, pst0, pst1;
    uint64_t tk0, tk1, el_us;
#if AGX_DIAG
    uint64_t tpre;
    uint32_t st_pre, sub_pre;
#endif
    struct rec_ctx rec;
};

static void kern_wait_begin(void *ctx)
{
    ((struct agx_fwboot *)ctx)->pw_logs = 0;
}

/* before every send (the first and the resend after a recovery): the knobs, the gap, the log lines, the debug NOP of xp 8; nonzero = stop the chain */
static int kern_before_send(void *vc, uint32_t attempt)
{
    struct kern_ctx *c = vc;
    struct agx_fwboot *s = c->s;
    const unsigned idx = c->idx, first = c->first;
    const uint32_t xp = c->xp, grp = c->grp, mem = c->mem, gap_ms = c->gap_ms, ms = c->ms;
    const _Bool cores_log = c->cores_log;
    const struct agx_ktab_ent *e = c->e;
    uint32_t ev;
    agx_status st;

    (void)attempt;
    ev = 0;
        s->g.ksm.cl_grp = grp & (AGX_TAB_TAIL | AGX_TAB_CLS);
        if (mem)
            s->g.ksm.cl_uma = (mem & 4) ? 0xffffffffu : 0;
        s->g.ksm.cl_rpv = xp >= 24 && xp < 56 ? xp - 24 : 0; /* replay variant mask (AGX_RPV_*), see agx_chan.h */
        if (xp == 1 && idx == first)
            s->g.ksm.cl_count = 100; /* experiment: notifier id starts at 100 */
        s->g.ksm.cl_fast = xp == 3 && idx > first;
        s->g.ksm.cl_jobid = xp == 7 ? 0x1111u : 0;
        s->g.ksm.cl_nbank = xp == 9 ? 1u + (idx % 40) : 0;
        if (xp == 2)
            s->g.ksm.cl_count = 0; /* experiment: notifier id constant 0 */
        if (gap_ms && idx > first)
            (void)pump(s, gap_ms, never_done, &ev);
        if (xp == 5 || xp == 6) { /* experiment: the pool ring pointers back to 0 (5) or to 0x100 (6) before every job */
            volatile uint64_t *u = (volatile uint64_t *)s->g.ksm.b[AGX_KSM_B_UMA].va;

            for (unsigned sl = 0; sl < 2; sl++)
                u[sl * 8 + 1] = xp == 5 ? 0 : 0x0000010000000100ull;
        }
        if (xp == 4 || xp == 5 || xp == 6 || (mem & 2))
            log_uma(s, idx, "before");
        if (mem & 2)
            log_mem(s, idx, "before", 0);
        if (cores_log) /* groups-hang-report.md: core-enable registers around every job (count | 14 << 26) */
            log_cores(s, idx, "before");
        if (xp == 4) {
            log_dm(s, "before job");
            LOG(s, "agxfw kern %u ts %llu cl_count %u\n", idx, (unsigned long long)s->g.ksm.ts, (unsigned)s->g.ksm.cl_count);
        }
        LOG(s, "agxfw kern %u %s: sending (MC opcode %u, %u shader bytes%s%s%s)\n", idx, e->name, (unsigned)e->opcode, (unsigned)e->len, e->cfg && (e->cfg->rp || e->cfg->rp2) ? ", macOS replay" : "",
            (grp & AGX_TAB_TAIL) ? ", tail" : "", (grp & AGX_TAB_CLS) ? ", class" : "");
        if (s->g.ksm.cl_rpv)
            LOG(s, "agxfw kern %u %s: replay variant 0x%x\n", idx, e->name, (unsigned)s->g.ksm.cl_rpv);
        if (xp == 8 && ((s->g.ksm.ts & 7) == 5 || (s->g.ksm.ts & 7) == 6)) { /* experiment: a NOP job takes the queue timestamps 5 and 6 (mod 8) */
            uint32_t evn = 0;

            (void)agx_gpu_next_stamp(&s->g);
            st = agx_ksm_nop_send(&s->g.dev, &s->g.ksm, s->g.nop_v);
            (void)pump(s, ms, agx_gpu_nop_done, &evn);
            LOG(s, "agxfw kern %u: nop at ts %u: %s\n", idx, (unsigned)s->g.ksm.ts - 1, st == AGX_OK && agx_gpu_nop_done(&s->g) ? "done" : "NOT done");
            if (st != AGX_OK || !agx_gpu_nop_done(&s->g))
                return 1;
        }
        s->g.ksm.cl_code = xp == 10 ? 0x4000u + 0x100u * (idx % 60) : 0; /* xp 10: own shader and state-block VA per job (M3C-24: tested, the chain hangs stay) */
        s->g.ksm.cl_usc = xp == 10 ? 0x8000u + 0x100u * (idx % 60) : 0;
#if AGX_DIAG
        c->tpre = 0;
        if (s->pwr_trace_ms && s->g.fw.res[AGX_FWRES_T1].va != NULL) { /* wake trace: state before the send, then the doorbell hook */
            const uint8_t *pb = (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW];

            util_readout(s, "kick");
            agx_dcache_clean(&s->os.os, pb, 0x40);
            c->st_pre = agx_dvfs_get32(pb, AGX_DVFS_PB_CUR);
            c->sub_pre = agx_dvfs_get32(pb, AGX_DVFS_PB_DUTY);
            c->tpre = agx_now_ticks(&s->os.os);
            s->trc_go = 0;
            s->trc_go_st = s->trc_go_sub = 0;
            s->g.ksm.go_hook = trace_go;
            s->g.ksm.go_ctx = s;
        }
#endif
    return 0;
}

static void kern_after_send(void *vc)
{
    struct kern_ctx *c = vc;
    struct agx_fwboot *s = c->s;
    const unsigned idx = c->idx;

    if (c->fakehang && idx == c->first) {
        LOG(s, "agxfw kern %u %s: debug hang: the host waits for a stamp the job never writes\n", idx, c->e->name);
        s->g.nop_v += 0x1000;
    }
    c->tk0 = agx_now_ticks(&s->os.os);
    c->pst0 = s->g.fw.params.pwr_idle_off ? 0 : agx_rd32(&s->os.os, s->g.dev.gfx_base + 0xd4c004); /* idle-off: no GPU-window read (pw_sample) */
#if AGX_DIAG
    if (s->pwr_trace_ms && c->tpre) /* `agxfw dvfs 10 ms`: the wake trace of this job, sampled from the power block in DRAM */
        pwr_trace(s, idx, c->tk0, c->tpre, c->st_pre, c->sub_pre);
#endif
}

static void kern_after_wait(void *vc, uint32_t steps)
{
    struct kern_ctx *c = vc;
    struct agx_fwboot *s = c->s;
    const unsigned idx = c->idx;

    c->t = steps;
    c->tk1 = agx_now_ticks(&s->os.os);
    c->el_us = (c->tk1 - c->tk0) * 1000000ull / agx_tick_hz(&s->os.os);
    c->pst1 = s->g.fw.params.pwr_idle_off ? 0 : agx_rd32(&s->os.os, s->g.dev.gfx_base + 0xd4c004);
#if AGX_DIAG
    if (s->pwr_trace_ms)
        pwr_readout(s, "after job");
    if (s->pwr_trace_ms && c->tpre && s->trc_go && agx_gpu_nop_done(&s->g))
        LOG(s, "agxfw kern %u trace: doorbell -> job stamp seen by the poll %llu us (send start -> doorbell %llu us)\n", idx, (unsigned long long)((c->tk1 - s->trc_go_t) * 1000000ull / agx_tick_hz(&s->os.os)),
            (unsigned long long)((s->trc_go_t - c->tpre) * 1000000ull / agx_tick_hz(&s->os.os)));
#endif
    (void)idx;
}

static void kern_after_drain(void *vc, _Bool done, uint32_t steps, const uint32_t stamps[4])
{
    struct kern_ctx *c = vc;
    struct agx_fwboot *s = c->s;
    const unsigned idx = c->idx;
    const struct agx_ktab_ent *e = c->e;

    (void)stamps;
    c->ran++;
    if (done) /* gate 9: kick (stamp send was just before tk0) to the poll that saw the completion; the poll step is 1 ms plus ring work */
        LOG(s, "agxfw kern %u %s: elapsed %llu us (%u poll steps), perf_state %x -> %x\n", idx, e->name, (unsigned long long)c->el_us, (unsigned)steps, (unsigned)c->pst0, (unsigned)c->pst1);
}

/* no stamp after the wait: the diagnostics, before the core recovers */
static void kern_on_timeout(void *vc)
{
    struct kern_ctx *c = vc;
    struct agx_fwboot *s = c->s;
    const unsigned idx = c->idx, kidx = c->kidx;
    const uint32_t mem = c->mem;
    const struct agx_ktab_ent *e = c->e;
    const uint32_t t = c->t;
    struct agx_ktab_res r;

    (void)mem;

    LOG(s, "agxfw kern %u %s: TIMEOUT after %u ms (stamp 0x%08x, wanted 0x%08x), type-4 %u type-7 %u; chain stopped\n", idx, e->name, (unsigned)t,
        (unsigned)*ksm_w(s, AGX_KSM_B_STAMP, 4 * KQ), (unsigned)s->g.nop_v, (unsigned)s->g.fwr.faults, (unsigned)s->g.fwr.chan_errors);
    stat_uat_fault(s); /* open3d: which address did the unit want */
    if (s->g.ksm.rtb_va) {
        const volatile uint32_t *rb = (const volatile uint32_t *)s->g.ksm.rtb_va;
        unsigned nz = 0;

        for (size_t i = 0; i < s->g.ksm.rtb_bytes / 4; i++)
            nz += rb[i] != 0;
        LOG(s, "agxfw kern %u %s: RT buffer %u nonzero words of %u; first: %08x %08x %08x %08x %08x %08x %08x %08x\n", idx, e->name, nz, (unsigned)(s->g.ksm.rtb_bytes / 4),
            (unsigned)rb[0], (unsigned)rb[1], (unsigned)rb[2], (unsigned)rb[3], (unsigned)rb[4], (unsigned)rb[5], (unsigned)rb[6], (unsigned)rb[7]);
    }
    log_uma(s, idx, "timeout");
#if AGX_RT_DIAG /* the analysis report: the live page cursor (the hardware's descriptor cache flushed: head != tail = pages the hung job holds), the KSM / power masks, every fault bank */
    log_mem(s, idx, "timeout", 1);
    log_rt_hang(s, idx);
#else
    log_mem(s, idx, "timeout", mem & 1);
#endif
    log_cores(s, idx, "timeout");
    log_dm(s, "at timeout");
    if (s->g.fw.params.pwr_idle_off) { /* power-tails-report.md (B): did the queue's KSM block and the power state survive the wake */
        ksm_hwstat(s, "timeout");
        pwr_readout(s, "timeout");
    }
    if (s->g.fw.res[AGX_FWRES_T1].va != NULL)
        (void)dvfs_tick(s, "timeout"); /* is GFX1 still ticking, what did it log, is a mailbox full (dvfs-auto3-report.md Q2) */
    agx_fwboot_crashlog(s); /* both roles' crashlogs at the hang (gate 2b: is GFX1 dead?) */
    (void)agx_ktab_check(kidx, (const uint8_t *)ksm_w(s, AGX_KSM_B_OUT, 0), &r);
    LOG(s, "agxfw kern %u %s: at the timeout the out buffer has %u of %u words wrong, %u stray (stray %u = the job wrote nothing)\n", idx, e->name, (unsigned)r.bad, agx_ktab_nout(e), (unsigned)r.stray, agx_ktab_nout(e));
    for (unsigned i = 0; i < r.nfirst; i++)
        LOG(s, "agxfw kern %u %s: timeout wrong [%u] in 0x%08x got 0x%08x expected 0x%08x\n", idx, e->name, (unsigned)r.first_i[i], (unsigned)r.first[i][0], (unsigned)r.first[i][1], (unsigned)r.first[i][2]);
}

static void kern_on_recovered(void *vc, _Bool resend)
{
    struct kern_ctx *c = vc;
    struct agx_fwboot *s = c->s;

    LOG(s, "agxfw kern %u %s: TIMEOUT, GPU recovered, %s\n", c->idx, c->e->name, !resend ? "second hang of the same job: REAL HANG, chain continues" : "job sent once more");
    c->ran--; /* a hung kernel is neither PASS nor FAIL */
    c->hung++;
    if (!resend)
        c->real++;
}

static void kern_on_lost(void *vc)
{
    struct kern_ctx *c = vc;

    LOG(c->s, "agxfw kern %u %s: user context %u fault, GPU recovered, job lost; chain continues\n", c->idx, c->e->name, (unsigned)c->s->g.ctx_sel);
}


static int kern_run(struct agx_fwboot *s, uint32_t first, uint32_t count_arg, uint32_t ms)
{
    const uint32_t count = count_arg & 0x7ffffu, rep = count_arg & 0x80000u, gap_ms = (count_arg >> 20) & 0x3f, xp = count_arg >> 26; /* rep: run kernel `first` count times */ /* experiment knob (M3C-24): gap_ms of ring polling before every job after the first */
    const unsigned n = agx_ktab_end(first); /* one past the last index of first's range: the generated table, or the replay entries from AGX_RP_BASE */
    unsigned last, pass = 0;
    /* xp 16..23 (groups-capture-report.md): bit 0 = AGX_TAB_TAIL (the macOS cluster-helper call in the state block), bit 1 = AGX_TAB_CLS (LDSHDR size class from the real
     * kernel length), bit 2 = the core register lines around every job (as xp 14) */
    const uint32_t grp = (xp & ~7u) == 16 ? xp & 7u : 0;
    /* xp 24..31 (mem-pagelist-report.md): bit 0 = flush the UMA descriptor cache at a timeout before re-reading it, bit 1 = UMA descriptor and event lines before / after every
     * job, bit 2 = register 0x14028 (UMA pool slot) = -1, the value processComputeSetup kext starts every compute descriptor with (0 otherwise) */
    const uint32_t mem = (xp & ~7u) == 24 ? xp & 7u : 0;
    const _Bool cores_log = xp == 14 || (grp & 4);
    _Bool retried = 0; /* the job at idx was already sent once more after a recovery */
    struct kern_ctx c = {0};
    struct agx_gpu_hooks wait_h, rec_h;
    struct agx_gpu_compute_hooks ch;
    struct agx_gpu_compute_res res;
    const _Bool fakehang = xp == 11; /* xp 11 (count bit 26+11<<26) */ /* debug: the first job's completion is expected under a wrong stamp, so it "hangs" and the automatic recovery runs */
    if (s == NULL || !s->g.ready || !s->g.ksm_on)
        return -1;
    if (!s->g.dm_done) {
        LOG(s, "agxfw kern: refused: no completed dmring in this boot\n");
        return 1;
    }
    if (!s->g.ksm.gen_layout) {
        LOG(s, "agxfw kern: refused: needs the generated layout (`agxfw boot 78`)\n");
        return 1;
    }
    if (first >= AGX_Q4_BASE && first < AGX_Q4_BASE + AGX_Q4_COUNT) { /* Q4 ray-tracing replay: its data is a container on the stick, one id per command */
        if (rep || count != 1) {
            LOG(s, "agxfw kern: refused: ids %u..%u run one at a time (the container of one id is in the load buffer; count 1)\n", (unsigned)AGX_Q4_BASE, (unsigned)(AGX_Q4_BASE + AGX_Q4_COUNT - 1));
            return 1;
        }
        if (agx_fwboot_rtq_load(s, first) != 0)
            return 1;
    }
    if (agx_ktab_any(first) == NULL) {
        LOG(s, "agxfw kern: refused: first %u is not built (generated table 0..%u, replay %u..%u; AGX_KTAB_WIN)\n", (unsigned)first, agx_ktab_count() - 1, AGX_RP_BASE, AGX_RP_BASE + AGX_RP_COUNT - 1);
        return 1;
    }
    last = rep ? first + count : count == 0 || count > n - first ? n : first + count;
    LOG(s, "agxfw kern: %u kernels from %u to %u of %u\n", last - first, (unsigned)first, last - 1, n);
    if (agx_gpu_hw_config_once(&s->g))
        ksm_hwstat(s, "configured");

    c.s = s;
    c.first = first;
    c.ms = ms;
    c.gap_ms = gap_ms;
    c.xp = xp;
    c.grp = grp;
    c.mem = mem;
    c.cores_log = cores_log;
    c.fakehang = fakehang;
    c.rec.s = s;
    wait_h = (struct agx_gpu_hooks){kern_wait_begin, pw_step, &s->drained, NULL, s};
    rec_h = (struct agx_gpu_hooks){rec_wait_begin, rec_pw_step, &s->drained, rec_event, &c.rec};
    ch = (struct agx_gpu_compute_hooks){&wait_h, &rec_h, kern_before_send, kern_after_send, kern_after_wait, kern_after_drain, kern_on_timeout, kern_on_recovered, kern_on_lost, &c};
    for (unsigned idx = first; idx < last; idx++) {
        const unsigned kidx = rep ? first : idx;
        const struct agx_ktab_ent *e = agx_ktab_any(kidx);
        struct agx_ktab_res r;

        if (e == NULL) {
            LOG(s, "agxfw kern %u: not built, skipped\n", idx);
            continue;
        }
        c.idx = idx;
        c.kidx = kidx;
        c.e = e;
        switch (agx_gpu_compute_run(&s->g, kidx, ms, &ch, &retried, &res)) {
        case AGX_GPU_JOB_ABANDONED:
        case AGX_GPU_JOB_HUNG:
            return ksm_end(s, 0);
        case AGX_GPU_JOB_NOT_SENT:
            LOG(s, "agxfw kern %u %s: not sent: %d; chain stopped\n", idx, e->name, (int)res.send_st);
            return ksm_end(s, 0);
        case AGX_GPU_JOB_HUNG_REAL:
        case AGX_GPU_JOB_LOST:
            continue;
        case AGX_GPU_JOB_DONE:
            break;
        }
        if (res.faulted) {
            LOG(s, "agxfw kern %u %s: UAT fault: role 0 type-4 %u (%08x %08x %08x %08x), role 1 type-4 %u (%08x %08x %08x %08x); chain stopped\n", idx, e->name,
                (unsigned)s->g.fwr.faults, (unsigned)s->g.fwr.last_fault[0], (unsigned)s->g.fwr.last_fault[1], (unsigned)s->g.fwr.last_fault[2], (unsigned)s->g.fwr.last_fault[3],
                (unsigned)s->g.fwr1.faults, (unsigned)s->g.fwr1.last_fault[0], (unsigned)s->g.fwr1.last_fault[1], (unsigned)s->g.fwr1.last_fault[2], (unsigned)s->g.fwr1.last_fault[3]);
            return ksm_end(s, 0);
        }
        if (xp >= 4 && (xp < 16 || (mem & 2)))
            log_uma(s, idx, "after");
        if (mem & 2)
            log_mem(s, idx, "after", 0);
        if (cores_log)
            log_cores(s, idx, "after");
        if (xp == 4)
            log_dm(s, "after job");
        (void)agx_ktab_check(kidx, (const uint8_t *)ksm_w(s, AGX_KSM_B_OUT, 0), &r);
        if (e->fk)
            LOG(s, "agxfw kern %u %s: %u of %u words wrong, %u stray, ulp1 %u maxulp %u nanx %u, elapsed %llu us: %s\n", idx, e->name, (unsigned)r.bad, agx_ktab_nout(e), (unsigned)r.stray, (unsigned)r.ulp1,
                (unsigned)r.maxulp, (unsigned)r.nanx, (unsigned long long)c.el_us, r.bad == 0 && r.stray == 0 ? "PASS" : "FAIL");
        else
            LOG(s, "agxfw kern %u %s: %u of %u words wrong, %u stray, elapsed %llu us: %s\n", idx, e->name, (unsigned)r.bad, agx_ktab_nout(e), (unsigned)r.stray, (unsigned long long)c.el_us, r.bad == 0 && r.stray == 0 ? "PASS" : "FAIL");
        for (unsigned i = 0; i < r.nfirst && (r.bad || r.stray); i++)
            LOG(s, "agxfw kern %u %s: wrong [%u] in 0x%08x got 0x%08x expected 0x%08x\n", idx, e->name, (unsigned)r.first_i[i], (unsigned)r.first[i][0], (unsigned)r.first[i][1],
                (unsigned)r.first[i][2]);
        pass += r.bad == 0 && r.stray == 0;
    }
    s->kern_ran = c.ran;
    s->kern_pass = pass;
    LOG(s, "agxfw kern: %u kernels run, %u PASS, %u FAIL, %u hung and recovered (%u real: hung again on the retry), chain complete\n", c.ran, pass, c.ran - pass, c.hung, c.real);
    if (c.ran) {
        agx_wake_reset_busy(&s->g.wr);
        wake_reset_after(s);
    }
    return 0;
}

/* role 0's rings (the count the callers report) and, when bound, role 1's (entries logged by agx_fwring, counted in fwr1) */


/* ---- gate 7: user contexts with their own tables ---- */
int agx_fwboot_ctxcfg(struct agx_fwboot *s, uint32_t spec)
{
    const uint32_t id = spec & 0xff, inv = (spec >> 8) & 7, mirror = (spec >> 12) & 15, flags = (spec >> 20) & 15;
    const _Bool no_out = (spec >> 16) & 1;
    agx_status st;
    uint64_t rec[2];

    if (s == NULL || !s->g.ready || !s->g.ksm_on)
        return -1;
    if (id == 0) {
        agx_gpu_ctx_select(&s->g, 0);
        LOG(s, "agxfw ctx: context 0 selected (default)\n");
        return 0;
    }
    if (!agx_gpu_ctx_usable(&s->g, id)) {
        LOG(s, "agxfw ctx: refused: id %u (1..3) or no generated layout (`agxfw boot 78`)\n", (unsigned)id);
        return 1;
    }
    if (!agx_gpu_ctx_ready(&s->g, id)) {
        st = agx_gpu_ctx_create(&s->g, id, mirror, no_out);
        LOG(s, "agxfw ctx %u: own tables, mirror %u, OUT %s: status %d\n", (unsigned)id, (unsigned)mirror, no_out ? "UNMAPPED" : "mapped to a private buffer", (int)st);
        if (st != AGX_OK)
            return 1;
        st = agx_gpu_ctx_install(&s->g, id, inv, flags, rec);
        LOG(s, "agxfw ctx %u: TTBAT record 0x%016llx 0x%016llx, install (invalidate %u, flags 0x%x): status %d\n", (unsigned)id, (unsigned long long)rec[0],
            (unsigned long long)rec[1], (unsigned)inv, (unsigned)flags, (int)st);
        if (st != AGX_OK)
            return 1;
    } else
        LOG(s, "agxfw ctx %u: exists in this boot (own tables kept)\n", (unsigned)id);
    agx_gpu_ctx_select(&s->g, id);
    LOG(s, "agxfw ctx: context %u selected for `agxfw kern`\n", (unsigned)id);
    return 0;
}

/* isolation evidence: per context the number of nonzero words in its OUT buffer and its first two words */
static void log_outs(struct agx_fwboot *s)
{
    for (unsigned id = 0; id <= AGX_FWBOOT_UCTX_N; id++) {
        const volatile uint32_t *o = id == 0 ? (const volatile uint32_t *)s->g.ksm.b[AGX_KSM_B_OUT].va : (const volatile uint32_t *)s->g.uctx[id - 1].out_va;
        unsigned nz = 0;

        if (o == NULL || (id != 0 && !s->g.uctx[id - 1].ready))
            continue;
        for (unsigned i = 0; i < 0x8000u; i++)
            nz += o[i] != 0;
        LOG(s, "agxfw ctx %u out buffer: %u nonzero words of 32768, [0] 0x%08x [1] 0x%08x\n", id, nz, (unsigned)o[0], (unsigned)o[1]);
    }
}

/* agx_dvfs.h: the words GFX1's DVFS controller reads, from the host's copy (cleaned and invalidated first: GFX1 writes the power block) */
static uint8_t *dvfs_pb(struct agx_fwboot *s)
{
    return agx_gpu_dvfs_pb(&s->g); /* S10: core/agx_gpu_job.c */
}

static uint8_t *dvfs_cfg(struct agx_fwboot *s)
{
    return agx_gpu_dvfs_cfg(&s->g);
}

/* Later-wake demand reset (agx_dvfs.h; wake-cost-report.md section 5). Called when a `kern` chain is complete: the busy job(s) ran; the wait for the park and the
 * reset are agx_gpu_wake_reset_after (core/agx_gpu_job.c, S10); the lines below are what this monitor prints from its result. The trace of `dvfs 10` is not part of it. */
static void wr_job_waited(void *ctx, const struct agx_gpu_wr_res *r)
{
    struct agx_fwboot *s = ctx;

    LOG(s, "agxfw wake-reset: mode 1 (job): parked after %u ms, PB+0xbd4 %u base %u; kern %u %s after %u ms\n", (unsigned)r->waited, (unsigned)r->demand, (unsigned)r->base, r->kidx,
        r->done ? "done" : "NOT done", (unsigned)r->t);
}

static void wake_reset_after(struct agx_fwboot *s)
{
    struct agx_gpu_hooks wait_h = {kern_wait_begin, pw_step, &s->drained, NULL, s};
    struct agx_gpu_wr_hooks h = {&wait_h, wr_job_waited, s};
    struct agx_gpu_wr_res r;

    agx_gpu_wake_reset_after(&s->g, &h, &r);
    switch (r.outcome) {
    case AGX_WR_SKIP:
        break;
    case AGX_WR_NOT_PARKED:
        LOG(s, "agxfw wake-reset: mode %u: not parked after %u ms (demand %u base %u): nothing done\n", (unsigned)s->g.wr.mode, (unsigned)r.waited, (unsigned)r.demand, (unsigned)r.base);
        break;
    case AGX_WR_NOTHING:
        LOG(s, "agxfw wake-reset: mode %u: demand %u base %u after %u ms: nothing to do\n", (unsigned)s->g.wr.mode, (unsigned)r.demand, (unsigned)r.base, (unsigned)r.waited);
        break;
    case AGX_WR_WORD:
        LOG(s, "agxfw wake-reset: mode 2 (word): parked after %u ms, PB+0xbd4 %u -> %u (read back %u); GPU stays off\n", (unsigned)r.waited, (unsigned)r.demand, (unsigned)r.base,
            (unsigned)r.readback);
        break;
    case AGX_WR_NO_KERN:
        LOG(s, "agxfw wake-reset: mode 1: no short kernel built (%u, %u): nothing done\n", AGX_WAKE_RESET_KERN, AGX_WAKE_RESET_KERN_FALLBACK);
        break;
    case AGX_WR_JOB_NOT_SENT:
        LOG(s, "agxfw wake-reset: mode 1: job kern %u not sent: %d\n", r.kidx, (int)r.st);
        break;
    case AGX_WR_JOB_NOT_DONE: /* its line was printed by wr_job_waited */
        break;
    case AGX_WR_JOB_DONE:
        LOG(s, "agxfw wake-reset: parked again after the job: %s (%u ms), PB+0xbd4 now %u\n", r.parked_again ? "yes" : "NO", (unsigned)r.waited2, (unsigned)r.demand_now);
        break;
    }
}

#if AGX_DIAG
/* power-tails-report.md, read only, DRAM only: the requester-0 controller (F1:0x11950) with its utilisation input, its output and demand,
 * the 0x2850 utilisation-server word +0x27e8 and the perf-percent table +0x1a24 entries the mapping reads (base, base + 1, top - 1, top). */
static void util_readout(struct agx_fwboot *s, const char *when)
{
    const uint8_t *pb, *b0;
    uint32_t T[16], top;

    if (s->g.fw.res[AGX_FWRES_T1].va == NULL)
        return;
    pb = (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW];
    b0 = (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[0];
    agx_dcache_clean(&s->os.os, pb + 0xb80, 0x60);
    agx_dcache_clean(&s->os.os, pb + AGX_DVFS_PB_UTIL_IN, 4);
    agx_dcache_clean(&s->os.os, b0 + AGX_DVFS_BLK0_PERF_PCT, 0x40);
    agx_dcache_clean(&s->os.os, b0 + AGX_DVFS_BLK0_UTIL_EN, 4);
    for (unsigned i = 0; i < 16; i++)
        T[i] = agx_dvfs_get32(b0, AGX_DVFS_BLK0_PERF_PCT + 4 * i);
    top = agx_dvfs_get32(b0, 0x10e0);
    LOG(s, "agxfw dvfs util %s: in %u filt %u.%02u err %08x integ %u.%02u out %u.%02u (pct of top x100 %u) demand %u tgt %u | srv %u | table T1 %08x T2 %08x T%u %08x T%u %08x -> %s\n",
        when, (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_IN), (unsigned)(agx_dvfs_f32_to_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_FILT)) / 100),
        (unsigned)(agx_dvfs_f32_to_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_FILT)) % 100), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_ERR),
        (unsigned)(agx_dvfs_f32_to_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_INTEG)) / 100), (unsigned)(agx_dvfs_f32_to_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_INTEG)) % 100),
        (unsigned)(agx_dvfs_f32_to_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_OUT)) / 100), (unsigned)(agx_dvfs_f32_to_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_OUT)) % 100),
        (unsigned)agx_dvfs_f32_to_c(agx_dvfs_get32(pb, 0xb7c)) ? (unsigned)((uint64_t)agx_dvfs_f32_to_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_OUT)) * 10000u / agx_dvfs_f32_to_c(agx_dvfs_get32(pb, 0xb7c))) : 0u,
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_PERF_REQ), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_TGT), (unsigned)agx_dvfs_get32(b0, AGX_DVFS_BLK0_UTIL_EN),
        (unsigned)T[1], (unsigned)T[2], top >= 1 && top <= 15 ? (unsigned)(top - 1) : 0u, top >= 1 && top <= 15 ? (unsigned)T[top - 1] : 0u,
        top <= 15 ? (unsigned)top : 0u, top <= 15 ? (unsigned)T[top] : 0u,
        top < 1 || top > 15 ? "no state count (+512)" : T[top] == 0 ? "table EMPTY: no-load demand = 1200, top unreachable (boot +0x10000000)"
        : agx_dvfs_get32(b0, AGX_DVFS_BLK0_UTIL_EN) == 0 ? "table set, utilisation server off: demand stays at the base (boot +0x20000000)" : "table set, utilisation server on");
}

#endif /* AGX_DIAG */

/* gpu-power-report.md, read only, DRAM only (no GPU register): PB+0x38 = the state GFX1 set (0 = off), PB+0x10 power sub-state
 * (F1:0x10748 / 0x110dc: 4 = idle-off taken, 2 / 5 early wake), PB+0x122dc idle-off timer state, residency s0 (off, cumulative; s1.. are
 * zeroed every sample, agx_dvfs.h), config +0x30 / +0x34 / +0x9c0 / +0x9c4 / +0x9c8, the 0x2850 +0xfc0 and role 0's e730+0xe71c. The
 * power block is GFX1-cached: what the AP sees is as of GFX1's last clean (every tick, F1:0x2bb74:1961). */
static void pwr_readout(struct agx_fwboot *s, const char *when)
{
    const uint8_t *pb, *c, *e730;
    uint32_t e71c = 0;

    if (s->g.fw.res[AGX_FWRES_T1].va == NULL || s->g.fw.res[AGX_FWRES_CFG].va == NULL)
        return;
    pb = dvfs_pb(s);
    c = dvfs_cfg(s);
    if (s->g.fw.res[AGX_FWRES_T2].va != NULL) {
        e730 = (const uint8_t *)s->g.fw.res[AGX_FWRES_T2].va + s->g.fw.t2_off[AGX_FWINIT_T2_E730];
        agx_dcache_clean(&s->os.os, e730 + 0xe700, 0x40);
        memcpy(&e71c, e730 + 0xe71c, 4);
    }
    LOG(s, "agxfw pwr %s: cur %u sub %u idle_tmr %u off_s0 %u res_t %x res_en %u e71c %u | cfg pwrmgt %u smart %u idle_ms %u fender_ms %u wake_ms %u | idle-off %s\n",
        when, (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_CUR), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_DUTY), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_IDLE_TMR),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES_T), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES_EN), (unsigned)e71c,
        (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_PWRMGT), (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_SMART_IDLE), (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_IDLE_OFF_MS),
        (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_FENDER_OFF_MS), (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_EARLY_WAKE_MS), s->g.fw.params.pwr_idle_off ? "ON" : "off");
}

#if AGX_DIAG
/* `agxfw dvfs 10 ms`: the wake trace of one job. The first sample is taken before the send (kern_run), the second at the doorbell (go_hook, right before
 * ksm_go's doorbell writes and the KSM_WAKE kick), then PB+0x38 (state) and PB+0x10 (power sub-state) are read back to back with no delay and no log line
 * for ms (or until the job's stamp lands), together with four CL-page words the firmware may touch when it takes the job (rec+0xff8, notifier+0xc,
 * time-stamp queue +0 / +4). Only DRAM is read (no GPU register while OFF); the rings and mailboxes wait (pump runs right after; at most 200 ms).
 * Times are microseconds after the doorbell. The macOS ladder is 1, 4, 7, 10, 13 with 8.5 / 4.2 / 2.1 / 1.3 ms (macos-perf-report.md). */
static void trace_go(void *ctx)
{
    struct agx_fwboot *s = ctx;
    const uint8_t *pb = (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW];

    agx_dcache_clean(&s->os.os, pb, 0x40);
    s->trc_go_st = agx_dvfs_get32(pb, AGX_DVFS_PB_CUR);
    s->trc_go_sub = agx_dvfs_get32(pb, AGX_DVFS_PB_DUTY);
    s->trc_go_t = agx_now_ticks(&s->os.os);
    s->trc_go = 1;
}

/* wake-p13-report.md, read only (`agxfw dvfs 12 1`): the utilisation exchange GFX1 <-> role 0 during a traced job.
 * Page (GFX1 F1 0xbe6e0 -> FW VA; region 37 FW VA 0xfffffc218012c000 = G+0xd60000): +0x00 window start, +0x40 window end (GFX1, F1:0x2bb74:739-740),
 * +0x80 f32 busy percent, +0xc0 u64 longest idle gap (role 0, F:0x1c504:550-551). G+0xc120 / G+0xc128 = the KSM slot masks role 0 reads
 * (F:0x1c504:158-159). GPU registers only while PB+0x38 != 0 for >= 2 ms and the job stamp has not landed. Globals afterwards (GFX1 / role 0
 * caches: may be stale): F1 be6e8 (late-reply latch), be6ec (last value), F0 108a50 (role-0 power state), c2288 (last window end), c569c
 * (interval list head, ffff = empty), c56a0 (list overflow), 10a428 (blk0+0x2698 offset). The KSM CQ0 records (rec[4] start, rec[5] end,
 * F:0xbfd8) for the time-domain check. */
#define UX_N 200
#define UX_REGION37_FWVA 0xfffffc218012c000ULL
struct ux_smp { uint32_t t_us, busy; uint64_t ws, we, gap, c120, c128, st0; };
static struct ux_smp ux_s[UX_N];

static uint64_t ux_page_pa(struct agx_fwboot *s)
{
    const volatile uint8_t *d = s->g.fw1.dev.asc_started ? (const volatile uint8_t *)stat_map(s, "fw1-data", FW1_PA(0xbe000), 0x1000) : NULL;
    uint64_t va = d ? *(const volatile uint64_t *)(d + 0x6e0) : 0;

    return va >= UX_REGION37_FWVA && va < UX_REGION37_FWVA + 0x20000 - 0x100 ? s->g.dev.gfx_base + 0xd60000 + (va - UX_REGION37_FWVA) : 0;
}

static void ux_after(struct agx_fwboot *s, uint32_t idx, uint32_t n, uint64_t page)
{
    const volatile uint8_t *d1 = s->g.fw1.dev.asc_started ? (const volatile uint8_t *)stat_map(s, "fw1-data", FW1_PA(0xbe000), 0x1000) : NULL;
    const volatile uint8_t *d0a = (const volatile uint8_t *)stat_map(s, "fw0-data", FW0_PA(0xc2000), 0x4000);
    const volatile uint8_t *d0b = (const volatile uint8_t *)stat_map(s, "fw0-data", FW0_PA(0x108000), 0x3000);
    const volatile uint64_t *cq = (const volatile uint64_t *)s->g.ksm.b[AGX_KSM_B_CQ0].va;

    LOG(s, "agxfw kern %u util-x: page pa %llx (0 = F1 be6e0 not in region 37), %u samples\n", (unsigned)idx, (unsigned long long)page, (unsigned)n);
    for (uint32_t i = 0; i < n; i++)
        LOG(s, "agxfw kern %u util-x: +%u us ws %llx we %llx busy %08x gap %llx c120 %llx c128 %llx f0 108a50 %llx\n", (unsigned)idx, (unsigned)ux_s[i].t_us,
            (unsigned long long)ux_s[i].ws, (unsigned long long)ux_s[i].we, (unsigned)ux_s[i].busy, (unsigned long long)ux_s[i].gap,
            (unsigned long long)ux_s[i].c120, (unsigned long long)ux_s[i].c128, (unsigned long long)ux_s[i].st0);
    if (d1)
        LOG(s, "agxfw kern %u util-x f1 (cached): be6e0 %llx be6e8 %02x be6ec %u\n", (unsigned)idx, (unsigned long long)*(const volatile uint64_t *)(d1 + 0x6e0),
            (unsigned)d1[0x6e8], (unsigned)*(const volatile uint32_t *)(d1 + 0x6ec));
    if (d0a && d0b)
        LOG(s, "agxfw kern %u util-x f0 (cached): 108a50 %llx c2288 %llx c569c %04x c569e %04x c56a0 %u c5290 %u c5294 %u c56a8 %llx 10a3dc %u 10a428 %llx\n",
            (unsigned)idx, (unsigned long long)*(const volatile uint64_t *)(d0b + 0xa50), (unsigned long long)*(const volatile uint64_t *)(d0a + 0x288),
            (unsigned)*(const volatile uint16_t *)(d0a + 0x369c), (unsigned)*(const volatile uint16_t *)(d0a + 0x369e), (unsigned)d0a[0x36a0],
            (unsigned)*(const volatile uint32_t *)(d0a + 0x3290), (unsigned)*(const volatile uint32_t *)(d0a + 0x3294),
            (unsigned long long)*(const volatile uint64_t *)(d0a + 0x36a8), (unsigned)*(const volatile uint32_t *)(d0b + 0x23dc),
            (unsigned long long)*(const volatile uint64_t *)(d0b + 0x2428));
    if (cq != NULL) {
        agx_dcache_clean(&s->os.os, (void *)cq, 32 * 0x40);
        for (unsigned e = 0; e < 32; e++)
            if (cq[e * 8] | cq[e * 8 + 1])
                LOG(s, "agxfw kern %u util-x cq0[%u]: %016llx %016llx %016llx %016llx start %llx end %llx\n", (unsigned)idx, e,
                    (unsigned long long)cq[e * 8], (unsigned long long)cq[e * 8 + 1], (unsigned long long)cq[e * 8 + 2], (unsigned long long)cq[e * 8 + 3],
                    (unsigned long long)(cq[e * 8 + 4] & 0x3fffffffffffffULL), (unsigned long long)(cq[e * 8 + 5] & 0x3fffffffffffffULL));
    }
}

static void pwr_trace(struct agx_fwboot *s, uint32_t idx, uint64_t tk0, uint64_t tpre, uint32_t st_pre, uint32_t sub_pre)
{
    static const uint32_t cw_off[4] = {0xff8, AGX_KSM_CL_NOTIFIER + 0xc, AGX_KSM_CL_TSQ, AGX_KSM_CL_TSQ + 4};
    static const char *const cw_name[4] = {"rec+0xff8", "notifier+0xc", "tsq+0", "tsq+4"};
    struct agx_pwrtr tr, tsub;
    const uint8_t *pb = (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW];
    const volatile uint32_t *cl = s->g.ksm.b[AGX_KSM_B_CL].va ? ksm_w(s, AGX_KSM_B_CL, 0) : NULL;
    const uint64_t f = agx_tick_hz(&s->os.os), t0 = s->trc_go ? s->trc_go_t : tk0, end = t0 + (uint64_t)s->pwr_trace_ms * (f / 1000u);
    uint64_t now = agx_now_ticks(&s->os.os), s0b, tdone = 0, cw_t[4] = {0, 0, 0, 0};
    uint32_t n = 0, cw0[4] = {0, 0, 0, 0}, cw1[4] = {0, 0, 0, 0};
    uint64_t ux_pa = s->util_x ? ux_page_pa(s) : 0, ux_on = 0, ux_next = 0;
    const volatile uint64_t *ux_f0 = s->util_x ? stat_map(s, "fw0-data", FW0_PA(0x108000), 0x3000) : NULL;
    uint32_t ux_n = 0;
#define US(x) ((unsigned long long)((x) * 1000000u / f))

    if (s->g.fw.res[AGX_FWRES_T1].va == NULL || f == 0)
        return;
    for (unsigned i = 0; cl && i < 4; i++)
        cw0[i] = cl[cw_off[i] / 4];
    agx_pwrtr_init(&tr);
    agx_pwrtr_init(&tsub);
    (void)agx_pwrtr_add(&tr, 0, s->trc_go ? s->trc_go_st : st_pre);
    (void)agx_pwrtr_add(&tsub, 0, s->trc_go ? s->trc_go_sub : sub_pre);
    while (now < end) {
        agx_dcache_clean(&s->os.os, pb, 0x40); /* PB+0x00..0x3f: +0x10 sub-state, +0x38 cur */
        (void)agx_pwrtr_add(&tr, now - t0, agx_dvfs_get32(pb, AGX_DVFS_PB_CUR));
        (void)agx_pwrtr_add(&tsub, now - t0, agx_dvfs_get32(pb, AGX_DVFS_PB_DUTY));
        for (unsigned i = 0; cl && i < 4; i++)
            if (!cw_t[i] && cl[cw_off[i] / 4] != cw0[i]) {
                cw_t[i] = now - t0 + 1;
                cw1[i] = cl[cw_off[i] / 4];
            }
        n++;
        if (agx_gpu_nop_done(&s->g)) {
            tdone = now - t0 + 1;
            break;
        }
        if (s->util_x) { /* GPU registers only after 2 ms of PB+0x38 != 0, one sample per ms, never once PB+0x38 reads 0 again */
            if (agx_dvfs_get32(pb, AGX_DVFS_PB_CUR) == 0)
                ux_on = 0;
            else if (ux_on == 0)
                ux_on = now;
            if (ux_on && now - ux_on >= 2 * (f / 1000u) && now >= ux_next && ux_n < UX_N) {
                struct ux_smp *u = &ux_s[ux_n++];
                const uint64_t g = s->g.dev.gfx_base;

                u->t_us = (uint32_t)US(now - t0);
                u->ws = ux_pa ? agx_rd64(&s->os.os, ux_pa) : 0;
                u->we = ux_pa ? agx_rd64(&s->os.os, ux_pa + 0x40) : 0;
                u->busy = ux_pa ? agx_rd32(&s->os.os, ux_pa + 0x80) : 0;
                u->gap = ux_pa ? agx_rd64(&s->os.os, ux_pa + 0xc0) : 0;
                u->c120 = agx_rd64(&s->os.os, g + 0xc120);
                u->c128 = agx_rd64(&s->os.os, g + 0xc128);
                u->st0 = ux_f0 ? ux_f0[(0x108a50 - 0x108000) / 8] : ~0ull; /* role 0 power state (cached: may lag) */
                ux_next = now + f / 1000u;
            }
        }
        now = agx_now_ticks(&s->os.os);
    }
    agx_dcache_clean(&s->os.os, pb + AGX_DVFS_PB_RES, 4);
    s0b = agx_dvfs_get32(pb, AGX_DVFS_PB_RES);
    LOG(s, "agxfw kern %u trace: before the send PB+0x38 %u PB+0x10 %u (%s) %llu us before the doorbell; at the doorbell PB+0x38 %u PB+0x10 %u (%s)%s; first loop sample %llu us after it\n",
        (unsigned)idx, (unsigned)st_pre, (unsigned)sub_pre, st_pre == 0 ? "GPU OFF" : "GPU ON", US(t0 - tpre), (unsigned)s->trc_go_st, (unsigned)s->trc_go_sub,
        s->trc_go_st == 0 ? "GPU OFF" : "GPU ON", s->trc_go ? "" : " (doorbell hook not reached: times from the send's return)", US(tk0 - t0));
    for (uint32_t i = 0; i < tr.n; i++)
        LOG(s, "agxfw kern %u trace: +%llu us state %u for %llu us\n", (unsigned)idx, US(tr.t[i]), (unsigned)tr.st[i], US(agx_pwrtr_dwell(&tr, i, now - t0)));
    for (uint32_t i = 0; i < tsub.n; i++)
        LOG(s, "agxfw kern %u trace: +%llu us sub-state %u for %llu us\n", (unsigned)idx, US(tsub.t[i]), (unsigned)tsub.st[i], US(agx_pwrtr_dwell(&tsub, i, now - t0)));
    for (unsigned i = 0; cl && i < 4; i++)
        if (cw_t[i])
            LOG(s, "agxfw kern %u trace: +%llu us %s %08x -> %08x\n", (unsigned)idx, US(cw_t[i] - 1), cw_name[i], (unsigned)cw0[i], (unsigned)cw1[i]);
    if (tr.n != 0 && agx_pwrtr_wake_t(&tr) != ~0ull)
        LOG(s, "agxfw kern %u trace: OFF -> on %llu us after the doorbell (first state %u)\n", (unsigned)idx, US(agx_pwrtr_wake_t(&tr)),
            (unsigned)tr.st[tr.st[0] == 0 && tr.n > 1 ? 1 : 0]);
    if (tdone)
        LOG(s, "agxfw kern %u trace: job stamp landed %llu us after the doorbell (inside the trace)\n", (unsigned)idx, US(tdone - 1));
    LOG(s, "agxfw kern %u trace: %u samples in %llu us (one per %llu ns), %u states (%u dropped), %u sub-states, off_s0 now %llu, macOS ladder steps %u of 5%s\n", (unsigned)idx,
        (unsigned)n, US(now - t0), n ? (unsigned long long)((now - t0) * 1000000000ull / f / n) : 0ull, (unsigned)tr.n, (unsigned)tr.dropped, (unsigned)tsub.n, (unsigned long long)s0b,
        (unsigned)agx_pwrtr_ladder(&tr), tdone ? ", job done inside the trace" : "");
#undef US
    util_readout(s, "trace end");
    if (s->util_x)
        ux_after(s, idx, ux_n, ux_pa);
}

#endif /* AGX_DIAG */

/* Round 3 (dvfs-auto3-report.md), read only: the GFX1 sample tick's clock in the power block (written before the per-tick clean, so
 * reliable), per-state residency, the FA boost words, the timer flags and events in GFX1's data (may be stale: GFX1 caches its stores),
 * GFX1's mailbox and CPU status registers, and GFX1's new log lines (a stuck PIO wait logs "PIO poll ... timeout ..., continue wait").
 * Returns PB+0x12188. */
static uint64_t dvfs_tick(struct agx_fwboot *s, const char *when)
{
    const uint8_t *pb = dvfs_pb(s);
    const uint64_t g = s->g.dev.gfx_base, now = agx_now_ticks(&s->os.os), last = agx_dvfs_get64(pb, AGX_DVFS_PB_T_LAST), next = agx_dvfs_get64(pb, AGX_DVFS_PB_T_NEXT);
    const uint64_t tpu = agx_tick_hz(&s->os.os) / 1000000u ? agx_tick_hz(&s->os.os) / 1000000u : 24;

    LOG(s, "agxfw dvfs tick %s: init %u t_prev %llx t_last %llx t_next %llx wend %llx delta %u now %llx: last %lld us ago, next %lld us ahead\n", when,
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_INIT), (unsigned long long)agx_dvfs_get64(pb, AGX_DVFS_PB_T_PREV), (unsigned long long)last,
        (unsigned long long)next, (unsigned long long)agx_dvfs_get64(pb, AGX_DVFS_PB_T_WEND), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_T_DELTA),
        (unsigned long long)now, (long long)(now - last) / (long long)tpu, (long long)(next - now) / (long long)tpu);
    LOG(s, "agxfw dvfs res %s: en %u t %x s0 %u s1 %u s2 %u s3 %u s4 %u s5 %u s6 %u s7 %u s8 %u s9 %u s10 %u s11 %u s12 %u s13 %u\n", when,
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES_EN), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES_T), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 4), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 8), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 12),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 16), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 20), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 24),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 28), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 32), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 36),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 40), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 44), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 48),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 52));
    LOG(s, "agxfw dvfs fa %s: en %u n %u start %u stage %u demand %u words %u %u %u %u timers %u %u %u %u\n", when, (unsigned)pb[AGX_DVFS_PB_FA_EN],
        (unsigned)pb[AGX_DVFS_PB_FA_N], (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_START), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_STAGE),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_DEMAND), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_STEP(0)), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_STEP(1)),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_STEP(2)), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_STEP(3)), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_TIMER(0)),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_TIMER(1)), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_TIMER(2)), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FA_TIMER(3)));
    if (s->g.fw1.dev.asc_started) {
        const volatile uint8_t *d = (const volatile uint8_t *)stat_map(s, "fw1-data", FW1_PA(0x100000), 0x4000);

        if (d != NULL)
            LOG(s, "agxfw dvfs f1 timers %s (GFX1 cache, may be stale): tick_armed %u fa_armed %u events %llx stopped %u tb_off %llx\n", when,
                (unsigned)d[AGX_DVFS_F1_TICK_ARMED - 0x100000u], (unsigned)d[AGX_DVFS_F1_FA_ARMED - 0x100000u],
                (unsigned long long)*(const volatile uint64_t *)(d + (AGX_DVFS_F1_EVENTS - 0x100000u)),
                (unsigned)*(const volatile uint32_t *)(d + (AGX_DVFS_F1_STOPPED - 0x100000u)),
                (unsigned long long)*(const volatile uint64_t *)(d + (AGX_DVFS_F1_TB_OFF - 0x100000u)));
        stat_reg(s, "dvfs_asc1_status", g + AGX_OFF_ASC_GFX1 + AGX_ASC_CPU_STATUS, 32);
        stat_reg(s, "dvfs_asc1_idle", g + AGX_OFF_ASC_GFX1 + AGX_ASC_IDLE_STATUS, 32);
        stat_reg(s, "dvfs_asc1_inbox", g + AGX_OFF_ASC_GFX1 + AGX_ASC_INBOX0_CTRL, 32);
        stat_reg(s, "dvfs_asc1_outbox", g + AGX_OFF_ASC_GFX1 + AGX_ASC_OUTBOX0_CTRL, 32);
        stat_reg(s, "dvfs_f2f1_a2i", g + AGX_OFF_ASC_GFX1 + 0x4110, 32);
        stat_reg(s, "dvfs_f2f1_i2a", g + AGX_OFF_ASC_GFX1 + 0x4114, 32);
#if AGX_DIAG
        rec_lognmax = 24; /* new GFX1 log lines since the last call about waits / errors / the quantum, at most 24 */
        rec_lognwait = 1;
        rec_fwlog(s, 1, (uint32_t)(now / (tpu * 1000u)));
        rec_lognwait = 0;
        rec_lognmax = 200;
#endif
    }
    return last;
}

/* Refuse a job when the controller would run without its caps (hwq4-7c: boot +1024 alone froze the M5 on the first job) or in any other
 * configuration that failed on hardware (agx_dvfs_kick_check3: the quantum set at all timed out in lq5-e2). The force word is used once. */
static int dvfs_guard(struct agx_fwboot *s)
{
    struct agx_gpu_verdict r;
    const uint32_t force = s->dvfs_force;
    int v;

    s->dvfs_force = 0;
    v = agx_gpu_dvfs_guard(&s->g, force, &r); /* S10: the judgement is core/agx_gpu_job.c; the lines are the monitor's */
    if (r.note == AGX_GUARD_UNJUDGED)
        return v;
    if (r.note == AGX_GUARD_CRASHED) {
        LOG(s, "agxfw kern: refused by the DVFS guard: %s (pc %llx); nothing kicked\n", r.reason, (unsigned long long)r.crash_pc);
        return v;
    }
    if (r.parked) { /* idle power-off: the tick is disarmed by the firmware (F1:0xec18:266), so its clock is not judged; DRAM only, no GPU register */
        LOG(s, "agxfw kern: DVFS guard: GPU parked OFF by the firmware (idle-off, PB+0x38 %u, PB+0x10 %u): tick clock and mode/target are stale, the kick is the designed wake\n",
            (unsigned)r.cur, (unsigned)r.sub);
    } else if (r.ticked) {
        LOG(s, "agxfw kern: DVFS guard: quantum %llx, tick clock %llx -> %llx (%s)\n", (unsigned long long)r.q, (unsigned long long)r.t0, (unsigned long long)r.t1,
            r.tick == 1 ? "moved" : r.tick == 0 ? "STOPPED" : "not measured");
    }
    switch (r.note) {
    case AGX_GUARD_REFUSED:
        LOG(s, "agxfw kern: refused by the DVFS guard: %s; nothing kicked\n", r.reason);
        if (r.q != 0)
            (void)dvfs_tick(s, "refused");
        break;
    case AGX_GUARD_SAFE_PARKED:
        LOG(s, "agxfw kern: DVFS guard: SAFE (parked OFF, caps >= 100, AFR limiter off, GFX1 alive): the first job wakes the GPU\n");
        break;
    case AGX_GUARD_SAFE_QUANTUM:
        LOG(s, "agxfw kern: DVFS guard: quantum with the AFR limiter off, tick moving, GFX1 alive: SAFE (gp-q3 class)\n");
        break;
    case AGX_GUARD_FORCED:
        LOG(s, "agxfw kern: DVFS guard: FORCED (force word used, cleared)\n");
        break;
    default:
        break;
    }
    return v;
}

int agx_fwboot_kern(struct agx_fwboot *s, uint32_t first, uint32_t count_arg, uint32_t ms)
{
    struct agx_ksm_uctx *u = s != NULL && s->g.ctx_sel != 0 ? &s->g.uctx[s->g.ctx_sel - 1] : NULL;
    int rc;

    if (s == NULL)
        return -1;
    s->kern_ran = s->kern_pass = 0;
    if (s->g.ready && dvfs_guard(s) != AGX_DVFS_OK)
        return 1;
    if (u != NULL && !u->ready) {
        LOG(s, "agxfw kern: refused: context %u was selected but is not ready\n", (unsigned)s->g.ctx_sel);
        return 1;
    }
    s->g.ksm.cl_ctx = u != NULL ? s->g.ctx_sel : 0;
    if (u != NULL) {
        LOG(s, "agxfw kern: jobs in user context %u (own tables, private OUT buffer pa 0x%llx)\n", (unsigned)s->g.ctx_sel, (unsigned long long)u->out_pa);
        agx_ksm_uctx_exchange_out(&s->g.ksm, u);
    }
    rc = kern_run(s, first, count_arg, ms);
    if (u != NULL)
        agx_ksm_uctx_exchange_out(&s->g.ksm, u);
    s->g.ksm.cl_ctx = 0;
    for (unsigned i = 0; i < AGX_FWBOOT_UCTX_N; i++)
        if (s->g.uctx[i].ready) {
            log_outs(s);
            break;
        }
    return rc;
}

int agx_fwboot_nop(struct agx_fwboot *s, uint32_t ms, uint32_t kind)
{
    struct agx_ksm_uctx *u;
    int rc;

    if (s != NULL && (kind & 0x10000000u) != 0)
        return agx_fwboot_ctxcfg(s, kind & 0x00ffffffu);
    u = s != NULL && (kind & 0x700) >= 0x400 && (kind & 0xff) >= 1 && (kind & 0xff) <= AGX_FWBOOT_UCTX_N && s->g.uctx[(kind & 0xff) - 1].ready ? &s->g.uctx[(kind & 0xff) - 1] : NULL;
    if (u != NULL)
        agx_ksm_uctx_exchange_out(&s->g.ksm, u);
    rc = nop_run(s, ms, kind);
    if (u != NULL)
        agx_ksm_uctx_exchange_out(&s->g.ksm, u);
    return rc;
}


/* AGX_RENDER_OFF (openboot/Makefile AGX_RENDER=0): a compute image links no render code (agx_render*.c, the replay containers and sets, the image-verdict decoder) */
#ifndef AGX_RENDER_OFF
/* ---- gate 10: render jobs (win/gpu/agxkmd/core/agx_render.[ch]); `agxfw render`, see agx_fwboot.h ---- */
static _Bool rnd_done(struct agx_fwboot *s)
{
    return agx_rnd_done(&s->g.ksm, &s->g.rnd, s->rnd_which);
}

static unsigned rnd_knob_id(struct agx_fwboot *s, uint32_t ctl)
{
    (void)s;
    return ctl >> 8;
}

static void rnd_log_knobs(struct agx_fwboot *s, _Bool all)
{
    unsigned n = 0;

    for (unsigned i = 0; i < AGX_RK_COUNT; i++) {
        if (!all && !s->g.rnd.cfg.set[i])
            continue;
        n++;
        LOG(s, "agxfw render knob %u %s [%c]%s = 0x%llx%s\n", i, agx_rnd_knob_name(i), agx_rnd_knob_label(i), s->g.rnd.cfg.set[i] ? " SET" : "",
            (unsigned long long)(s->g.rnd.cfg.set[i] ? s->g.rnd.cfg.v[i] : agx_rnd_knob_default(i)), s->g.rnd.autos[i] ? " (growth default)" : "");
    }
    LOG(s, "agxfw render: %u of %u knob ids listed (%s)\n", n, (unsigned)AGX_RK_COUNT, all ? "all" : "set ones only");
}

/* ---- the heap-growth service as the DEFAULT of every render path. The policy is agx_rnd_grow_plan / _apply (win/gpu/agxkmd/core/agx_render.c, pure); this is its
 * glue: the pool free now, the instance, the lines. Before the heap is allocated (`render 3`, a multi instance's setup) it chooses PM_BLOCKS (the maximum the pool holds), at every job
 * start it is applied again (a knob the operator set meanwhile takes the whole group of four from the policy). `agxfw render 25 0` (or an image built with AGX_RND_GROW=0) is the old
 * behaviour: no gate, no reply, 4 blocks, partial renders and the recovery. */
#ifndef AGX_RND_GROW
#define AGX_RND_GROW 1
#endif

static _Bool rnd_grow_wanted(const struct agx_fwboot *s)
{
    return s->rnd_grow_mode == 1 ? 0 : s->rnd_grow_mode == 2 ? 1 : AGX_RND_GROW != 0;
}

static unsigned rnd_knob_of(const struct agx_rnd *r, unsigned id)
{
    return (unsigned)(r->cfg.set[id] ? r->cfg.v[id] : agx_rnd_knob_default(id));
}

static const char *rnd_grow_limit_name(unsigned lim)
{
    return lim == AGX_GROW_LIM_CAP ? "the cap of 128 blocks" : lim == AGX_GROW_LIM_POOL ? "the free pool" : lim == AGX_GROW_LIM_WINDOW ? "the instance's 64 MiB window" :
           lim == AGX_GROW_LIM_LIST ? "the page list" : lim == AGX_GROW_LIM_ALLOC ? "the heap allocated at setup" : "nothing";
}

/* plan + apply for one instance, then (print) the one line that states the heap configuration of the job that follows. share = instances (this one included) that still take a heap from the pool,
 * window = the instance's range-6 window in bytes (0 = none). */
static int rg_f(struct agx_fwboot *s, char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = s->os.io->vfmt(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

static void rnd_grow_prepare(struct agx_fwboot *s, struct agx_rnd *r, unsigned share, uint64_t window, const char *who, _Bool print)
{
    struct agx_rnd_grow_in in = {.cfg = &r->cfg, .autos = r->autos, .allocated = r->allocated, .pmb_bytes = r->b[AGX_RB_PMB].bytes, .pool_known = s->os.pool_bytes != 0,
                                 .pool_free = s->os.pool_bytes > s->os.pool_used ? s->os.pool_bytes - s->os.pool_used : 0, .reserve = (uint64_t)AGX_RND_GROW_RESERVE_MB << 20,
                                 .share = share ? share : 1, .window = window};
    struct agx_rnd_grow_plan p;
    const _Bool wanted = rnd_grow_wanted(s);
    char why[160];

    agx_rnd_grow_plan(&in, &p);
    if (!wanted)
        p.on = 0;
    agx_rnd_grow_apply(&r->cfg, r->autos, &p, r->allocated);
    if (!print)
        return;
    if (!wanted)
        rg_f(s, why, sizeof why, "OFF (`agxfw render 25 0` or AGX_RND_GROW=0): the old behaviour, partial renders and the recovery");
    else if (p.hand) {
        rg_f(s, why, sizeof why, "by hand: %s%s%s%sset by the operator, all four stay as set", p.hand & AGX_GROW_HAND_BLOCKS ? "PM_BLOCKS " : "", p.hand & AGX_GROW_HAND_EXPOSE ? "PM_EXPOSE " : "",
                 p.hand & AGX_GROW_HAND_GATE ? "TA_PMFLAG " : "", p.hand & AGX_GROW_HAND_REPLY ? "GROW " : "");
    } else if (p.on)
        rg_f(s, why, sizeof why, "default: growth service ON, maximum limited by %s", rnd_grow_limit_name(p.limit));
    else
        rg_f(s, why, sizeof why, "not switched on: room for %u block(s) (limited by %s), the service needs at least %u", p.blocks, rnd_grow_limit_name(p.limit), (unsigned)AGX_RND_GROW_MIN);
    {
        const unsigned blocks = rnd_knob_of(r, AGX_RK_PM_BLOCKS), expo = rnd_knob_of(r, AGX_RK_PM_EXPOSE), bb = rnd_knob_of(r, AGX_RK_PM_BLOCK_BYTES);

        LOG(s, "agxfw render grow: %s: heap exposed %u / listed up to %u (maximum) block(s) of %u KiB (%u MiB at most), gate TA_PMFLAG %u, reply GROW %u: %s\n", who,
            expo && expo < blocks ? expo : blocks, blocks, bb >> 10, (unsigned)(((uint64_t)blocks * bb) >> 20), rnd_knob_of(r, AGX_RK_TA_PMFLAG), rnd_knob_of(r, AGX_RK_GROW), why);
    }
}

static void rnd_grow_counters_reset(struct agx_rnd *r)
{
    r->gj_req = r->gj_ok = r->gj_denied = r->gj_unanswered = r->gj_muted = 0;
}

static unsigned rnd_grow_blocks_end(const struct agx_rnd *r)
{
    const unsigned blocks = rnd_knob_of(r, AGX_RK_PM_BLOCKS), expo = rnd_knob_of(r, AGX_RK_PM_EXPOSE);

    return r->exposed ? r->exposed : expo && expo < blocks ? expo : blocks;
}

/* one summary line per job: what the growth service did (printed after every job, also with no request, so that a log reader never has to guess) */
static void rnd_grow_summary(struct agx_fwboot *s, const struct agx_rnd *r, const char *who)
{
    LOG(s, "agxfw render grow: %s: job summary: %u growth request(s): %u served (grown 1), %u refused (grown 0, no block left), %u not answered; blocks at the end %u of maximum %u; maximum %s; %u request line pair(s) muted\n",
        who, (unsigned)r->gj_req, (unsigned)r->gj_ok, (unsigned)r->gj_denied, (unsigned)r->gj_unanswered, rnd_grow_blocks_end(r), rnd_knob_of(r, AGX_RK_PM_BLOCKS), r->gj_denied ? "HIT" : "not hit",
        (unsigned)r->gj_muted);
}

static void rnd_grow_job_begin(struct agx_fwboot *s, const char *who)
{
    rnd_grow_prepare(s, &s->g.rnd, 1, s->g.rnd.win6 ? AGX_RND_S6_STRIDE : 0, who, 1);
    rnd_grow_counters_reset(&s->g.rnd);
}

/* The fallback run after a job exhausted the heap: the policy is NOT applied again (it would put the gate back); the gate value was set to 0 by rnd_run for this run only, the
 * heap stays what it is (PM_BLOCKS, 4 blocks listed), so the run is the old default: no request, partial renders, the right picture (hardware: the task notes), the recovery after it. */
static void rnd_grow_job_begin_fb(struct agx_fwboot *s, const char *who)
{
    const struct agx_rnd *r = &s->g.rnd;
    const unsigned blocks = rnd_knob_of(r, AGX_RK_PM_BLOCKS), expo = rnd_knob_of(r, AGX_RK_PM_EXPOSE), bb = rnd_knob_of(r, AGX_RK_PM_BLOCK_BYTES);

    LOG(s, "agxfw render grow: %s: heap exposed %u / listed up to %u (maximum) block(s) of %u KiB (%u MiB at most), gate TA_PMFLAG %u, reply GROW %u: fallback after heap exhaustion: gate off for this run\n", who,
        expo && expo < blocks ? expo : blocks, blocks, bb >> 10, (unsigned)(((uint64_t)blocks * bb) >> 20), rnd_knob_of(r, AGX_RK_TA_PMFLAG), rnd_knob_of(r, AGX_RK_GROW));
    rnd_grow_counters_reset(&s->g.rnd);
}

/* the line of a job that ended with a refused growth request ("grown 0": the heap holds what its maximum holds). `tail` says what happens next. */
static void rnd_grow_exhausted(struct agx_fwboot *s, const char *who, unsigned req, unsigned denied, unsigned blocks, unsigned max, const char *tail)
{
    LOG(s, "agxfw render grow: %s: HEAP EXHAUSTED: %u growth request(s), %u refused (grown 0, no block left), %u of maximum %u blocks listed; %s\n", who, req, denied, blocks, max, tail);
}

/* the commands that cannot re-run (`render 19` repeats, the multi tests): the same line, saying that nothing re-ran and that the picture of that job is wrong */
static void rnd_grow_exhausted_norerun(struct agx_fwboot *s, const char *who, unsigned req, unsigned denied, unsigned blocks, unsigned max)
{
    rnd_grow_exhausted(s, who, req, denied, blocks, max,
                       "NO fallback re-run in this command (only `render 4/5/6` re-run): the picture of this job is wrong, do not use its result; run the set alone with `render 6` or after `render 25 0`");
}

/* a firmware type-6 event (heap growth request): log the dwords, answer as the GROW knob says; the decode and the reply (devctl 8) are agx_gpu_render_event6_* in the core (S9b).
 * Merge of a feature branch (08876c5b, render 19 service inside the timed interval): rnd_event6_serve = the core decode + reply WITHOUT any log line, recording what happened
 * (struct rnd_ev6); rnd_event6_log prints those lines (the same text and order as rnd_event6 / the run loop's hooks); rnd_event6 = serve + log. */
struct rnd_ev6 {
    struct agx_rnd_grow g;
    uint32_t e[AGX_FWRING_DWORDS];
    uint32_t n;               /* s->g.fwr.memreqs at the time (the "#%u" of the line) */
    struct agx_gpu_event6 r;  /* answered / grown / no_block / expose_st / reply_st of the core reply */
};

static void rnd_ev6_line(struct agx_fwboot *s, const uint32_t *e, uint32_t n, const struct agx_rnd_grow *g)
{
    LOG(s, "agxfw render: EVENT 6 (heap growth request #%u): %08x %08x %08x %08x %08x %08x %08x; ctx %u slot %u counter %u subpipe %u halt 0x%llx\n", (unsigned)n,
        (unsigned)e[0], (unsigned)e[1], (unsigned)e[2], (unsigned)e[3], (unsigned)e[4], (unsigned)e[5], (unsigned)e[6], (unsigned)g->ctx, (unsigned)g->slot, (unsigned)g->counter,
        (unsigned)g->subpipe, (unsigned long long)g->halt);
}

static void rnd_ev6_log_done(struct agx_fwboot *s, const struct agx_gpu_event6 *r)
{
    if (!r->answered) {
        LOG(s, "agxfw render: GROW knob 0: not answered\n");
        return;
    }
    if (r->no_block)
        LOG(s, "agxfw render: no block left to list (status %d): answering grown = 0\n", (int)r->expose_st);
    LOG(s, "agxfw render: devctl 8 reply grown %u sent: status %d\n", (unsigned)r->grown, (int)r->reply_st);
}

/* request number s->rnd_seen (callers bump it to its number first). Merge of a feature branch (2ad55dba): two instances' requests drained together are told apart (the core's
 * agx_gpu_render_event6_dwords = their rnd_ev6_dwords), and the core reply counts the request in the job counters (struct agx_rnd.gj_*, their rnd_event6_count) */
static void rnd_event6_serve(struct agx_fwboot *s, struct rnd_ev6 *o)
{
    struct agx_gpu_render_params p;
    uint32_t n0;
    const uint32_t *e = agx_gpu_render_event6_dwords(&s->g, s->rnd_seen, &n0);

    memset(o, 0, sizeof *o);
    for (unsigned i = 0; i < AGX_FWRING_DWORDS; i++)
        o->e[i] = e[i];
    o->n = n0;
    agx_gpu_render_event6_decode(&s->g, s->rnd_seen, &o->g);
    agx_gpu_render_params_default(&s->g, 0, &p);
    agx_gpu_render_event6_reply(&s->g, &p, &o->g, &o->r);
}

static void rnd_event6_log(struct agx_fwboot *s, const struct rnd_ev6 *o)
{
    rnd_ev6_line(s, o->e, o->n, &o->g);
    rnd_ev6_log_done(s, &o->r);
}

/* Merge of 2ad55dba: a job with many requests (set 343 needs about 80) printed two lines per request; now the first AGX_RND_GROW_LOG_FIRST requests of a job print, then only the first refusal /
 * first unanswered one (so a maximum hit is never hidden), and the summary line counts the rest. r = the instance that served the request (its counters, already counted by the core reply). */
static _Bool rnd_ev6_print(struct agx_rnd *r, const struct agx_gpu_event6 *o)
{
    if (r->gj_req <= AGX_RND_GROW_LOG_FIRST || (o->answered && !o->grown && r->gj_denied == 1) || (!o->answered && r->gj_unanswered == 1))
        return 1;
    r->gj_muted++;
    return 0;
}

static void rnd_event6(struct agx_fwboot *s)
{
    struct rnd_ev6 o;

    rnd_event6_serve(s, &o);
    if (rnd_ev6_print(&s->g.rnd, &o.r))
        rnd_event6_log(s, &o);
}

static void rnd_log_result(struct agx_fwboot *s, unsigned which)
{
    volatile uint8_t *ta = (volatile uint8_t *)s->g.rnd.b[AGX_RB_TA].va, *r3 = (volatile uint8_t *)s->g.rnd.b[AGX_RB_3D].va;
    volatile uint32_t *st = (volatile uint32_t *)s->g.ksm.b[AGX_KSM_B_STAMP].va;
    uint32_t q[2] = {(uint32_t)(s->g.rnd.cfg.set[AGX_RK_Q_TA] ? s->g.rnd.cfg.v[AGX_RK_Q_TA] : 1), (uint32_t)(s->g.rnd.cfg.set[AGX_RK_Q_3D] ? s->g.rnd.cfg.v[AGX_RK_Q_3D] : 2)};
    uint32_t n0, n1;

    LOG(s, "agxfw render: stamps TA 0x%08x (want 0x%08x) 3D 0x%08x (want 0x%08x)\n", (unsigned)st[q[0]], (unsigned)s->g.rnd.val_ta, (unsigned)st[q[1]], (unsigned)s->g.rnd.val_3d);
    n0 = ta[AGX_RND_TA_NOTE + 0x20] | ta[AGX_RND_TA_NOTE + 0x21] << 8 | ta[AGX_RND_TA_NOTE + 0x22] << 16 | (uint32_t)ta[AGX_RND_TA_NOTE + 0x23] << 24;
    n1 = r3[AGX_RND_3D_NOTE + 0x20] | r3[AGX_RND_3D_NOTE + 0x21] << 8 | r3[AGX_RND_3D_NOTE + 0x22] << 16 | (uint32_t)r3[AGX_RND_3D_NOTE + 0x23] << 24;
    LOG(s, "agxfw render: notifier +0x20 TA %x 3D %x; TA rec +0x8a2 %u start/end time words %02x%02x.. %02x%02x..\n", (unsigned)n0, (unsigned)n1, (unsigned)ta[0x8a2],
        (unsigned)ta[0x95a], (unsigned)ta[0x957], (unsigned)ta[0x962], (unsigned)ta[0x95f]);
    { /* mem-pagelist-report.md: the PM words the firmware touches at a TA start (S1 +0x14 count, +0x1c flag; S2 +0x10 = the saved *(S2+8)) and the hardware-side
       * counter word at PML+0 (S2+0, reg 0x1c910), the first page-list entry and the statistics word: all zero = the TA never reached the PM */
        const volatile uint32_t *pm = (const volatile uint32_t *)s->g.rnd.b[AGX_RB_PMS].va, *pl = (const volatile uint32_t *)s->g.rnd.b[AGX_RB_PML].va;

        if (pm && pl)
            LOG(s, "agxfw render pm: S1 +0x14 %x +0x1c %x | S2 +0x08 %08x%08x +0x10 %08x | PML+0 %08x list[0] %08x list[15] %08x | stat %08x\n", (unsigned)pm[(AGX_RND_PM_S1 + 0x14) / 4],
                (unsigned)pm[(AGX_RND_PM_S1 + 0x1c) / 4], (unsigned)pm[(AGX_RND_PM_S2 + 0xc) / 4], (unsigned)pm[(AGX_RND_PM_S2 + 8) / 4], (unsigned)pm[(AGX_RND_PM_S2 + 0x10) / 4],
                (unsigned)pl[0], (unsigned)pl[0x1000 / 4], (unsigned)pl[0x1000 / 4 + 15], (unsigned)pm[AGX_RND_PM_STAT / 4]);
    }
    if (which == 2) {
        struct agx_rnd_rt_res rr;
        uint64_t sent = s->g.rnd.cfg.set[AGX_RK_RT_SENTINEL] ? s->g.rnd.cfg.v[AGX_RK_RT_SENTINEL] : agx_rnd_knob_default(AGX_RK_RT_SENTINEL);
        uint64_t clr = s->g.rnd.cfg.set[AGX_RK_CLEAR_RGBA] ? s->g.rnd.cfg.v[AGX_RK_CLEAR_RGBA] : agx_rnd_knob_default(AGX_RK_CLEAR_RGBA);

        agx_rnd_rt_check(s->g.rnd.rpl.on && s->g.rnd.rpl.rt_bytes ? (uint8_t *)s->g.rnd.rpl.stage + s->g.rnd.rpl.rt_off : s->g.rnd.b[AGX_RB_RT].va, s->g.rnd.rpl.on && s->g.rnd.rpl.rt_bytes ? 0x4000u : s->g.rnd.b[AGX_RB_RT].bytes, (uint32_t)sent, (uint32_t)clr, &rr);
        LOG(s, "agxfw render RT: [0] 0x%08x [1] 0x%08x [2] 0x%08x [3] 0x%08x; of %u words: %u sentinel, %u = clear colour 0x%08x, %u other\n", (unsigned)rr.first[0], (unsigned)rr.first[1],
            (unsigned)rr.first[2], (unsigned)rr.first[3], (unsigned)rr.words, (unsigned)rr.sentinel, (unsigned)rr.clear, (unsigned)clr, (unsigned)rr.other);
    }
}

#if AGX_DIAG
/* line builders for the read-outs (no printf in this file: the EL2 host and the host tests share it) */
static size_t ap(char *b, size_t o, size_t cap, const char *t)
{
    while (*t && o + 1 < cap)
        b[o++] = *t++;
    b[o < cap ? o : cap - 1] = 0;
    return o;
}

static size_t aphex(char *b, size_t o, size_t cap, uint64_t v)
{
    char t[17];
    int n = 0;

    do {
        t[15 - n] = "0123456789abcdef"[v & 0xf];
        v >>= 4;
        n++;
    } while (v && n < 16);
    t[16] = 0;
    return ap(b, o, cap, t + 16 - n);
}

/* ta-zero-report.md step 1: every address the tiling engine can be handed at the TA start, as built (list values from the record bytes, record fields, the PM structs and the
 * PB descriptor), "ZERO" after each 0; then the hardware's PB descriptor table base (G+0x10218, GFX1 writes it from state block +0x2d8 at power-up) and the UMA table base */
static void rnd_log_ptrs(struct agx_fwboot *s, const char *when)
{
    const uint8_t *ta = (const uint8_t *)s->g.rnd.b[AGX_RB_TA].va, *r3 = (const uint8_t *)s->g.rnd.b[AGX_RB_3D].va, *pm = (const uint8_t *)s->g.rnd.b[AGX_RB_PMS].va;
    const struct agx_rnd_ptrreg *pr;
    unsigned n, i = 0;
    uint64_t g = s->g.dev.gfx_base;
    char line[320];

    if (!ta || !r3 || !pm)
        return;
    pr = agx_rnd_ptr_regs(&n);
    while (i < n) {
        size_t o = 0;

        line[0] = 0;
        for (unsigned k = 0; k < 6 && i < n; k++, i++) {
            uint64_t v = 0;
            int got = agx_rnd_list_value(pr[i].is3d ? r3 : ta, pr[i].is3d, pr[i].reg, pr[i].nth, &v);

            o = ap(line, o, sizeof line, " ");
            o = ap(line, o, sizeof line, pr[i].name);
            o = ap(line, o, sizeof line, " ");
            o = aphex(line, o, sizeof line, pr[i].reg);
            o = ap(line, o, sizeof line, "=");
            o = aphex(line, o, sizeof line, v);
            o = ap(line, o, sizeof line, !got ? " ABSENT" : v == 0 ? " ZERO" : "");
        }
        LOG(s, "agxfw render ptr %s list:%s\n", when, line);
    }
    {
        static const uint16_t off[] = {0x10, 0x20, 0x28, 0x30, 0x780, 0x7a8, 0x7d6, 0x8a6, 0x8ae, 0x8fe, 0x906, 0x92e};
        size_t o = 0;

        line[0] = 0;
        for (unsigned k = 0; k < sizeof off / sizeof off[0]; k++) {
            uint64_t v = 0;

            for (unsigned b = 0; b < 8; b++)
                v |= (uint64_t)ta[off[k] + b] << (8 * b);
            o = ap(line, o, sizeof line, " +");
            o = aphex(line, o, sizeof line, off[k]);
            o = ap(line, o, sizeof line, "=");
            o = aphex(line, o, sizeof line, v);
            o = ap(line, o, sizeof line, v == 0 ? " ZERO" : "");
        }
        LOG(s, "agxfw render ptr %s TA rec:%s | +79c q %u\n", when, line, (unsigned)(ta[0x79c] | ta[0x79d] << 8));
    }
    {
#define PM64(off) ((uint64_t)(pm[(off)] | pm[(off) + 1] << 8 | pm[(off) + 2] << 16 | (uint32_t)pm[(off) + 3] << 24) | (uint64_t)(pm[(off) + 4] | pm[(off) + 5] << 8 | pm[(off) + 6] << 16 | (uint32_t)pm[(off) + 7] << 24) << 32)
#define PM32(off) ((uint32_t)(pm[(off)] | pm[(off) + 1] << 8 | pm[(off) + 2] << 16 | (uint32_t)pm[(off) + 3] << 24))
        uint64_t s128 = PM64(AGX_RND_PM_S1 + 0x28);

        LOG(s, "agxfw render ptr %s PM: S1 id %u +20 %llx%s +28 %llx (hw reads %llx)%s +34 %u +38 %u +3c %u +44 %llx%s +4c %llx%s +64 %llx%s | S2 +0 %llx (hw reads %llx)%s +8 %llx%s +28 %llx%s\n", when,
            (unsigned)PM32(AGX_RND_PM_S1 + 0xc), (unsigned long long)PM64(AGX_RND_PM_S1 + 0x20), PM64(AGX_RND_PM_S1 + 0x20) ? "" : " ZERO", (unsigned long long)s128,
            (unsigned long long)agx_rnd_hw_va(agx_rnd_hw40(s128)), s128 ? "" : " ZERO", (unsigned)PM32(AGX_RND_PM_S1 + 0x34), (unsigned)PM32(AGX_RND_PM_S1 + 0x38), (unsigned)PM32(AGX_RND_PM_S1 + 0x3c),
            (unsigned long long)PM64(AGX_RND_PM_S1 + 0x44), PM64(AGX_RND_PM_S1 + 0x44) ? "" : " ZERO", (unsigned long long)PM64(AGX_RND_PM_S1 + 0x4c), PM64(AGX_RND_PM_S1 + 0x4c) ? "" : " ZERO",
            (unsigned long long)PM64(AGX_RND_PM_S1 + 0x64), PM64(AGX_RND_PM_S1 + 0x64) ? "" : " ZERO", (unsigned long long)PM64(AGX_RND_PM_S2), (unsigned long long)agx_rnd_hw_va(agx_rnd_hw40(PM64(AGX_RND_PM_S2))),
            PM64(AGX_RND_PM_S2) ? "" : " ZERO", (unsigned long long)PM64(AGX_RND_PM_S2 + 8), PM64(AGX_RND_PM_S2 + 8) ? "" : " ZERO", (unsigned long long)PM64(AGX_RND_PM_S2 + 0x28),
            PM64(AGX_RND_PM_S2 + 0x28) ? "" : " ZERO");
#undef PM64
#undef PM32
    }
    {
        const volatile uint32_t *t = (const volatile uint32_t *)s->g.ksm.b[AGX_KSM_B_PBD].va;
        unsigned id = (unsigned)(s->g.rnd.cfg.set[AGX_RK_PM_PAGES] ? s->g.rnd.cfg.v[AGX_RK_PM_PAGES] : agx_rnd_knob_default(AGX_RK_PM_PAGES));
        uint32_t e[4] = {0, 0, 0, 0};
        uint64_t hw = g ? agx_rd64(&s->os.os, g + 0x10218) : 0;

        if (t && id < AGX_PBD_TABLE_BYTES / 16)
            for (unsigned k = 0; k < 4; k++)
                e[k] = t[4 * id + k];
        LOG(s, "agxfw render ptr %s PBD: table gpu %llx%s fw %llx | G+10218 %llx%s | entry[%u] %08x %08x %08x %08x -> hw list %llx%s count %u | G+14000 %llx%s\n", when,
            (unsigned long long)s->g.ksm.b[AGX_KSM_B_PBD].gpu, s->g.ksm.b[AGX_KSM_B_PBD].gpu ? "" : " ZERO", (unsigned long long)s->g.ksm.b[AGX_KSM_B_PBD].fwva, (unsigned long long)hw,
            hw ? "" : " ZERO", id, (unsigned)e[0], (unsigned)e[1], (unsigned)e[2], (unsigned)e[3], (unsigned long long)agx_rnd_hw_va(agx_rnd_pbd_va(e)), agx_rnd_pbd_va(e) ? "" : " ZERO",
            (unsigned)(e[1] & 0x3fffff), g ? (unsigned long long)agx_rd64(&s->os.os, g + 0x14000) : 0ull, s->os.fault ? " (access fault)" : "");
    }
    { /* ta-forms-report.md: the PB binding of record 0xf (TA queue), the three PM-list registers with what an encoded-field unit would read, the GTP buffer */
        const uint8_t *cf = (const uint8_t *)s->g.rnd.b[AGX_RB_CH_TA].va + AGX_KSM_PG_CFG;
        uint64_t b6e = 0, b76 = 0, pl[3] = {0, 0, 0}, gtp = 0;
        uint32_t b7e = 0, b82 = 0;
        static const uint32_t plr[3] = {0x1ca30, 0x16c38, 0x1ca28};

        for (unsigned b = 0; b < 8; b++) {
            b6e |= (uint64_t)cf[0x6e + b] << (8 * b);
            b76 |= (uint64_t)cf[0x76 + b] << (8 * b);
            gtp |= (uint64_t)ta[0x788 + b] << (8 * b);
        }
        for (unsigned b = 0; b < 4; b++) {
            b7e |= (uint32_t)cf[0x7e + b] << (8 * b);
            b82 |= (uint32_t)cf[0x82 + b] << (8 * b);
        }
        for (unsigned k = 0; k < 3; k++)
            (void)agx_rnd_list_value(k == 2 ? r3 : ta, k == 2, plr[k], 0, &pl[k]);
        LOG(s, "agxfw render ptr %s bind: rec0xf +6e %llx%s +76 %llx +7e %x +82 %x | pmlist 1ca30 %llx (enc-read %llx) 16c38 %llx (enc-read %llx) 1ca28 %llx (enc-read %llx) | gtp size %llx%s\n",
            when, (unsigned long long)b6e, b6e ? "" : " ZERO", (unsigned long long)b76, (unsigned)b7e, (unsigned)b82, (unsigned long long)pl[0], (unsigned long long)agx_rnd_hw_va(pl[0]),
            (unsigned long long)pl[1], (unsigned long long)agx_rnd_hw_va(pl[1]), (unsigned long long)pl[2], (unsigned long long)agx_rnd_hw_va(pl[2]), (unsigned long long)gtp, gtp ? "" : " ZERO");
    }
}

/* after a render fault: the fault pair and the PM / tiler registers the firmware's PM code uses (F0:0x1fc94 save 0x1c870, load 0x1c860, 0x18000 / 0x18030 / 0x18038,
 * 0x1e820 / 0x1e828; GFX1 0x10218, 0x1c858); register names beyond those addresses are not known */
static void rnd_log_te(struct agx_fwboot *s)
{
    static const uint32_t regs[] = {0xd8c0, 0xd8c8, 0x10218, 0x1c830, 0x1c858, 0x1c860, 0x1c870, 0x1c910, 0x1ca30, 0x16c38, 0x18030, 0x18038, 0x1e828};
    uint64_t g = s->g.dev.gfx_base;
    char line[300];
    size_t o = 0;

    if (!g)
        return;
    line[0] = 0;
    for (unsigned k = 0; k < sizeof regs / sizeof regs[0]; k++) {
        o = ap(line, o, sizeof line, " ");
        o = aphex(line, o, sizeof line, regs[k]);
        o = ap(line, o, sizeof line, "=");
        o = aphex(line, o, sizeof line, agx_rd64(&s->os.os, g + regs[k]));
    }
    LOG(s, "agxfw render te:%s%s\n", line, s->os.fault ? " (access fault)" : "");

    /* kind-3 recovery = GPU interrupt 0x10a10 bit 35 with source G+0x10a00 (F:0x23e9c); F:0x6780 and the kext's getFirstMMUFaultStatus select the fault bank with
     * d800 = (src >> 2 & 0xf) | (src & 3) << 18 and read d8c0 / d8c8; F:0x18a50 also reads d918 (bit 0 valid, ctx 22:17). Print the interrupt words, then every
     * bank whose d8c0..d938 window is non-zero; d800 is restored afterwards. Selector writes only. */
    {
        uint64_t sel0 = agx_rd64(&s->os.os, g + 0xd800);
        unsigned nz = 0;

        LOG(s, "agxfw render mmu: d800=%llx 10a00=%llx 10a08=%llx 10a10=%llx 10a18=%llx\n", (unsigned long long)sel0, (unsigned long long)agx_rd64(&s->os.os, g + 0x10a00),
            (unsigned long long)agx_rd64(&s->os.os, g + 0x10a08), (unsigned long long)agx_rd64(&s->os.os, g + 0x10a10), (unsigned long long)agx_rd64(&s->os.os, g + 0x10a18));
        for (unsigned b = 0; b < 64; b++) {
            uint64_t v[16];
            unsigned any = 0;

            agx_wr64(&s->os.os, g + 0xd800, (uint64_t)(b >> 2 & 0xf) | (uint64_t)(b & 3) << 18);
            for (unsigned k = 0; k < 16; k++) {
                v[k] = agx_rd64(&s->os.os, g + 0xd8c0 + 8 * k);
                any |= v[k] != 0;
            }
            if (!any)
                continue;
            nz++;
            line[0] = 0;
            o = 0;
            for (unsigned k = 0; k < 16; k++)
                if (v[k]) {
                    o = ap(line, o, sizeof line, " ");
                    o = aphex(line, o, sizeof line, 0xd8c0 + 8 * k);
                    o = ap(line, o, sizeof line, "=");
                    o = aphex(line, o, sizeof line, v[k]);
                }
            LOG(s, "agxfw render mmu bank src %u:%s\n", b, line);
            if (v[0] & 1) { /* kG17BifRequestorInfo kext: requestor = core << 4 | unit for cores 0..9 (the analysis report round 2) */
                static const char *const un[16] = {"DCMP", "UL1C", "CMP", "GSL1", "?", "VCE", "TE", "?", "VDM", "PPP", "IPF", "IPF_CPF", "VF", "VF_CPF", "ZLS", "?"};
                unsigned rq = (unsigned)(v[0] >> 9) & 0xff;

                LOG(s, "agxfw render mmu bank src %u: requestor 0x%x %s%u%s reason %u %s va 0x%llx\n", b, rq, rq < 0xa0 ? un[rq & 15] : "unit ", rq < 0xa0 ? rq >> 4 : rq,
                    rq < 0xa0 ? "" : " (not a per-core unit)", (unsigned)(v[0] >> 1) & 7, (v[0] >> 4 & 1) ? "read" : "write", (unsigned long long)(v[1] << 6));
            }
        }
        agx_wr64(&s->os.os, g + 0xd800, sel0);
        LOG(s, "agxfw render mmu: %u of 64 banks non-zero in d8c0..d938\n", nz);
    }
}

/* clear-fix-report.md: where the hardware is during a silent hang. Live GPU registers of the TA / VDM / UMA / USC-exec blocks (windows around the registers the TA, 3D
 * and compute lists write, so every read stays inside blocks we already program); only non-zero qwords are printed, before the kick and after the wait, so a diff shows
 * what the hardware moved (a stream pointer that advanced, a status word) and what the register lists left. Then the first four UMA descriptor slots. */
static void rnd_log_regwin(struct agx_fwboot *s, const char *when)
{
    static const uint32_t win[][2] = {{0x0d400, 0x0d4b0}, {0x10000, 0x10240}, {0x14000, 0x14100}, {0x14300, 0x14330}, {0x16c00, 0x16c48}, {0x18000, 0x18040},
                                      {0x1a040, 0x1a160}, {0x1a400, 0x1a560}, {0x1c000, 0x1c1c0}, {0x1c800, 0x1ca80},
                                      /* 3D list registers (trf-5: no 3D program ran even with unmapped background / end-of-tile pointers): did the list land? */
                                      {0x10780, 0x10800}, {0x15000, 0x15480}, {0x16000, 0x16480}};
    uint64_t g = s->g.dev.gfx_base;
    const volatile uint64_t *u = (const volatile uint64_t *)s->g.ksm.b[AGX_KSM_B_UMA].va;
    char line[300];
    size_t o = 0;
    unsigned n = 0;

    if (!g || s->os.fault)
        return;
    line[0] = 0;
    for (unsigned w = 0; w < sizeof win / sizeof win[0]; w++)
        for (uint32_t a = win[w][0]; a < win[w][1]; a += 8) {
            uint64_t v = agx_rd64(&s->os.os, g + a);

            if (!v)
                continue;
            o = ap(line, o, sizeof line, " ");
            o = aphex(line, o, sizeof line, a);
            o = ap(line, o, sizeof line, "=");
            o = aphex(line, o, sizeof line, v);
            if (++n % 8 == 0) {
                LOG(s, "agxfw render reg %s:%s\n", when, line);
                o = 0;
                line[0] = 0;
            }
        }
    LOG(s, "agxfw render reg %s:%s (%u non-zero)%s\n", when, line, n, s->os.fault ? " (access fault)" : "");
    for (unsigned sl = 0; u && sl < 4; sl++)
        LOG(s, "agxfw render uma %s slot %u: %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", when, sl, (unsigned long long)u[sl * 8], (unsigned long long)u[sl * 8 + 1],
            (unsigned long long)u[sl * 8 + 2], (unsigned long long)u[sl * 8 + 3], (unsigned long long)u[sl * 8 + 4], (unsigned long long)u[sl * 8 + 5], (unsigned long long)u[sl * 8 + 6],
            (unsigned long long)u[sl * 8 + 7]);
}


/* The read part of rnd_log_init's read-out, without a log line (also used by `render 19`, outside its timed interval). cls: 0..3 = agx_rnd_init_state (GATED / RESET / FULL / MIXED), or RND_INIT_NOREAD
 * (no GPU window, no firmware PB, an access fault) / RND_INIT_PARKED (idle-off and the firmware reports the GPU off: gpu_regs_ok says no register is read). The reads are the six
 * registers of rnd_log_init and the perf-state word; reading them while the GPU is gated is what the normal path does before every kick (rnd_run: rnd_log_init(s, "kick")) and a gated unit
 * reads 0 (agx_rnd_init_state); the one case where the monitor does not read is the idle-off parked one, and that guard (gpu_regs_ok) is applied here as well. */
#define RND_INIT_NOREAD 4u
#define RND_INIT_PARKED 5u
struct rnd_initrd {
    uint64_t r[6];
    uint32_t perf;
    unsigned cls;
};

static void rnd_init_sample(struct agx_fwboot *s, struct rnd_initrd *o)
{
    static const uint32_t six[6] = {0x10028, 0x10108, 0x15110, 0x10158, 0x1a100, 0x1c098};
    const volatile uint32_t *hw = s->g.fw.res[AGX_FWRES_T1].va ? (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW]) : NULL;
    const uint64_t g = s->g.dev.gfx_base;

    memset(o, 0, sizeof *o);
    o->cls = RND_INIT_NOREAD;
    if (!g || !hw || s->os.fault)
        return;
    if (!agx_gpu_regs_ok(&s->g)) { /* idle-off and parked: DRAM words only (guard-fmt-report.md) */
        o->cls = RND_INIT_PARKED;
        return;
    }
    for (unsigned k = 0; k < 6; k++)
        o->r[k] = agx_rd64(&s->os.os, g + six[k]);
    o->perf = agx_rd32(&s->os.os, g + 0xd4c004);
    o->cls = agx_rnd_init_state(o->r[1], o->r[2], o->r[3], o->r[0]);
}

/* the analysis report: one line that says which hardware configuration the pass runs in. GFX1's power-on (F1:0xf950) goes to perf state PB+0xa4; with 0 its
 * init sequence F1:0x9c7c misses the gated core registers and they keep their reset values (TE / ISP base registers 0x10108 / 0x15110 without bit 0, 0x10158 = 0,
 * the two force-on fields of 0x10028 set). Reads only; the extra registers are the init sequence's other writes in the same units that the window dump does not cover. */
static void rnd_log_init(struct agx_fwboot *s, const char *when)
{
    static const uint32_t extra[] = {0x10258, 0x14820, 0x14898, 0x1a038, 0x1a040, 0x1a048, 0x1a050, 0x1c058, 0xc138, 0xd8e8};
    const volatile uint32_t *hw = s->g.fw.res[AGX_FWRES_T1].va ? (const volatile uint32_t *)((const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW]) : NULL;
    uint64_t g = s->g.dev.gfx_base;
    struct rnd_initrd x;
    const uint64_t *r = x.r;
    char line[300];
    size_t o = 0;

    rnd_init_sample(s, &x);
    if (x.cls == RND_INIT_NOREAD)
        return;
    if (x.cls == RND_INIT_PARKED) {
        LOG(s, "agxfw render init %s: PB+a4 %x +38 %x +78 %x | GPU parked, registers not read\n", when, (unsigned)hw[AGX_FWINIT_HW_ON_STATE / 4], (unsigned)hw[0x38 / 4],
            (unsigned)hw[0x78 / 4]);
        return;
    }
    LOG(s, "agxfw render init %s: PB+a4 %x +38 %x +78 %x | 10028=%llx 10108=%llx 15110=%llx 10158=%llx 1a100=%llx 1c098=%llx | perf_state %x | %s | DEPT_3D %u own %u\n", when,
        (unsigned)hw[AGX_FWINIT_HW_ON_STATE / 4], (unsigned)hw[0x38 / 4], (unsigned)hw[0x78 / 4], (unsigned long long)r[0], (unsigned long long)r[1], (unsigned long long)r[2],
        (unsigned long long)r[3], (unsigned long long)r[4], (unsigned long long)r[5], (unsigned)x.perf, agx_rnd_init_state_name(x.cls),
        (unsigned)(s->g.rnd.cfg.set[AGX_RK_DEPT_3D] ? s->g.rnd.cfg.v[AGX_RK_DEPT_3D] : agx_rnd_knob_default(AGX_RK_DEPT_3D)),
        (unsigned)(s->g.rnd.cfg.set[AGX_RK_DEPT_3D_OWN] ? s->g.rnd.cfg.v[AGX_RK_DEPT_3D_OWN] : agx_rnd_knob_default(AGX_RK_DEPT_3D_OWN)));
    line[0] = 0;
    for (unsigned k = 0; k < sizeof extra / sizeof extra[0]; k++) {
        o = ap(line, o, sizeof line, " ");
        o = aphex(line, o, sizeof line, extra[k]);
        o = ap(line, o, sizeof line, "=");
        o = aphex(line, o, sizeof line, agx_rd64(&s->os.os, g + extra[k]));
    }
    LOG(s, "agxfw render init %s:%s\n", when, line);
}
#else
#define rnd_log_init(s, when) ((void)0)
#define rnd_log_ptrs(s, when) ((void)0)
#define rnd_log_te(s) ((void)0)
#define rnd_log_regwin(s, when) ((void)0)
#endif /* AGX_DIAG */

/* clear-nothing-report.md: what the GPU / firmware wrote. MEMSCAN hashes every render buffer and replay segment in 256-byte chunks before the kick; after the run the
 * changed ranges are printed per buffer with the first words of the first range. */
#if AGX_DIAG
static const char *const rnd_bufname[AGX_RB_COUNT] = {"KQ_TA", "KQ_3D", "CH_TA", "CH_3D", "TA", "3D", "PMS", "PML", "PMB", "RTM", "STREAM", "CSW", "ARR", "RT", "USER", "OPB"};
#endif

static uint64_t rnd_knob(const struct agx_fwboot *s, unsigned id) { return s->g.rnd.cfg.set[id] ? s->g.rnd.cfg.v[id] : agx_rnd_knob_default(id); }

#if AGX_DIAG
static void rnd_snap_take(struct agx_fwboot *s)
{
    uint32_t need = 0, at = 0;

    s->rnd_snapped = 0;
    if (!rnd_knob(s, AGX_RK_MEMSCAN))
        return;
    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        need += agx_rnd_snap_n(s->g.rnd.b[i].bytes);
    if (s->g.rnd.rpl.on)
        need += agx_rnd_snap_n(s->g.rnd.rpl.stage_bytes);
    if (need > s->rnd_snap_cap) {
        if (s->rnd_snap)
            agx_free_coherent(&s->os.os, s->rnd_snap, s->rnd_snap_cap * 4u);
        s->rnd_snap = agx_alloc_coherent(&s->os.os, need * 4u, 0x4000, &s->rnd_snap_pa);
        s->rnd_snap_cap = s->rnd_snap ? need : 0;
        if (!s->rnd_snap) {
            LOG(s, "agxfw render mem: no memory for %u chunk hashes: scan off\n", (unsigned)need);
            return;
        }
    }
    for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
        agx_rnd_snap(s->g.rnd.b[i].va, s->g.rnd.b[i].bytes, s->rnd_snap + at);
        at += agx_rnd_snap_n(s->g.rnd.b[i].bytes);
    }
    if (s->g.rnd.rpl.on)
        agx_rnd_snap(s->g.rnd.rpl.stage, s->g.rnd.rpl.stage_bytes, s->rnd_snap + at);
    s->rnd_snapped = 1;
}

#else
#define rnd_snap_take(s) ((void)0)
#define rnd_snap_report(s) ((void)0)
#endif
static uint32_t rd32p(const volatile uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

#if AGX_DIAG
static void rnd_snap_line(struct agx_fwboot *s, const char *name, uint64_t gpu, const uint8_t *p, uint32_t bytes, const uint32_t *h, uint32_t *total)
{
    uint32_t rng[6][2];
    unsigned n = 0;
    uint32_t c = agx_rnd_snap_diff(p, bytes, h, rng, 6, &n);
    char line[200];
    size_t o = 0;

    if (!c)
        return;
    *total += c;
    line[0] = 0;
    for (unsigned k = 0; k < n; k++) {
        o = ap(line, o, sizeof line, " +");
        o = aphex(line, o, sizeof line, rng[k][0]);
        o = ap(line, o, sizeof line, "..+");
        o = aphex(line, o, sizeof line, rng[k][0] + rng[k][1]);
    }
    p += rng[0][0];
    LOG(s, "agxfw render mem: %s gpu 0x%llx: %u of %u chunks changed:%s | first: %08x %08x %08x %08x\n", name, (unsigned long long)gpu, (unsigned)c, (unsigned)agx_rnd_snap_n(bytes), line,
        (unsigned)rd32p(p), (unsigned)rd32p(p + 4), (unsigned)rd32p(p + 8), (unsigned)rd32p(p + 12));
}

/* `agxfw render 0xff0e`: read-out of the replay segment that holds captured VA va, from the stage (the private MSAA surface has no other read path).
 * len 0: per 4 KiB of the segment the count of non-zero words and the first / last non-zero word; else hex of len bytes (max 0x1000) from va, non-zero 32-byte lines only. */
static int rnd_seg_hex(struct agx_fwboot *s, uint64_t va, uint64_t len)
{
    unsigned i;

    for (i = 0; s->g.rnd.rpl.on && i < s->g.rnd.rpl.nseg; i++)
        if (va - s->g.rnd.rpl.src[i] < s->g.rnd.rpl.size[i])
            break;
    if (!s->g.rnd.rpl.on || i >= s->g.rnd.rpl.nseg) {
        LOG(s, "agxfw render seg: refused: no replay segment holds va 0x%llx\n", (unsigned long long)va);
        return 1;
    }
    const uint8_t *seg = (const uint8_t *)s->g.rnd.rpl.stage + s->g.rnd.rpl.off[i];
    const uint32_t sz = s->g.rnd.rpl.size[i], at = (uint32_t)(va - s->g.rnd.rpl.src[i]) & ~0x1fu;
    unsigned nzl = 0;

    agx_dcache_clean(&s->os.os, seg, sz);
    if (!len) {
        for (uint32_t p = 0; p < sz; p += 0x1000) {
            uint32_t nz = 0, first = 0, last = 0, fo = 0, lo = 0;

            for (uint32_t o = p; o < p + 0x1000 && o + 4 <= sz; o += 4) {
                const uint32_t v = rd32p(seg + o);

                if (!v)
                    continue;
                if (!nz++) {
                    first = v;
                    fo = o;
                }
                last = v;
                lo = o;
            }
            LOG(s, "agxfw render seg %u (va 0x%llx) +%05x: %u non-zero words, first +%05x %08x, last +%05x %08x\n", i, (unsigned long long)s->g.rnd.rpl.src[i], (unsigned)p,
                (unsigned)nz, (unsigned)fo, (unsigned)first, (unsigned)lo, (unsigned)last);
        }
        return 0;
    }
    if (len > 0x1000)
        len = 0x1000;
    if (at + len > sz)
        len = sz - at;
    for (uint64_t r = 0; r + 32 <= len; r += 32) {
        const uint8_t *w = seg + at + r;
        uint32_t v[8], any = 0;

        for (unsigned k = 0; k < 8; k++)
            any |= v[k] = rd32p(w + 4 * k);
        if (!any)
            continue;
        nzl++;
        LOG(s, "agxfw render seg %u +%05llx: %08x %08x %08x %08x %08x %08x %08x %08x\n", i, (unsigned long long)(at + r), (unsigned)v[0], (unsigned)v[1], (unsigned)v[2],
            (unsigned)v[3], (unsigned)v[4], (unsigned)v[5], (unsigned)v[6], (unsigned)v[7]);
    }
    LOG(s, "agxfw render seg %u (va 0x%llx, %u bytes) +%x len 0x%llx: %u non-zero line(s)\n", i, (unsigned long long)s->g.rnd.rpl.src[i], (unsigned)sz, (unsigned)at,
        (unsigned long long)len, nzl);
    return 0;
}

static void rnd_snap_report(struct agx_fwboot *s)
{
    uint32_t at = 0, total = 0;

    if (!s->rnd_snapped)
        return;
    for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
        rnd_snap_line(s, rnd_bufname[i], s->g.rnd.b[i].gpu, s->g.rnd.b[i].va, s->g.rnd.b[i].bytes, s->rnd_snap + at, &total);
        at += agx_rnd_snap_n(s->g.rnd.b[i].bytes);
    }
    if (s->g.rnd.rpl.on)
        for (unsigned i = 0; i < s->g.rnd.rpl.nseg; i++)
            rnd_snap_line(s, "rpl seg", s->g.rnd.rpl.src[i], (const uint8_t *)s->g.rnd.rpl.stage + s->g.rnd.rpl.off[i], s->g.rnd.rpl.size[i], s->rnd_snap + at + s->g.rnd.rpl.off[i] / AGX_RND_SNAP_CHUNK, &total);
    LOG(s, "agxfw render mem: %u chunk(s) of 256 bytes changed in all\n", (unsigned)total);
}

#endif /* AGX_DIAG */

/* replayed render target (clear-nothing-report.md): the storage words and the tag plane behind them (macOS r_clear after the pass: 128 clear-colour words, 128 tag bytes 03) */
static void rnd_log_rt_replay(struct agx_fwboot *s)
{
    const uint32_t sto = (uint32_t)(rnd_knob(s, AGX_RK_RT_W) * rnd_knob(s, AGX_RK_RT_H) * 4);
    const uint8_t *rt = (const uint8_t *)s->g.rnd.rpl.stage + s->g.rnd.rpl.rt_off;
    struct agx_rnd_tag_res t;
    struct agx_rnd_rt_res rr;

    if (sto >= s->g.rnd.rpl.rt_bytes)
        return;
    agx_rnd_rt_check(rt, sto, (uint32_t)rnd_knob(s, AGX_RK_RT_SENTINEL), (uint32_t)rnd_knob(s, AGX_RK_CLEAR_RGBA), &rr);
    agx_rnd_tag_check(rt + sto, sto / 128, &t);
    LOG(s, "agxfw render rpl: tags %u: %u 7f %u 03 %u 0 %u other, first %08x; storage %u clear %u sentinel %u other\n", (unsigned)t.bytes, (unsigned)t.t7f, (unsigned)t.t03,
        (unsigned)t.zero, (unsigned)t.other, (unsigned)rd32p(t.first), (unsigned)rr.clear, (unsigned)rr.sentinel, (unsigned)rr.other);
}

static int rnd_tri_verdict(struct agx_fwboot *s);

/* what one agx_fwboot_recover call cost, measured with the monitor's counter (cnt_now / cnt_freq); log_ticks = the part of it spent writing log lines to the console (el2_log, io->line; the lines
 * muted by `log_mute` cost nothing and are counted in `muted`). The recover function prints many lines and has no quiet switch of its own; the monitor's service-mode mute (`os.log_mute`)
 * would hide them, which a measurement run does not want, so the two parts are reported instead. */
struct rec_time {
    uint64_t ticks, log_ticks;
    unsigned lines, muted;
    _Bool ran; /* agx_fwboot_recover was called */
};

static uint64_t rec_clk(void) { return cnt_now(); }

/* "1234.567" from ticks (microseconds, three decimals), into out; integer arithmetic only */
static void rec_us(char *out, size_t cap, uint64_t ticks)
{
    const uint64_t ns = ticks * 1000000000ull / cnt_freq(), w = ns / 1000;
    char d[24];
    unsigned n = 0, o = 0, f = (unsigned)(ns % 1000);
    uint64_t x = w;

    do
        d[n++] = (char)('0' + x % 10);
    while ((x /= 10) != 0 && n < sizeof d);
    while (n && o + 5 < cap)
        out[o++] = d[--n];
    out[o++] = '.';
    out[o++] = (char)('0' + f / 100);
    out[o++] = (char)('0' + f / 10 % 10);
    out[o++] = (char)('0' + f % 10);
    out[o] = 0;
}

/* the task notes (hardware f9-18): after a render job with partial renders the next render job of the boot gets no TA stamp; `agxfw recover 1` between
 * the two cures it (the firmware resets the GPU side; GPU registers such as 0x1c940 keep the partial-render state otherwise). Refined rule (the task notes "Context
 * separation", lists V0..V9 on 4358cd56): it is the FIRST TA job kicked after the partial-render job that hangs, in any context and on any queue (same instance, another user
 * context, context 0), and the job after that one runs. The monitor runs the recovery itself after such a job (`agxfw render 22`, default ON and quiet since 0d3cce5a: hardware
 * regression of 394 sets on 0d3cce5a / 03bedf20, 9 sets with 143 partial renders, every recovery COMPLETE in about 2.7 ms and every following job ran, the task notes), between jobs
 * only (level 1 kills jobs in flight: not for the multi tests of `render 20 <test>`, which observe the hang on purpose).
 * The recover call is timed (counter ticks, microseconds in the line, with the console-write part and the line counts); *rt gets the numbers when not NULL (zero when no recovery ran).
 * The recovery's own lines are muted unless `render 22 2` (s->rnd_rec_partial 3): on the console they cost 2.3 s against 1.9 ms for the handshake.
 * Returns 1 when a recovery ran and completed, 0 when none was due, -1 when it was due and failed.
 * Merge with a development stream: the decision and the handshake are the core's agx_gpu_partial_recover (the one implementation, also used by agx_gpu_submit_render and the driver);
 * this function reads S1 +0x70, passes the monitor's recovery hooks (the `agxfw recover` lines) and prints its own lines (prefix `who`, the times, the mute) through struct
 * agx_gpu_prec_hooks. The core's own callers in the monitor (`render 20 0`, `render 23`: agx_gpu_submit_render[_ctx]) get the same hooks through g->prec_obs (rec_part_hooks). */
struct rec_part {
    struct agx_fwboot *s;
    const char *who;
    struct rec_time *rt;
    struct rec_time z;
    struct rec_ctx rc;
    struct agx_gpu_hooks rh;
    uint64_t t0;
    unsigned lines0, muted0;
    _Bool mute0;
};

static void rec_part_busy(void *ctx, uint32_t n, uint32_t st)
{
    struct rec_part *x = ctx;

    LOG(x->s, "%s: partial-render recovery NOT run: %u partial render(s) but the recovery handshake state is %u, not 0\n", x->who, (unsigned)n, (unsigned)st);
}

static void rec_part_before(void *ctx)
{
    struct rec_part *x = ctx;
    struct agx_fwboot *s = x->s;

    x->lines0 = s->os.log_lines;
    x->muted0 = s->os.log_muted;
    s->os.log_ticks = 0;
    s->os.log_clk = rec_clk;
    x->mute0 = s->os.log_mute;
    if (s->rnd_rec_partial != 3)
        s->os.log_mute = 1; /* the recovery's own lines cost 2.3 s on the console against 1.9 ms for the handshake (hardware x1b): counted, not written */
    x->t0 = cnt_now();
}

static void rec_part_after(void *ctx, uint32_t n, int rc)
{
    struct rec_part *x = ctx;
    struct agx_fwboot *s = x->s;
    struct rec_time *rt = x->rt;
    const uint64_t t1 = cnt_now();
    char tot[32], lg[32];

    s->os.log_mute = x->mute0;
    s->os.log_clk = NULL;
    rt->ran = 1;
    rt->ticks = t1 - x->t0;
    rt->log_ticks = s->os.log_ticks;
    rt->lines = s->os.log_lines - x->lines0;
    rt->muted = s->os.log_muted - x->muted0;
    rec_us(tot, sizeof tot, rt->ticks);
    rec_us(lg, sizeof lg, rt->log_ticks);
    s->rnd_rec_partial_n += rc == 0;
    LOG(s, "%s: partial-render recovery: the job had %u partial render(s) (S1 +0x70): agxfw recover level 1 %s (%u so far in this boot), took %s us (of it console log output %s us in %u printed line(s), %u muted)%s\n", x->who,
        (unsigned)n, rc == 0 ? "COMPLETE" : "FAILED", (unsigned)s->rnd_rec_partial_n, tot, lg, rt->lines, rt->muted,
        rc == 0 || s->rnd_rec_partial == 3 ? "" : "; its lines were muted: `agxfw render 22 2` prints them");
}

/* the monitor's observer of agx_gpu_partial_recover: x and ph live in the caller's frame for the duration of the call */
static void rec_part_hooks(struct agx_fwboot *s, const char *who, struct rec_time *rt, struct rec_part *x, struct agx_gpu_prec_hooks *ph)
{
    *x = (struct rec_part){0};
    x->s = s;
    x->who = who;
    x->rt = rt != NULL ? rt : &x->z;
    x->rc.s = s;
    x->rh = (struct agx_gpu_hooks){rec_wait_begin, rec_pw_step, &s->drained, rec_event, &x->rc};
    *ph = (struct agx_gpu_prec_hooks){&x->rh, rec_part_busy, rec_part_before, rec_part_after, x};
}

static int rnd_rec_partial(struct agx_fwboot *s, const char *who, struct rec_time *rt)
{
    const volatile uint8_t *pms = (const volatile uint8_t *)s->g.rnd.b[AGX_RB_PMS].va;
    struct rec_time z = {0, 0, 0, 0, 0};
    struct rec_part x;
    struct agx_gpu_prec_hooks ph;
    uint32_t n;

    if (rt == NULL)
        rt = &z;
    *rt = z;
    if (s->rnd_rec_partial == 1 || pms == NULL || (n = rd32p(pms + AGX_RND_PM_S1 + 0x70)) == 0) /* 0 = never set = ON quiet (the default), 1 = off, 2 = on quiet, 3 = on with the recovery's own lines */
        return 0;
    rec_part_hooks(s, who, rt, &x, &ph);
    switch (agx_gpu_partial_recover(&s->g, n, &ph)) {
    case AGX_PREC_DONE:
        return 1;
    case AGX_PREC_NONE:
        return 0;
    default:
        return -1;
    }
}

#ifdef AGX_HOST_TEST
int agx_test_rec_partial(struct agx_fwboot *s, const char *who) { return rnd_rec_partial(s, who, NULL); }
#endif

/* tri-3d-empty-report.md: when each stamp and the firmware's type-4 arrived (ms into the poll, -1 = not seen) */
struct rnd_order { int ta, r3, t4; };

#if AGX_DIAG
static uint64_t rd64p(const volatile uint8_t *p) { return (uint64_t)rd32p(p + 4) << 32 | rd32p(p); }
#endif

static void rnd_order_note(struct agx_fwboot *s, struct rnd_order *o, uint32_t t, uint32_t faults0)
{
    const volatile uint32_t *st = (const volatile uint32_t *)s->g.ksm.b[AGX_KSM_B_STAMP].va;

    if (st && o->ta < 0 && st[rnd_knob(s, AGX_RK_Q_TA)] == s->g.rnd.val_ta)
        o->ta = (int)t;
    if (st && o->r3 < 0 && s->rnd_which == 2 && st[rnd_knob(s, AGX_RK_Q_3D)] == s->g.rnd.val_3d)
        o->r3 = (int)t;
    if (o->t4 < 0 && s->g.fwr.faults != faults0)
        o->t4 = (int)t;
}

/* After the 3D stamp: what tells whether the 3D processed tiles. The firmware's recovery packet (F:0x6780:664-670 writes it before the type-4 event),
 * the 3D kick entry as the firmware left it (+0x148 list selector: 0 normal, 1/2 partial, 3 final, F:0x18628 / F:0x1896c; list words with counts),
 * the 3D record words the firmware's TA-end path uses (+0x20f0, +0x2160 kick slot, +0x220d state), S2 +0x54 (partial-pass count) / +0x5c (3D entry),
 * and the region headers the TA wrote (first entries, how many are non-zero, the first tile-list words they point at). Reads only. */
#if AGX_DIAG
static void rnd_log_3d(struct agx_fwboot *s, const struct rnd_order *o, uint32_t faults0)
{
    const volatile uint8_t *r3 = (const volatile uint8_t *)s->g.rnd.b[AGX_RB_3D].va;
    const uint8_t *kq = (const uint8_t *)s->g.rnd.b[AGX_RB_KQ_3D].va;
    const uint8_t *pms = (const uint8_t *)s->g.rnd.b[AGX_RB_PMS].va, *rtm = (const uint8_t *)s->g.rnd.b[AGX_RB_RTM].va;
    struct agx_fwr_recovery rc;

    LOG(s, "agxfw render order: TA stamp %d ms, 3D stamp %d ms, type-4 %d ms (%u new; -1 = not seen)\n", o->ta, o->r3, o->t4, (unsigned)(s->g.fwr.faults - faults0));
    for (uint32_t off = AGX_E730_RCV_FLAG & ~63u; off < AGX_E730_RCV_B8 + 8; off += 64)
        agx_gpu_rec_sync(&s->g, off);
    agx_fwr_recovery_decode((const void *)rec_blk(s), &rc);
    LOG(s, "agxfw render rcv: flag %x cmd %x kind %u (class %u) select %llx busy %llx (regs 0xc0d8 | 0xc0b0 | 0xc0c8)\n", (unsigned)rc.flag, (unsigned)rc.a8, (unsigned)rc.kind,
        (unsigned)rc.kind_class, (unsigned long long)rc.select_src, (unsigned long long)rc.b8);
    if (kq && r3 && s->rnd_which == 2) {
        const uint8_t *e = kq + (s->g.rnd.last_3d_ts & 0xff) * AGX_KSM_ENTRY_BYTES;
        uint64_t lw[4];

        agx_dcache_clean(&s->os.os, e, AGX_KSM_ENTRY_BYTES);
        for (unsigned i = 0; i < 4; i++)
            lw[i] = rd64p(e + 0x150 + 8 * i);
        LOG(s, "agxfw render 3d kick: w0 %llx +10 %llx +20 %llx sel %u | L0 %llx n %u L1 %llx n %u L2 %llx n %u L3 %llx n %u\n", (unsigned long long)rd64p(e),
            (unsigned long long)rd64p(e + 0x10), (unsigned long long)rd64p(e + 0x20), (unsigned)(e[0x148] & 3), (unsigned long long)agx_rnd_lw_va(lw[0]), agx_rnd_lw_count(lw[0]),
            (unsigned long long)agx_rnd_lw_va(lw[1]), agx_rnd_lw_count(lw[1]), (unsigned long long)agx_rnd_lw_va(lw[2]), agx_rnd_lw_count(lw[2]),
            (unsigned long long)agx_rnd_lw_va(lw[3]), agx_rnd_lw_count(lw[3]));
        LOG(s, "agxfw render 3d rec: +80 %u +82 %u +84 %u +88 %u | +8a %u +20f0 %x +2160 %llx +220d %u\n", (unsigned)(r3[0x80] | r3[0x81] << 8), (unsigned)(r3[0x82] | r3[0x83] << 8),
            (unsigned)(r3[0x84] | r3[0x85] << 8), (unsigned)(r3[0x88] | r3[0x89] << 8), (unsigned)(r3[0x8a] | r3[0x8b] << 8), (unsigned)rd32p(r3 + 0x20f0),
            (unsigned long long)((uint64_t)rd32p(r3 + 0x2164) << 32 | rd32p(r3 + 0x2160)), (unsigned)r3[0x220d]);
    }
    if (pms)
        LOG(s, "agxfw render s2: +54 %x (partial passes) +5c %llx (3D entry) | S1 +70 %x (TA suspends, F:0x16828 state 7) +74 %x (partial 3D passes done, F:0x1896c) +78 %x (TA resumes, state 4)"
               " | 3D rec +20f4 %x (partial passes at the final completion, F:0xbfd8) | save %llx %llx %llx (TE 0x1c980 / 0x1c988 / 0x1ca38)\n",
            (unsigned)rd32p(pms + AGX_RND_PM_S2 + 0x54), (unsigned long long)rd64p(pms + AGX_RND_PM_S2 + 0x5c), (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x70),
            (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x74), (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x78), r3 ? (unsigned)rd32p(r3 + 0x20f4) : 0u,
            (unsigned long long)rd64p(pms + AGX_RND_PM_B8), (unsigned long long)rd64p(pms + AGX_RND_PM_B8 + 8), (unsigned long long)rd64p(pms + AGX_RND_PM_B8 + 16));
    if (pms && s->g.rnd.b[AGX_RB_TA].va && s->g.rnd.b[AGX_RB_KQ_TA].va) {
        /* the analysis report: the TA context-store (kind 2) completion of a partial render: F:0xbfd8 sets TA rec +0x42 = 1 and the TA kick's list count := rec +0x3c
         * (the resume tail 0xa738 / 0x1c880 / 0x1c898), after F:0x1e8d8 read the UMA pool state at rec +0x92e; that state's +0x74 counts the completions the firmware
         * handled with it (F:0x1e06c); the PM scene state words (PM_SS) */
        const uint8_t *ta = (const uint8_t *)s->g.rnd.b[AGX_RB_TA].va, *e = (const uint8_t *)s->g.rnd.b[AGX_RB_KQ_TA].va + (s->g.rnd.last_ta_ts & 0xff) * AGX_KSM_ENTRY_BYTES;
        const uint8_t *pl = (const uint8_t *)s->g.rnd.b[AGX_RB_PML].va;

        agx_dcache_clean(&s->os.os, e, AGX_KSM_ENTRY_BYTES);
        LOG(s, "agxfw render uma st: TA +92e %llx (+74 %x +64 %x) 3D +21c8 %llx (+74 %x) | TA +38 %u +3c %u +42 %u kick n %u (+42 1 and n = +3c: context-stored and re-kicked with the resume tail)\n",
            (unsigned long long)rd64p(ta + 0x92e), (unsigned)rd32p(pms + AGX_RND_PM_UMAST + 0x74), (unsigned)rd32p(pms + AGX_RND_PM_UMAST + 0x64),
            r3 ? (unsigned long long)rd64p(r3 + 0x21c8) : 0ull, (unsigned)rd32p(pms + AGX_RND_PM_UMAST3 + 0x74), (unsigned)(ta[0x38] | ta[0x39] << 8),
            (unsigned)(ta[0x3c] | ta[0x3d] << 8), (unsigned)(ta[0x42] | ta[0x43] << 8), agx_rnd_lw_count(rd64p(e + 0x150)));
        if (pl)
            LOG(s, "agxfw render pm ss: S2+28 %llx | PML+%x: %08x %08x %08x %08x %08x %08x | list[0..3] %08x %08x %08x %08x\n", (unsigned long long)rd64p(pms + AGX_RND_PM_S2 + 0x28),
                (unsigned)AGX_RND_PML_SS, (unsigned)rd32p(pl + AGX_RND_PML_SS), (unsigned)rd32p(pl + AGX_RND_PML_SS + 4), (unsigned)rd32p(pl + AGX_RND_PML_SS + 8),
                (unsigned)rd32p(pl + AGX_RND_PML_SS + 12), (unsigned)rd32p(pl + AGX_RND_PML_SS + 16), (unsigned)rd32p(pl + AGX_RND_PML_SS + 20), (unsigned)rd32p(pl + 0x1000),
                (unsigned)rd32p(pl + 0x1004), (unsigned)rd32p(pl + 0x1008), (unsigned)rd32p(pl + 0x100c));
    }
    if (pms && s->g.rnd.b[AGX_RB_PML].va && rd32p(pms + AGX_RND_PM_S1 + 0x70)) {
        /* render-open3-report.md item 3 (a partial pass happened): the whole PM page ring (S1+0x34 u32 page numbers at PML+0x1000: what the partial 3D handed back), the
         * TE's counter slot PML+0 (S2+0) and the two TA context-store record sets of the user allocation (macOS: set A at U45+0x680 / +0x1680, set B at U45+0x3a0 /
         * +0x1000; the 3D resume reads one of them) */
        const volatile uint8_t *pl = (const volatile uint8_t *)s->g.rnd.b[AGX_RB_PML].va;
        uint32_t np = rd32p(pms + AGX_RND_PM_S1 + 0x34), cap = (s->g.rnd.b[AGX_RB_PML].bytes - 0x1000) / 4, base = (uint32_t)(s->g.rnd.b[AGX_RB_PMB].gpu >> 15), moved = 0;

        if (np > cap)
            np = cap;
        for (uint32_t i = 0; i < np; i++)
            moved += rd32p(pl + 0x1000 + 4 * i) != base + i;
        LOG(s, "agxfw render pm ring: PML+0 %x | %u entries, %u not in the initial order (page base %x)\n", (unsigned)rd32p(pl), (unsigned)np, (unsigned)moved, (unsigned)base);
        for (uint32_t i = 0; i < np && i < 64; i += 16) {
            char line[200];
            size_t o = 0;

            for (uint32_t k = i; k < i + 16 && k < np; k++)
                o = ap(line, o, sizeof line, " "), o = aphex(line, o, sizeof line, rd32p(pl + 0x1000 + 4 * k) - base);
            line[o < sizeof line ? o : sizeof line - 1] = 0;
            LOG(s, "agxfw render pm ring [%u..]: (page - base)%s\n", (unsigned)i, line);
        }
        if (s->g.rnd.rpl.on) {
            static const uint16_t cso[5] = {0x3a0, 0x680, 0x980, 0x1000, 0x1680};
            const uint64_t u45 = rnd_knob(s, AGX_RK_U45);

            for (unsigned k = 0; k < 5; k++) {
                const volatile uint8_t *c = (const volatile uint8_t *)agx_rnd_rpl_at(&s->g.rnd, u45 + cso[k], 32);

                if (c)
                    LOG(s, "agxfw render csw +%x: %08x %08x %08x %08x %08x %08x %08x %08x\n", (unsigned)cso[k], (unsigned)rd32p(c), (unsigned)rd32p(c + 4),
                        (unsigned)rd32p(c + 8), (unsigned)rd32p(c + 12), (unsigned)rd32p(c + 16), (unsigned)rd32p(c + 20), (unsigned)rd32p(c + 24), (unsigned)rd32p(c + 28));
            }
        }
    }
    if (kq && r3 && s->rnd_which == 2) { /* F:0x18628 appends three entries to list 1 / 2 and raises only the kick-word count: print what lies past the record's count */
        const uint8_t *e = kq + (s->g.rnd.last_3d_ts & 0xff) * AGX_KSM_ENTRY_BYTES;

        for (unsigned i = 1; i < 3; i++) {
            unsigned have = (unsigned)(r3[AGX_3D_LIST_OFF(i) + 0x708] | r3[AGX_3D_LIST_OFF(i) + 0x709] << 8), kick = agx_rnd_lw_count(rd64p(e + 0x150 + 8 * i));

            if (kick > have && have + 3 <= 0x700 / 12)
                for (unsigned k = have; k < have + 3; k++)
                    LOG(s, "agxfw render list %u +%u: reg %x value %llx\n", i, k, (unsigned)rd32p(r3 + AGX_3D_LIST_OFF(i) + 12 * k),
                        (unsigned long long)rd64p(r3 + AGX_3D_LIST_OFF(i) + 12 * k + 4));
        }
    }
    if (rtm) {
        static const char *const nm[2] = {"A", "B"};
        const uint64_t off[2] = {rnd_knob(s, AGX_RK_RA_OFF), rnd_knob(s, AGX_RK_RB_OFF)};
        const uint64_t pg = s->g.rnd.b[AGX_RB_PMB].gpu, pn = s->g.rnd.b[AGX_RB_PMB].bytes;

        for (unsigned k = 0; k < 2; k++) {
            uint64_t e[4] = {0, 0, 0, 0}, p;
            unsigned nz;
            const uint8_t *w = NULL;

            if (off[k] + 0x140 > s->g.rnd.b[AGX_RB_RTM].bytes)
                continue;
            nz = agx_rnd_rgn_decode(rtm + off[k], 0x140, e, 4); /* 64 entries */
            p = e[0] & ~0x7fffull;
            if (p >= pg && p - pg + 16 <= pn)
                w = (const uint8_t *)s->g.rnd.b[AGX_RB_PMB].va + (p - pg);
            else if (p >= pg + 0x1000000000ull && p - pg - 0x1000000000ull + 16 <= pn) /* the PML_F_PG 2 alias */
                w = (const uint8_t *)s->g.rnd.b[AGX_RB_PMB].va + (p - pg - 0x1000000000ull);
            else if (p + 0x1000000000ull >= pg && p + 0x1000000000ull - pg + 16 <= pn) /* the PML_F_PG 3 alias */
                w = (const uint8_t *)s->g.rnd.b[AGX_RB_PMB].va + (p + 0x1000000000ull - pg);
            LOG(s, "agxfw render rgn %s: +%llx: %u of 64 entries non-zero; [0] %010llx [1] %010llx [2] %010llx [3] %010llx | list at %llx: %08x %08x %08x %08x%s\n", nm[k],
                (unsigned long long)off[k], nz, (unsigned long long)e[0], (unsigned long long)e[1], (unsigned long long)e[2], (unsigned long long)e[3], (unsigned long long)p,
                w ? (unsigned)rd32p(w) : 0, w ? (unsigned)rd32p(w + 4) : 0, w ? (unsigned)rd32p(w + 8) : 0, w ? (unsigned)rd32p(w + 12) : 0, w ? "" : " (outside PMB)");
        }
    }
    if (rtm && pms && rd32p(pms + AGX_RND_PM_S1 + 0x70)) {
        /* the analysis report round 2 (a partial pass happened): every region A entry (5 bytes: VA | flags in bits 1:0), the bytes at the first four list
         * positions, how full every PM page is (last non-zero byte, in 0x100 units; meaningless with PMB_FILL), and the TA's tail / cluster buffers */
        const uint64_t ra = rnd_knob(s, AGX_RK_RA_OFF), pg = s->g.rnd.b[AGX_RB_PMB].gpu, pn = s->g.rnd.b[AGX_RB_PMB].bytes;
        const uint8_t *pmb = (const uint8_t *)s->g.rnd.b[AGX_RB_PMB].va;
        uint64_t e[64];
        char line[16 * 12 + 1];
        size_t o;

        if (ra + 0x140 <= s->g.rnd.b[AGX_RB_RTM].bytes) {
            unsigned f[4] = {0, 0, 0, 0};

            for (unsigned i = 0; i < 64; i++)
                e[i] = 0;
            (void)agx_rnd_rgn_decode(rtm + ra, 0x140, e, 64);
            for (unsigned i = 0; i < 64; i++)
                f[e[i] & 3]++;
            LOG(s, "agxfw render rgn A flags: %u x 0, %u x 1, %u x 2, %u x 3 (64 entries)\n", f[0], f[1], f[2], f[3]);
            for (unsigned i = 0; i < 64; i += 8) {
                o = 0;
                line[0] = 0;
                for (unsigned k = 0; k < 8; k++) {
                    o = ap(line, o, sizeof line, " ");
                    o = aphex(line, o, sizeof line, e[i + k]);
                }
                LOG(s, "agxfw render rgn A [%u..]:%s\n", i, line);
            }
            for (unsigned i = 0; i < 4 && pmb; i++) {
                uint64_t p = e[i] & ~3ull;

                if (p >= pg && p - pg + 32 <= pn) {
                    const uint8_t *w = pmb + (p - pg);

                    LOG(s, "agxfw render rgn A [%u] at %llx: %08x %08x %08x %08x %08x %08x %08x %08x\n", i, (unsigned long long)p, (unsigned)rd32p(w), (unsigned)rd32p(w + 4),
                        (unsigned)rd32p(w + 8), (unsigned)rd32p(w + 12), (unsigned)rd32p(w + 16), (unsigned)rd32p(w + 20), (unsigned)rd32p(w + 24), (unsigned)rd32p(w + 28));
                }
            }
        }
        if (pmb && !(rnd_knob(s, AGX_RK_PMB_FILL) & 0xff))
            for (uint64_t pgi = 0; pgi * 0x8000 < pn && pgi < 256; pgi += 16) {
                o = 0;
                line[0] = 0;
                for (unsigned k = 0; k < 16 && (pgi + k) * 0x8000 < pn; k++) {
                    const uint8_t *w = pmb + (pgi + k) * 0x8000;
                    uint32_t last = 0x8000;

                    while (last && !w[last - 1])
                        last--;
                    o = ap(line, o, sizeof line, " ");
                    o = aphex(line, o, sizeof line, (last + 0xff) >> 8);
                }
                LOG(s, "agxfw render pmb fill [page %x..] (0x100 bytes, 80 = full):%s\n", (unsigned)pgi, line);
            }
        {
            static const struct { uint16_t k; uint16_t off; const char *nm; } cb[] = {{AGX_RK_R1180, 0, "GTP 1c0a0"}, {AGX_RK_R1180, 0x500, "GTP+500"}, {AGX_RK_R11C8, 0, "R11C8 1c040"},
                {AGX_RK_R11C8, 0x500, "R11C8+500"}, {AGX_RK_R11E8, 0, "R11E8 1c948"}, {AGX_RK_R11F0, 0, "R11F0 1c888"}, {AGX_RK_R11F8, 0, "R11F8 1ca40"}};
            const uint64_t rg = s->g.rnd.b[AGX_RB_RTM].gpu, rn = s->g.rnd.b[AGX_RB_RTM].bytes;
            uint64_t val[AGX_RK_COUNT];

            if (agx_rnd_resolve(&s->g.rnd.cfg, &s->g.rnd.lay, val) == AGX_OK)
                for (unsigned i = 0; i < sizeof cb / sizeof cb[0]; i++) {
                    uint64_t a = val[cb[i].k] + cb[i].off;

                    if (val[cb[i].k] >= rg && a - rg + 0x200 <= rn) {
                        const uint8_t *w = rtm + (a - rg);
                        unsigned nz = 0;

                        for (unsigned q = 0; q < 0x200; q += 4)
                            nz += rd32p(w + q) != 0;
                        LOG(s, "agxfw render ta buf %s at %llx: %u of 128 words non-zero | %08x %08x %08x %08x %08x %08x %08x %08x\n", cb[i].nm, (unsigned long long)a, nz,
                            (unsigned)rd32p(w), (unsigned)rd32p(w + 4), (unsigned)rd32p(w + 8), (unsigned)rd32p(w + 12), (unsigned)rd32p(w + 16), (unsigned)rd32p(w + 20),
                            (unsigned)rd32p(w + 24), (unsigned)rd32p(w + 28));
                    } else
                        LOG(s, "agxfw render ta buf %s: %llx (not in the RTM buffer)\n", cb[i].nm, (unsigned long long)val[cb[i].k]);
                }
        }
    }
    /* the three PMB chunks the TA writes (+0 primitive block?, +0x8000 tile list, +0x10000 vertex data?): first 0x80 bytes each, to decode what the 3D reads */
    if (s->g.rnd.b[AGX_RB_PMB].va && s->g.rnd.b[AGX_RB_PMB].bytes >= 0x10080) {
        static const uint32_t po[3] = {0, 0x8000, 0x10000};

        for (unsigned k = 0; k < 3; k++)
            for (unsigned r = 0; r < 0x80; r += 0x20) {
                const uint8_t *w = (const uint8_t *)s->g.rnd.b[AGX_RB_PMB].va + po[k] + r;

                LOG(s, "agxfw render pmb +%05x: %08x %08x %08x %08x %08x %08x %08x %08x\n", (unsigned)(po[k] + r), (unsigned)rd32p(w), (unsigned)rd32p(w + 4), (unsigned)rd32p(w + 8),
                    (unsigned)rd32p(w + 12), (unsigned)rd32p(w + 16), (unsigned)rd32p(w + 20), (unsigned)rd32p(w + 24), (unsigned)rd32p(w + 28));
            }
    }
}

#else
#define rnd_log_3d(s, o, faults0) ((void)0)
#endif

/* A staged replay must be the container that is loaded now: `render 11 <B>` over a staged set A changes the expectation (and the buffer A's pre-pass images point
 * into) but not the stage, so a run would render A and the verdict would compare it with B (boots bt-1, bt-2: the "second set fails" defect). */
static _Bool rnd_stage_is_stale(const struct agx_fwboot *s)
{
    return s->g.rnd.rpl.on && s->rplf_staged != (s->rplf_len ? s->rplf_id : 0u);
}

/* agx_rnd_prepare refused the job because the layout needs more of the RTM buffer than is mapped (a parallel work stream-fixes, defect 3): say how much, and how to get it. The GPU MMU is
 * grow-only while the firmware runs (no unmap, no remap), and the buffer is allocated at `render 3`, so the cure is a new boot with the knob set before `render 3`. */
static void rnd_log_rtm_refusal(struct agx_fwboot *s, agx_status st)
{
    const struct agx_rnd_rtm_lay *l = &s->g.rnd.rtm_lay;
    uint64_t want = (l->need + 0xffffull) & ~0xffffull; /* 64 KiB steps */

    if (st != AGX_ENOMEM || l->need <= s->g.rnd.b[AGX_RB_RTM].bytes)
        return;
    LOG(s, "agxfw render: REFUSED, RTM buffer too small: this target needs 0x%llx bytes of RTM (regions end +0x%llx, GTP at +0x%llx size 0x%llx) but only 0x%x are mapped; the GPU MMU is grow-only, so set "
           "the knob before `agxfw render 3` in a new boot: `agxfw render 0x%x 0x%llx` (knob RTM_BYTES = %u), nothing was sent\n",
        (unsigned long long)l->need, (unsigned long long)l->regions_end, (unsigned long long)l->gtp_off, (unsigned long long)l->gtp_bytes, (unsigned)s->g.rnd.b[AGX_RB_RTM].bytes,
        (unsigned)(((unsigned)AGX_RK_RTM_BYTES << 8) | 1u), (unsigned long long)want, (unsigned)AGX_RK_RTM_BYTES);
}

/* The cap / mode class of the kern DVFS guard (agx_dvfs_kick_check) as ONE line before a render kick: DRAM reads only, no wait, no refusal,
 * the force word untouched. the task notes: boot word 1614 has the quantum without the caps = duty-cycle mode 2, a 3D job that crosses a window end hangs. */
static void rnd_dvfs_note(struct agx_fwboot *s, const char *who)
{
    const uint8_t *pb, *c;
    int v;

    if (s->g.fw.res[AGX_FWRES_T1].va == NULL || s->g.fw.res[AGX_FWRES_CFG].va == NULL)
        return;
    pb = dvfs_pb(s);
    c = dvfs_cfg(s);
    v = agx_dvfs_kick_check(agx_dvfs_get64(pb, AGX_DVFS_PB_QUANTUM), agx_dvfs_min_cap(pb, c), agx_dvfs_get32(pb, AGX_DVFS_PB_MODE), agx_dvfs_get32(pb, AGX_DVFS_PB_TARGET));
    LOG(s, "%s: DVFS note (not a refusal): quantum %llx lowest cap %u mode %u target %u: %s%s\n", who, (unsigned long long)agx_dvfs_get64(pb, AGX_DVFS_PB_QUANTUM),
        (unsigned)agx_dvfs_min_cap(pb, c), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_MODE), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_TARGET), agx_dvfs_check_name(v),
        v == AGX_DVFS_OK ? "" : " (the firmware switches the GPU off by sample window; a job in flight at a window end may never complete; use a boot word with the caps, +2048 +0x100000 +0x400000)");
}

/* ---- AGX_RND_REBIND: `agxfw render 21 <op>`. Volatile experiments on the live firmware; OFF unless built with AGX_RND_REBIND=1 ----
 * op 0 log (DRAM reads only; also printed automatically before the kick and after the end of every rnd_run), op 1 record 0xf of the TA channel pushed once more, op 2 the whole agx_rnd_chan_setup again,
 * op 3 the time-stamp queue objects and our ts bookkeeping back to their state after `render 3`, op 4 the doorbell words forgotten (the next job writes them again). Each op prints what it does and ONE verdict line
 * `agxfw render 21 <op>: <VERDICT>: ...`; every op refuses before `render 3` and while a job is in flight (kicked, stamps not yet seen). */
#if AGX_RND_REBIND
static uint64_t rb_q(const volatile uint8_t *p) { return (uint64_t)rd32p(p + 4) << 32 | rd32p(p); }

static void rb_qwords(struct agx_fwboot *s, const char *what, const volatile uint8_t *p, unsigned nq)
{
    for (unsigned i = 0; i < nq; i += 4) {
        const unsigned n = nq - i < 4 ? nq - i : 4;
        unsigned long long v[4] = {0, 0, 0, 0};

        for (unsigned k = 0; k < n; k++)
            v[k] = rb_q(p + 8 * (i + k));
        LOG(s, "agxfw render 21 log %s +%02x: %llx %llx %llx %llx\n", what, (unsigned)(8 * i), v[0], v[1], v[2], v[3]);
    }
}

/* op 0 */
static void rnd_rebind_log(struct agx_fwboot *s, const char *when)
{
    const struct agx_rnd *r = &s->g.rnd;
    const volatile uint8_t *pms = (const volatile uint8_t *)r->b[AGX_RB_PMS].va;
    const volatile uint64_t *u = (const volatile uint64_t *)s->g.ksm.b[AGX_KSM_B_UMA].va;
    const char *w;

    if (!r->allocated || !pms)
        return;
    LOG(s, "agxfw render 21 log [%s]: runs %u queues %u hw %u/%u ts %llu/%llu count %u/%u last_ts %llu/%llu prev3d %u\n", when, (unsigned)s->rnd_n, (unsigned)r->queues, (unsigned)r->hw[0], (unsigned)r->hw[1],
        (unsigned long long)r->ts[0], (unsigned long long)r->ts[1], (unsigned)r->count[0], (unsigned)r->count[1], (unsigned long long)r->last_ta_ts, (unsigned long long)r->last_3d_ts, (unsigned)r->have_prev3d);
    for (unsigned i = 0; i < 2; i++) { /* the time-stamp queue object (0x20 bytes in the record page) and whatever its qwords point at inside the same page */
        const volatile uint8_t *pg = (const volatile uint8_t *)r->b[i ? AGX_RB_3D : AGX_RB_TA].va;
        const uint64_t fw = r->b[i ? AGX_RB_3D : AGX_RB_TA].fwva, bytes = r->b[i ? AGX_RB_3D : AGX_RB_TA].bytes;
        const uint32_t tsq = i ? AGX_RND_3D_TSQ : AGX_RND_TA_TSQ;

        if (!pg)
            continue;
        agx_dcache_clean(&s->os.os, (const void *)(pg + tsq), 0x20);
        w = i ? "TSQ 3D" : "TSQ TA";
        rb_qwords(s, w, pg + tsq, 4);
        for (unsigned k = 0; k < 4; k++) {
            const uint64_t q = rb_q(pg + tsq + 8 * k);

            if (q == fw + tsq || q < fw || q + 0x20 > fw + bytes)
                continue;
            agx_dcache_clean(&s->os.os, (const void *)(pg + (q - fw)), 0x20);
            LOG(s, "agxfw render 21 log %s +%02x points at +0x%llx of the record page:\n", w, (unsigned)(8 * k), (unsigned long long)(q - fw));
            rb_qwords(s, "  target", pg + (q - fw), 4);
        }
    }
    for (unsigned i = 0; i < 2; i++) { /* the channel state: P (+0..+0x7f), H words, the DM ring pointers */
        const volatile uint8_t *p = (const volatile uint8_t *)r->b[i ? AGX_RB_CH_3D : AGX_RB_CH_TA].va;
        const agx_chan_record *h = s->g.chans.ring[AGX_CHAN_RING_DM(i ? AGX_DM_3D : AGX_DM_TA, 0)].hdr;
        if (!p)
            continue;
        agx_dcache_clean(&s->os.os, (const void *)p, 0x100);
        rb_qwords(s, i ? "CH_3D P" : "CH_TA P", p + AGX_KSM_PG_P, 16);
        LOG(s, "agxfw render 21 log %s H (+0x00 head/fw, +0x10, +0x20, +0x30 done, +0x40 producer, +0x50, +0x60 N): %x %x %x %x %x %x %x\n", i ? "CH_3D" : "CH_TA",
            (unsigned)rd32p(p + AGX_KSM_PG_H), (unsigned)rd32p(p + AGX_KSM_PG_H + 0x10), (unsigned)rd32p(p + AGX_KSM_PG_H + 0x20), (unsigned)rd32p(p + AGX_KSM_PG_H + 0x30),
            (unsigned)rd32p(p + AGX_KSM_PG_H + 0x40), (unsigned)rd32p(p + AGX_KSM_PG_H + 0x50), (unsigned)rd32p(p + AGX_KSM_PG_H + 0x60));
        if (h)
            LOG(s, "agxfw render 21 log DM ring %s: read %u write %u\n", i ? "3D" : "TA", (unsigned)h->read, (unsigned)h->write);
    }
    if (u) {
        agx_dcache_clean(&s->os.os, (const void *)u, 0x40);
        rb_qwords(s, "UMA slot 0 descriptor", (const volatile uint8_t *)u, 8);
    }
    for (unsigned i = 0; i < 2; i++) { /* the UMA pool state the records point at (the `uma st` print: +0x74, +0x64) */
        const uint32_t off = i ? AGX_RND_PM_UMAST3 : AGX_RND_PM_UMAST;

        agx_dcache_clean(&s->os.os, (const void *)(pms + off), 0x88);
        rb_qwords(s, i ? "UMA state 3D (PMS+0x1a00, 0x88 bytes)" : "UMA state TA (PMS+0x1800, 0x88 bytes)", pms + off, 17);
    }
    LOG(s, "agxfw render 21 log partial counters: S1 +70 %x +74 %x +78 %x | S2 +54 %x +5c %llx\n", (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x70), (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x74),
        (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x78), (unsigned)rd32p(pms + AGX_RND_PM_S2 + 0x54), (unsigned long long)rb_q(pms + AGX_RND_PM_S2 + 0x5c));
}

/* the wait of `render 3` after agx_rnd_chan_setup (same poll body), shared by ops 1 and 2 */
static _Bool rnd_rebind_wait(struct agx_fwboot *s, uint32_t ms, uint32_t *tp, uint32_t *evp)
{
    uint32_t t, ev = 0;

    for (t = 0; t < ms && !s->os.fault && !agx_gpu_render_chan_done(&s->g); t++) {
        uint32_t e = 0;

        (void)agx_gpu_poll_rtkit(&s->g, &e);
        ev += e;
        if (s->g.rings)
            s->drained += agx_gpu_drain_both(&s->g);
        agx_udelay(&s->os.os, 1000);
    }
    *tp = t;
    *evp = ev;
    return agx_gpu_render_chan_done(&s->g);
}

static void rb_say(struct agx_fwboot *s, unsigned op, const char *verdict, const char *why)
{
    LOG(s, "agxfw render 21 %u: %s: %s\n", op, verdict, why);
}

static int rnd_rebind(struct agx_fwboot *s, uint64_t arg, uint32_t ms)
{
    const unsigned op = (unsigned)arg;
    agx_status st;
    uint32_t t = 0, ev = 0;
    _Bool ok;

    if (arg > 4) {
        LOG(s, "agxfw render 21: refused: unknown op (0 log, 1 re-push record 0xf of the TA channel, 2 whole channel setup again, 3 time-stamp queue + ts rewrite, 4 doorbell words again); nothing touched\n");
        return 1;
    }
    if (!s->g.rnd.allocated || !s->g.rnd.queues) {
        rb_say(s, op, "REFUSED", "run `agxfw render 3` first (allocate + register the queues); nothing touched");
        return 1;
    }
    if (s->g.rnd.prepared || (s->rnd_n != 0 && !rnd_done(s))) {
        rb_say(s, op, "REFUSED", "a job is in flight (kicked, its stamps not seen, or prepared and not kicked); nothing touched");
        return 1;
    }
    switch (op) {
    case 0:
        rnd_rebind_log(s, "op 0");
        rb_say(s, 0, "LOGGED", "TSQ words, channel state, DM ring pointers, UMA slot 0 and UMA state printed (DRAM reads only; nothing written)");
        return 0;
    case 1:
        LOG(s, "agxfw render 21 1: record 0xf of the TA channel (the PB bind record) pushed once more as `render 3` pushed it (agx_render.c rnd_chan_push_cfg): the channel state words are kept\n");
        rnd_rebind_log(s, "op 1 before");
        st = agx_rnd_pb_repush(&s->g.dev, &s->g.chans, &s->g.rnd);
        if (st == AGX_OK)
            ok = rnd_rebind_wait(s, ms, &t, &ev);
        else
            ok = 0;
        LOG(s, "agxfw render 21 1: push status %d, %s after %u ms, %u gfx event(s)\n", (int)st, ok ? "COMPLETED" : "NOT completed", (unsigned)t, (unsigned)ev);
        rnd_rebind_log(s, "op 1 after");
        rb_say(s, 1, ok ? "COMPLETED" : "NOT completed", "record 0xf re-pushed (TA channel), channel state not re-initialised");
        return ksm_end(s, ok);
    case 2:
        LOG(s, "agxfw render 21 2: the WHOLE once-only setup of `render 3` again (agx_rnd_chan_setup): the channel state words P / H of both channels are RE-INITIALISED (zeroed, producer 0, head 0) "
               "while the firmware holds its own pointers (read pointer, queue registration): the known risk; a hung boot is accepted for this experiment\n");
        rnd_rebind_log(s, "op 2 before");
        s->g.rnd.queues = 0;
        st = agx_rnd_chan_setup(&s->g.dev, &s->g.chans, &s->g.ksm, &s->g.rnd);
        if (st == AGX_OK)
            (void)rnd_rebind_wait(s, ms, &t, &ev);
        s->g.rnd.queues = st == AGX_OK && agx_gpu_render_chan_done(&s->g);
        ok = s->g.rnd.queues;
        LOG(s, "agxfw render 21 2: channels (record 0xf, DM rings TA / 3D): status %d, %s after %u ms, %u gfx event(s)\n", (int)st, ok ? "COMPLETED" : "NOT completed", (unsigned)t, (unsigned)ev);
        rnd_rebind_log(s, "op 2 after");
        rb_say(s, 2, ok ? "COMPLETED" : "NOT completed", "whole channel setup repeated (state re-initialised)");
        return ksm_end(s, ok);
    case 3:
        LOG(s, "agxfw render 21 3: the TSQ objects (TA rec +0x%x, 3D rec +0x%x, 0x20 bytes each) back to the state after `render 3`, DRAM only; our ts / count / prev bookkeeping reset to 1 / 0. "
               "Risk: the firmware may hold its own queue position; the stamp base (run counter %u) is NOT reset, so stamp values stay new\n", (unsigned)AGX_RND_TA_TSQ, (unsigned)AGX_RND_3D_TSQ, (unsigned)s->rnd_n);
        rnd_rebind_log(s, "op 3 before");
        st = agx_rnd_tsq_reset(&s->g.dev, &s->g.rnd);
        rnd_rebind_log(s, "op 3 after");
        rb_say(s, 3, st == AGX_OK ? "DONE" : "FAILED", st == AGX_OK ? "TSQ objects rewritten, ts bookkeeping reset (next `render 6` is the verdict)" : "agx_rnd_tsq_reset refused");
        return st == AGX_OK ? 0 : 1;
    default: /* 4 */
        LOG(s, "agxfw render 21 4: doorbell words and enable bits forgotten (hw %u/%u -> 0/0): the NEXT job's prepare writes the same doorbell A/B words and the PIO kick-set registers again, as the first job did\n",
            (unsigned)s->g.rnd.hw[0], (unsigned)s->g.rnd.hw[1]);
        agx_rnd_hw_forget(&s->g.rnd);
        rb_say(s, 4, "DONE", "nothing written now; the next `render 6` repeats agx_rnd_hw_config (register writes the first job already did)");
        return 0;
    }
}
#else
#define rnd_rebind_log(s, when) ((void)0)
#endif

#if AGX_MULTI
/* the jobs of the boot for the `agxfw multi share:` lines (defined with the multi tests below): noted when a job is about to be kicked and when its outcome is known */
static void mu_note_kick(struct agx_fwboot *s, int place);
static void mu_note_done(struct agx_fwboot *s, _Bool done, unsigned partial);
#define MU_NOTE_KICK(s, place) mu_note_kick((s), (place))
#define MU_NOTE_DONE(s, done, partial) mu_note_done((s), (done), (partial))
#else
#define MU_NOTE_KICK(s, place) ((void)0)
#define MU_NOTE_DONE(s, done, partial) ((void)0)
#endif

/* S9b: the monitor's side of agx_gpu_render_run: the stage line, the pre-kick read-outs, the type-6 lines, the ordering note, the type-4 lines.
 * Merge of a feature branch (2ad55dba, 1bf00988): the growth default is applied and its line printed in the staged hook (after the DVFS note, before the stage line, as rnd_run_once did), the
 * run parameters the core reads at each type-6 reply (GROW, PM_EXPOSE) are refreshed there; the request lines are printed after the reply, muted after the first AGX_RND_GROW_LOG_FIRST of a job. */
struct rnd_ctx {
    struct agx_fwboot *s;
    struct rnd_order ord;
    unsigned which;
    _Bool force_run;
    unsigned pass;                  /* 1 = the job, 2 = its fallback re-run (gate off) */
    const char *who;
    struct agx_gpu_render_params *p; /* the parameters agx_gpu_render_run reads (refreshed after the growth default) */
    struct agx_rnd_grow ev6;        /* the request being served (on_event6), printed after its reply */
    struct rec_ctx rec;
};

static void rnd_h_staged(void *vc)
{
    struct rnd_ctx *c = vc;
    struct agx_fwboot *s = c->s;
    const unsigned which = c->which;

    rnd_dvfs_note(s, "agxfw render"); /* merge of a feature branch (e21a57b8): one DVFS note line after the SKIP override, before the stage line */
    if (c->pass == 2)
        rnd_grow_job_begin_fb(s, c->who);
    else
        rnd_grow_job_begin(s, c->who);
    {
        struct agx_gpu_render_params q;

        agx_gpu_render_params_default(&s->g, which, &q);
        c->p->grow = q.grow;
        c->p->pm_expose = q.pm_expose;
    }
    LOG(s, "agxfw render: stage %s, stamp base 0x%08x, TS TA %llu 3D %llu, skip TA %u 3D %u\n", which == 1 ? "A (TA only)" : c->force_run ? "C (TA + 3D run)" : "B (TA + 3D)",
        (unsigned)(0x5a5a1000u + 2 * s->rnd_n), (unsigned long long)s->g.rnd.ts[0], (unsigned long long)s->g.rnd.ts[1],
        (unsigned)(s->g.rnd.cfg.set[AGX_RK_SKIP_TA] ? s->g.rnd.cfg.v[AGX_RK_SKIP_TA] : 2), (unsigned)(s->g.rnd.cfg.set[AGX_RK_SKIP_3D] ? s->g.rnd.cfg.v[AGX_RK_SKIP_3D] : 2));
}

static void rnd_h_before_kick(void *vc)
{
    struct agx_fwboot *s = ((struct rnd_ctx *)vc)->s;

    (void)s;
    MU_NOTE_KICK(s, AGX_MU_PLACE_SINGLE);
    rnd_rebind_log(s, "before kick"); /* merge of a feature branch (50cd7e44, AGX_RND_REBIND only) */
    rnd_log_ptrs(s, "kick");
    rnd_log_regwin(s, "kick");
    rnd_log_init(s, "kick");
    rnd_snap_take(s);
}

static void rnd_h_event6(void *vc, const struct agx_rnd_grow *d)
{
    ((struct rnd_ctx *)vc)->ev6 = *d;
}

static void rnd_h_event6_done(void *vc, const struct agx_gpu_event6 *r)
{
    struct rnd_ctx *c = vc;
    struct agx_fwboot *s = c->s;

    if (rnd_ev6_print(&s->g.rnd, r)) {
        uint32_t n;
        const uint32_t *e = agx_gpu_render_event6_dwords(&s->g, s->rnd_seen, &n);

        rnd_ev6_line(s, e, n, &c->ev6);
        rnd_ev6_log_done(s, r);
    }
}

static void rnd_h_poll(void *vc, uint32_t t, uint32_t faults0)
{
    struct rnd_ctx *c = vc;

    rnd_order_note(c->s, &c->ord, t, faults0);
}

/* #1121: every completed render so far raised one firmware type-4 event with zero fault registers and left the firmware stopped (recover state 1) */
static void rnd_h_type4(void *vc, uint32_t new_faults, uint32_t state)
{
    struct agx_fwboot *s = ((struct rnd_ctx *)vc)->s;
    const uint32_t *e = s->g.fwr.last_fault;

    LOG(s, "agxfw render type-4: %u new; last %08x %08x %08x %08x %08x; recover state %u\n", (unsigned)new_faults, (unsigned)e[0], (unsigned)e[1], (unsigned)e[2],
        (unsigned)e[3], (unsigned)e[4], (unsigned)state);
}

static void rnd_h_rec_after(void *vc, int rc)
{
    LOG(((struct rnd_ctx *)vc)->s, "agxfw render: REC_AFTER: recover %d\n", rc);
}

/* what one run of rnd_run_once tells its caller (the fallback decision, the task notes) */
struct rnd_once {
    _Bool rerun;    /* the job exhausted the heap, completed, and may be re-run with the gate off: its verdict was NOT printed */
    _Bool completed; /* the stamps were seen */
    uint32_t s70;   /* S1 +0x70 after the run (partial renders), read before the recovery */
};

static int rnd_run_once(struct agx_fwboot *s, unsigned which, _Bool force_run, uint32_t ms, unsigned pass, struct rnd_once *ro)
{
    uint32_t faults0 = 0;
    agx_status st;
    _Bool all_ok;
    char who[40];
    struct rnd_ctx c = {.s = s, .ord = {-1, -1, -1}, .which = which, .force_run = force_run, .pass = pass, .who = who};
    struct agx_gpu_render_params p;
    struct agx_gpu_render_hooks h;
    struct agx_gpu_hooks rec_h;
    struct agx_gpu_render_res res;

    memset(ro, 0, sizeof *ro);
    rg_f(s, who, sizeof who, "%s%s", force_run ? "render 6" : which == 1 ? "render 4" : "render 5", pass == 2 ? " (fallback run)" : "");
    if (rnd_stage_is_stale(s)) {
        LOG(s, "agxfw render: refused: the staged replay is container id %u, the loaded one is id %u: stage it first (`agxfw render 9 1`, and check its status)\n",
            (unsigned)s->rplf_staged, (unsigned)(s->rplf_len ? s->rplf_id : 0u));
        return 1;
    }
    if (!s->g.rnd.allocated || !s->g.rnd.queues) {
        LOG(s, "agxfw render: refused: run `agxfw render 3` first (allocate + register the queues)\n");
        return 1;
    }
    s->rnd_which = which;
    s->rnd_n++;
    c.rec.s = s;
    rec_h = (struct agx_gpu_hooks){rec_wait_begin, rec_pw_step, &s->drained, rec_event, &c.rec};
    agx_gpu_render_params_default(&s->g, which, &p);
    p.force_run = force_run;
    p.n = s->rnd_n;
    p.ev6_seen = &s->rnd_seen;
    c.p = &p;
    h = (struct agx_gpu_render_hooks){&s->drained, &rec_h, rnd_h_staged, rnd_h_before_kick, rnd_h_event6, rnd_h_event6_done, rnd_h_poll, rnd_h_type4, rnd_h_rec_after, &c};
    if (agx_gpu_render_run(&s->g, &p, ms, &h, &res) != AGX_GPU_RENDER_DONE) {
        st = res.send_st;
        rnd_log_rtm_refusal(s, st);
        LOG(s, "agxfw render: not sent: %d\n", (int)st);
        return ksm_end(s, 0);
    }
    faults0 = res.faults0;
    LOG(s, "agxfw render: %u ms, %u gfx event(s); type-1 mask %08x %08x %08x %08x; type-4 %u type-7 %u type-6 %u other %u\n", (unsigned)res.steps, (unsigned)res.events, (unsigned)res.stamps[0],
        (unsigned)res.stamps[1], (unsigned)res.stamps[2], (unsigned)res.stamps[3], (unsigned)s->g.fwr.faults, (unsigned)s->g.fwr.chan_errors, (unsigned)s->g.fwr.memreqs, (unsigned)s->g.fwr.other);
    rnd_log_result(s, which);
    rnd_log_3d(s, &c.ord, faults0);
    all_ok = rnd_done(s);
    if (!all_ok || s->g.fwr.faults || which == 2) { /* which 2: also after a clean run, to catch faults the hardware logs without an interrupt */
        rnd_log_te(s);
        rnd_log_ptrs(s, "after");
    }
    rnd_log_regwin(s, all_ok ? "done" : "hang");
    rnd_log_init(s, all_ok ? "done" : "hang");
    rnd_snap_report(s);
    ro->completed = all_ok;
    {
        const volatile uint8_t *pms = (const volatile uint8_t *)s->g.rnd.b[AGX_RB_PMS].va;

        ro->s70 = pms ? rd32p(pms + AGX_RND_PM_S1 + 0x70) : 0;
    }
    if (pass == 1 && s->g.rnd.gj_denied > 0) { /* the heap is exhausted: a refused request ends in partial passes with the memoryless lists = a wrong picture (hardware g-343 ...) */
        const unsigned req = s->g.rnd.gj_req, den = s->g.rnd.gj_denied, blk = rnd_grow_blocks_end(&s->g.rnd), mx = rnd_knob_of(&s->g.rnd, AGX_RK_PM_BLOCKS);
        const char *no = NULL;

        if (!s->g.rnd.autos[AGX_RK_TA_PMFLAG] || !s->g.rnd.autos[AGX_RK_GROW])
            no = "NO re-run (the gate / reply knobs are set by hand: the raw behaviour is what was asked for): the picture of this run is wrong";
        else if (s->rnd_fb_mode == 1)
            no = "NO re-run (`render 24 0`: the fallback is off): the picture of this run is wrong";
        else if (!all_ok || s->g.fwr.faults != faults0)
            no = "NO re-run (the job did not complete cleanly: a hung GPU job needs `agxfw recover` or a reboot): the picture of this run is wrong";
        else if (s->rnd_rec_partial == 1)
            no = "NO re-run (the partial-render recovery is off, `render 22 0`: a leftover partial render would hang it): the picture of this run is wrong";
        if (no)
            rnd_grow_exhausted(s, who, req, den, blk, mx, no);
        else {
            rnd_grow_exhausted(s, who, req, den, blk, mx, "this run is NOT judged; the recovery, then ONE re-run with the growth service off for that run follow");
            ro->rerun = 1;
        }
    }
    if (which == 2 && s->g.rnd.rpl.on) {
        rnd_log_rt_replay(s);
        if (s->rplf_x_ok && !ro->rerun)
            (void)rnd_tri_verdict(s);
    }
    rnd_rebind_log(s, all_ok ? "after, completed" : "after, NOT completed");
    MU_NOTE_DONE(s, all_ok, s->g.rnd.b[AGX_RB_PMS].va ? rd32p((const volatile uint8_t *)s->g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S1 + 0x70) : 0u);
    rnd_grow_summary(s, &s->g.rnd, who);
    LOG(s, "agxfw render: %s\n", all_ok ? "COMPLETED" : "NOT completed");
    st = (agx_status)ksm_end(s, all_ok);
    (void)agx_gpu_render_after_type4(&s->g, faults0, &p, &h);
    if (all_ok)
        (void)rnd_rec_partial(s, "agxfw render", NULL);
    return (int)st;
}

/* `render 4/5/6`. A job that exhausted the heap (a refused growth request) is not judged: the recovery runs (inside rnd_run_once), then the same job runs ONCE more with the gate off for that run
 * (TA rec +0x892 = 0, 4 blocks listed: partial renders, the picture of the old default), and that run is the one the verdict, `render 12` and the stamps belong to. The device steps of
 * both runs and of the recovery are the core's (agx_gpu_render_run, agx_gpu_partial_recover); the driver's submit path has the same re-run (agx_gpu_submit.c, res.grow_rerun) with its own trigger:
 * there a refused request without a counted partial render latches instead, and the instance stays at growth OFF afterwards. */
static int rnd_run(struct agx_fwboot *s, unsigned which, _Bool force_run, uint32_t ms)
{
    struct rnd_once r1, r2;
    int st = rnd_run_once(s, which, force_run, ms, 1, &r1);
    const char *base = force_run ? "render 6" : which == 1 ? "render 4" : "render 5";

    if (!r1.rerun)
        return st;
    {
        struct agx_rnd_cfg *c = &s->g.rnd.cfg;
        const uint64_t v0 = c->v[AGX_RK_TA_PMFLAG];
        const uint8_t set0 = c->set[AGX_RK_TA_PMFLAG];

        c->v[AGX_RK_TA_PMFLAG] = 0; /* this run only; the autos mark stays, the next job's policy puts the value back (and so do we, below) */
        c->set[AGX_RK_TA_PMFLAG] = 1;
        s->rnd_fb_active = 1;
        s->rnd_fb_n++;
        st = rnd_run_once(s, which, force_run, ms, 2, &r2);
        s->rnd_fb_active = 0;
        c->v[AGX_RK_TA_PMFLAG] = v0;
        c->set[AGX_RK_TA_PMFLAG] = set0;
    }
    if (r2.completed)
        LOG(s, "agxfw render grow: %s: fallback result: run 2 COMPLETED, S1 +0x70 %u partial render(s); the verdict above and `render 12` judge run 2\n", base, (unsigned)r2.s70);
    else
        LOG(s, "agxfw render grow: %s: fallback result: run 2 NOT completed (S1 +0x70 %u): the job is lost, `agxfw recover` or a reboot before the next one\n", base, (unsigned)r2.s70);
    return st;
}

#if AGX_DIAG
/* ---- `agxfw render 19 <N>`: render pass SPEED (task C) ----
 * On the staged replay: N times (default 8, max 64) prepare (untimed), read the clock, kick TA + 3D, busy-poll the two stamp words with NO log output, NO sleep and no ring work
 * (agx_rb_poll_stamps), read the clock again at each stamp. Everything else (perf state, ring drain, heap events, the PM / S2 words) is read after the interval. The clock is
 * cntpct_el0, the one the compute path uses (kern_run: `elapsed <us>`); t = 0 is taken right before agx_rnd_kick, so t includes the two doorbell writes (reported as "kick").
 * All lines are printed after the last repeat. A timeout ends the series (the late stamp would overlap the next kick). Not a verdict: nothing is compared with an expectation.
 * Speed experiments (SPEED.md section 5): the argument packs the options (agx_rndbench.h: bits 7:0 N, 15:8 gap ms, 16 keep mode, 17 service mode). Per repeat, outside the interval: the kick time since
 * the series start, the prepare time, the idle time before the kick, the gate read-out (rnd_init_sample, the read part of `init kick`) before the kick and after the 3D stamp, the firmware's
 * time words, the partial-render counters; with service mode the interval runs rb_svc_pass (rnd_run's wait-loop service, quiet, no sleep). */
#define RB_EVDUMP 4u /* requests per repeat whose dwords are kept for the lines printed after the series (all are counted) */
/* Tick read-out (SPEED-RUN.md "Tick read-out"): the sample-tick words of the firmware's power block, read from the host's DRAM copy (no GPU-window register). The firmware writes the tick
 * clock words before its per-tick cache clean of the whole block (agx_dvfs.h:46-49, F1:0x2bb74:511-512 then :1961), which is why the AP sees them; the unit is the firmware's 24 MHz timebase
 * (agx_dvfs.h:49, :58). The offset of that timebase to our cntpct is NOT established (see the series header line): only differences between two reads are meaningful. */
struct rb_tick {
    _Bool ok;                 /* the power block was readable */
    uint64_t clk;             /* our clock (cntpct ticks) at the read, for the "series +" time only */
    uint64_t t_last, t_next;  /* PB+0x12188 / 90 (T_PREV +0x12180 is not kept: the .bss of the series is small) */
    uint64_t t_wend;          /* PB+0x121b8: end of the current sample window (steps by PB+0x4 clocks) */
    uint32_t delta, mode, target, cur; /* PB+0x121d0, PB+0xc, PB+0x50, PB+0x38 */
};

struct rb_rep {
    uint64_t t_kick, t_ta, t_3d, polls;
    uint32_t pst0, pst1, pbcur, s1_14, s1_1c, s2_10, pml0, stat, s2_54, s1_70, s1_74, s1_78, ta_stamp, d3_stamp, log_lines;
    uint8_t ta_seen, d3_seen, timed_out, order_bad, faulted, prep_fail, kick_fail, ring_bad, ring_stopped;
    uint32_t memreqs, faults;
    uint32_t gj_req, gj_ok, gj_denied, gj_unanswered, gj_blocks; /* the growth service's counters of this repeat (struct agx_rnd.gj_*) and the blocks at its end */
    struct agx_rb_grow gw;    /* heap-growth requests serviced inside the interval (ticks) */
    struct rec_time rec;      /* the partial-render recovery run after this repeat (rnd_rec_partial), rec.ran = 0 when none ran */
    uint32_t muted;           /* fwring log lines muted by the quiet drains of this repeat */
    unsigned nev;             /* dumped requests in ev[] (the first RB_EVDUMP of the repeat) */
    struct rnd_ev6 ev[RB_EVDUMP];
    /* speed experiments (SPEED.md section 5): all clock values are ticks of the same cntpct clock, read outside the timed interval */
    uint64_t t0_abs;          /* absolute clock at the kick (the interval's t0) */
    uint64_t t_kick_at;       /* t0 - the clock at the start of the series */
    uint64_t t_prep;          /* duration of the untimed prepare step */
    uint8_t keep, gap_ms;     /* this repeat ran with keep mode (target not rewritten) / the gap */
    uint8_t gate_pre, gate_post; /* rnd_init_sample class before the kick (after prepare and the gap) / right after the 3D stamp */
    uint32_t perf_pre, perf_post; /* the perf_state word read with them */
    uint32_t pre_s2_54, pre_s1_70, pre_s1_74, pre_s1_78, pre_20f4, post_20f4; /* partial-render words after prepare (before the kick) and after the interval */
    uint8_t w_ta[24], w_3d[24]; /* record bytes +0x950..+0x967 of the TA and 3D records, read after the stamps */
    uint8_t ta_8a2;
    uint32_t note_ta, note_3d; /* notifier +0x20 words */
    uint16_t ev_in[16];       /* service mode: event-ring entries consumed inside the interval, by type (types 16.. in ev_in_hi), saturating at 65535 is not needed: a ring holds 256 */
    uint16_t ev_in_hi;
    uint32_t svc_mbox;        /* service mode: gfx event words the mailbox poll returned inside the interval */
    uint32_t os_muted;        /* service mode: lines muted at the log level (poll_rtkit and friends) */
    struct agx_rb_svc sv;     /* service mode: passes, passes with work, time in service */
    /* warm-up job (bit 19) */
    uint64_t t_prep_w, t_warm, t_wd_to_kick; /* the warm-up's prepare, its kick -> 3D stamp, its completion -> the timed kick */
    uint8_t warm_fail;        /* 1 prepare refused, 2 kick failed, 3 stamps not seen (timeout) */
    struct rb_tick tk_pre, tk_post; /* power-block tick words before the kick (after prepare / gap / gate read-out) and after the 3D stamp (or the timeout) */
};

#ifdef AGX_HOST_TEST
/* test hook: the sequence of operations of the series (see agx_fwboot.h AGX_RB_OP_*); never part of the image */
void (*agx_rb_test_hook)(int op, unsigned rep, struct agx_fwboot *s);
#define RB_HOOK(op, r) \
    do { \
        if (agx_rb_test_hook) \
            agx_rb_test_hook((op), (r), s); \
    } while (0)
#else
#define RB_HOOK(op, r) ((void)0)
#endif

/* "GATED" ... for a rnd_init_sample class */
static const char *rb_gate_name(unsigned cls)
{
    static const char *const n[6] = {"GATED", "RESET", "FULL", "MIXED", "NOT-READ", "PARKED(not read)"};

    return n[cls < 6 ? cls : 4];
}

/* G1: the host waits g ms (1 ms steps of agx_udelay) after the prepare step */
static void rb_gap(struct agx_fwboot *s, unsigned ms)
{
    for (unsigned i = 0; i < ms; i++)
        agx_udelay(&s->os.os, 1000);
}

/* answer what is pending (untimed): the mailbox, the rings, a leftover heap request */
static void rb_pending(struct agx_fwboot *s, uint32_t *ev)
{
    if (!s->g.rings)
        return;
    (void)agx_gpu_poll_rtkit(&s->g, ev);
    s->drained += agx_gpu_drain_both(&s->g);
    while (s->rnd_seen < s->g.fwr.memreqs) {
        s->rnd_seen++;
        rnd_event6(s);
    }
}

/* Service mode: ONE pass of what rnd_run's wait loop does each ms (poll_rtkit, drain_both, the type-6 answers), quietly (every log line is counted, not written: the fwring drains are the
 * quiet ones, the lines of the other layers are muted at the log) and without the 1 ms sleep. Returns the amount of work (mailbox words + entries consumed + requests served). */
struct rb_svcx {
    struct agx_fwboot *s;
    struct rb_rep *p;
    uint64_t t0;
    uint32_t seen0; /* rnd_seen at the start of the interval */
};

static unsigned rb_svc_pass(void *c)
{
    struct rb_svcx *x = c;
    struct agx_fwboot *s = x->s;
    struct rb_rep *p = x->p;
    uint32_t e = 0;
    unsigned work = 0;

    RB_HOOK(AGX_RB_OP_SVC, 0);
    s->os.log_mute = 1;
    (void)agx_gpu_poll_rtkit(&s->g, &e);
    work += e;
    p->svc_mbox += e;
    if (s->g.rings) {
        unsigned d = 0;
        const uint64_t tn = cnt_now() - x->t0;
        const uint32_t seen0 = s->rnd_seen;
        const uint64_t s0 = cnt_now();

        if (s->g.fwr1.bound)
            d += agx_fwring_drain_quiet(&s->g.fwr1, &s->os.os);
        d += agx_fwring_drain_quiet(&s->g.fwr, &s->os.os);
        s->drained += d;
        work += d;
        while (s->rnd_seen < s->g.fwr.memreqs) {
            struct rnd_ev6 tmp, *o = p->nev < RB_EVDUMP ? &p->ev[p->nev] : &tmp;

            s->rnd_seen++;
            rnd_event6_serve(s, o);
            if (o != &tmp)
                p->nev++;
            work++;
        }
        if (s->rnd_seen != seen0)
            agx_rb_grow_add(&p->gw, tn, s->rnd_seen - seen0, s0, cnt_now());
    }
    s->os.log_mute = 0;
    return work;
}

/* Warm-up job: ONE complete TA + 3D pass of the staged set before the timed repeat: own prepare (keep = do not rewrite the target), kick, then wait for both stamps with the quiet service of
 * service mode (everything outside the timed interval). The empty-job alternatives (`agxfw nop` record 0x11, the short wake kernel) were not chosen: a NOP record may not power the GPU
 * up at all (nothing in our tree says it does), and the compute kernels are not necessarily in a render boot's table window; this pass is the same job path the timed one uses.
 * Returns 0, or 1 prepare refused, 2 kick failed, 3 stamps not seen within ms. *tdone = the clock when the wait ended. */
static uint64_t rb_clk(void *ctx);
static int rb_warm(struct agx_fwboot *s, struct rb_rep *p, unsigned r, _Bool keep, uint32_t ms, uint64_t *tdone)
{
    const volatile uint32_t *stw = (const volatile uint32_t *)s->g.ksm.b[AGX_KSM_B_STAMP].va;
    const uint32_t qta = (uint32_t)rnd_knob(s, AGX_RK_Q_TA), q3d = (uint32_t)rnd_knob(s, AGX_RK_Q_3D);
    const uint64_t f = cnt_freq();
    struct agx_rb_poll pl;
    struct agx_rb_svc ac;
    struct rb_svcx sx;
    uint32_t value;
    uint64_t t0, tp0;
    agx_status st;

    s->rnd_which = 2;
    s->rnd_n++;
    value = 0x5a5a1000u + 2 * s->rnd_n;
    RB_HOOK(AGX_RB_OP_WARM_BEGIN, r);
    tp0 = cnt_now();
    s->g.rnd.keep_rt = keep;
    st = agx_rnd_prepare(&s->g.dev, &s->g.ksm, &s->g.rnd, 2, value);
    s->g.rnd.keep_rt = 0;
    p->t_prep_w = cnt_now() - tp0;
    if (st != AGX_OK) {
        rnd_log_rtm_refusal(s, st);
        return 1;
    }
    agx_rb_poll_init(&pl);
    sx.s = s;
    sx.p = p;
    sx.seen0 = s->rnd_seen;
    t0 = cnt_now();
    sx.t0 = t0;
    if (agx_rnd_kick(&s->g.dev, &s->g.rnd, 2, value) != AGX_OK)
        return 2;
    agx_rb_poll_svc(stw, qta, q3d, value, value + 1, rb_clk, s, t0, (uint64_t)ms * (f / 1000u), (uint64_t)ms * 200000u, rb_svc_pass, &sx, &ac, &pl);
    *tdone = cnt_now();
    p->t_warm = pl.d3_seen ? pl.t_3d : 0;
    RB_HOOK(AGX_RB_OP_WARM_DONE, r);
    return pl.ta_seen && pl.d3_seen ? 0 : 3;
}

/* "<n> x type t, ..." from the per-type counts of a repeat */
static void rb_ev_types(char *b, size_t cap, const struct rb_rep *p)
{
    size_t o = 0;

    b[0] = 0;
    for (unsigned t = 0; t < 16; t++) {
        if (p->ev_in[t]) {
            o = ap(b, o, cap, o ? ", " : "");
            o = aphex(b, o, cap, t);
            o = ap(b, o, cap, ":");
            o = aphex(b, o, cap, p->ev_in[t]);
        }
    }
    if (p->ev_in_hi) {
        o = ap(b, o, cap, o ? ", " : "");
        o = ap(b, o, cap, "16+:");
        o = aphex(b, o, cap, p->ev_in_hi);
    }
    if (!o)
        (void)ap(b, o, cap, "none");
}


/* Read the tick words (DRAM only: a clean + invalidate of the two small ranges, then loads; no GPU-window register, no log line, no message to the firmware). The clock is read after the clean. */
static void rb_tick_read(struct agx_fwboot *s, struct rb_tick *o)
{
    const uint8_t *pb = s->g.fw.res[AGX_FWRES_T1].va ? (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW] : NULL;

    memset(o, 0, sizeof *o);
    if (!pb)
        return;
    agx_dcache_clean(&s->os.os, pb, 0x60);
    agx_dcache_clean(&s->os.os, pb + AGX_DVFS_PB_T_PREV, 0x60); /* PB+0x12180 .. +0x121e0: T_LAST, T_NEXT, T_DELTA */
    o->clk = cnt_now();
    o->t_last = agx_dvfs_get64(pb, AGX_DVFS_PB_T_LAST);
    o->t_next = agx_dvfs_get64(pb, AGX_DVFS_PB_T_NEXT);
    o->t_wend = agx_dvfs_get64(pb, AGX_DVFS_PB_T_WEND);
    o->delta = agx_dvfs_get32(pb, AGX_DVFS_PB_T_DELTA);
    o->mode = agx_dvfs_get32(pb, AGX_DVFS_PB_MODE);
    o->target = agx_dvfs_get32(pb, AGX_DVFS_PB_TARGET);
    o->cur = agx_dvfs_get32(pb, AGX_DVFS_PB_CUR);
    o->ok = 1;
}

static void rb_tk_diff(char *b, size_t cap, _Bool ok, uint64_t from, uint64_t to);

/* T_LAST against the window end T_WEND: the offset into the window (window = PB+0x4 clocks), in rb_tk_diff's format; "-" when not computable */
static void rb_tk_phase(char *b, size_t cap, uint64_t t_last, uint64_t wend, uint32_t win)
{
    const _Bool ok = win != 0 && wend >= t_last && wend - t_last <= win;

    rb_tk_diff(b, cap, ok, 0, ok ? win - (wend - t_last) : 0);
}

/* a difference of two firmware timebase values as "+<ticks> ticks = <ms> ms at 24 MHz" ("-" when a read is missing); signed */
static void rb_tk_diff(char *b, size_t cap, _Bool ok, uint64_t from, uint64_t to)
{
    const _Bool neg = ok && to < from;
    const uint64_t d = ok ? (neg ? from - to : to - from) : 0, ns = agx_rb_ticks_to_ns(d, 24000000ull);
    size_t o = 0;
    char dg[24];
    unsigned n = 0;
    uint64_t w = d, ms = ns / 1000000u;

    if (!ok) {
        b[0] = '-';
        b[1] = 0;
        return;
    }
    b[o++] = neg ? '-' : '+';
    do
        dg[n++] = (char)('0' + w % 10);
    while ((w /= 10) != 0 && n < sizeof dg);
    while (n && o + 8 < cap)
        b[o++] = dg[--n];
    o = ap(b, o, cap, " ticks = ");
    n = 0;
    w = ms;
    do
        dg[n++] = (char)('0' + w % 10);
    while ((w /= 10) != 0 && n < sizeof dg);
    while (n && o + 8 < cap)
        b[o++] = dg[--n];
    if (o + 6 < cap) {
        const unsigned fr = (unsigned)((ns / 1000u) % 1000u);

        b[o++] = '.';
        b[o++] = (char)('0' + fr / 100);
        b[o++] = (char)('0' + fr / 10 % 10);
        b[o++] = (char)('0' + fr % 10);
    }
    b[o] = 0;
    (void)ap(b, o, cap, " ms");
}

static uint64_t rb_clk(void *ctx)
{
    return agx_now_ticks(&((struct agx_fwboot *)ctx)->os.os);
}

/* "123.456" (microseconds, three decimals) from ticks; "-" when not seen */
static void rb_fmt(agx_os *os, char *b, size_t cap, uint64_t ticks, _Bool seen)
{
    uint64_t w;
    unsigned f, n = 0;
    char d[24];

    if (!seen) {
        b[0] = '-';
        b[1] = 0;
        return;
    }
    agx_rb_us_split(agx_rb_ticks_to_ns(ticks, agx_tick_hz(os)), &w, &f);
    do
        d[n++] = (char)('0' + w % 10);
    while ((w /= 10) != 0 && n < sizeof d);
    size_t o = 0;
    while (n && o + 6 < cap)
        b[o++] = d[--n];
    b[o++] = '.';
    b[o++] = (char)('0' + f / 100);
    b[o++] = (char)('0' + f / 10 % 10);
    b[o++] = (char)('0' + f % 10);
    b[o] = 0;
}

static void rb_stat_line(struct agx_fwboot *s, const char *what, const uint64_t *v, unsigned n)
{
    struct agx_rb_stat st;
    char a[40], m[40], x[40];

    agx_rb_stat_calc(v, n, &st);
    rb_fmt(&s->os.os, a, sizeof a, st.min, st.n != 0);
    rb_fmt(&s->os.os, m, sizeof m, st.med, st.n != 0);
    rb_fmt(&s->os.os, x, sizeof x, st.max, st.n != 0);
    LOG(s, "agxfw render bench steady %s: n %u min %s med %s max %s us\n", what, (unsigned)st.n, a, m, x);
}

static void rb_med_str(agx_os *os, char *b, size_t cap, const uint64_t *v, unsigned n)
{
    struct agx_rb_stat st;

    agx_rb_stat_calc(v, n, &st);
    rb_fmt(os, b, cap, st.med, st.n != 0);
}

static int rnd_bench(struct agx_fwboot *s, uint64_t arg, uint32_t ms)
{
    static struct rb_rep rep[AGX_RB_MAXREP];
    uint64_t v_ta[AGX_RB_MAXREP], v_3d[AGX_RB_MAXREP], v_gn[AGX_RB_MAXREP], v_gs[AGX_RB_MAXREP], v_gf[AGX_RB_MAXREP];
    static uint64_t v_pp[AGX_RB_MAXREP], v_id[AGX_RB_MAXREP], v_dd[AGX_RB_MAXREP], v_sv[AGX_RB_MAXREP], v_sp[AGX_RB_MAXREP], v_wk[AGX_RB_MAXREP], v_rc[AGX_RB_MAXREP], v_rl[AGX_RB_MAXREP];
    unsigned nrc = 0;
    unsigned ex_reps = 0, ngr = 0, nfr = 0, npp = 0, nid = 0, ndd = 0, nsv = 0, nwk = 0, gated_all = 0, gated_steady = 0, steady_n = 0;
    struct agx_rb_opt opt;
    uint32_t fd_old = 0, fd_now = 0, fd_back = 0;
    _Bool fd_read = 0, fd_on = 0, fd_restored = 0;
    uint64_t tser;
    uint8_t saved[2];
    struct rb_tick tkh;       /* tick read-out: the series header's read of the power block (before the first repeat) */
    uint32_t h_win = 0, h_st0 = 0, h_st1 = 0, h_idx = 0, h_cap[6] = {0}, h_cfgcap = 0, h_min = 0;
    uint64_t h_q = 0;
    _Bool h_cfg = 0;
    unsigned tk_n = 0, tk_in = 0, tk_to = 0, tk_to_adv = 0; /* repeats with both reads, with a T_LAST change between kick and 3D stamp (or timeout), timed out, of those with T_LAST advanced */
    int tk_to_rep = -1;
    int rc = 0;
    unsigned n, done = 0, nta = 0, n3d = 0, touts = 0, flts = 0, lines_in = 0, pmin = ~0u, pmax = 0;
    const uint64_t f = cnt_freq();
    const uint32_t qta = (uint32_t)rnd_knob(s, AGX_RK_Q_TA), q3d = (uint32_t)rnd_knob(s, AGX_RK_Q_3D);
    char a[40], b[40], c[40];

    agx_rb_opt_decode(arg, &opt);
    n = opt.n;
    if (opt.bad) {
        LOG(s, "agxfw render bench: refused: argument 0x%llx has reserved bits set (bits 63:21 must be 0: 7:0 N, 15:8 gap ms, 16 keep, 17 service, 18 idle-off devctl note, 19 warm-up job, 20 dynamic Fender gating off), nothing was sent\n", (unsigned long long)arg);
        return 1;
    }
    if (!s->g.rnd.allocated || !s->g.rnd.queues) {
        LOG(s, "agxfw render bench: refused: run `agxfw render 3` first (allocate + register the queues)\n");
        return 1;
    }
    if (!s->g.rnd.rpl.on) {
        LOG(s, "agxfw render bench: refused: nothing is staged (`agxfw render 11 <id>`, then `agxfw render 9 1`)\n");
        return 1;
    }
    if (rnd_stage_is_stale(s)) {
        LOG(s, "agxfw render bench: refused: the staged replay is container id %u, the loaded one is id %u: stage it first (`agxfw render 9 1`, and check its status)\n",
            (unsigned)s->rplf_staged, (unsigned)(s->rplf_len ? s->rplf_id : 0u));
        return 1;
    }
    if (!s->g.ksm.b[AGX_KSM_B_STAMP].va) {
        LOG(s, "agxfw render bench: refused: no stamp buffer\n");
        return 1;
    }
    if (opt.clamped)
        LOG(s, "agxfw render bench: N cut to %u\n", n);
    { /* the dynamic Fender gating word: read for every series header; with bit 20 the one approved write (word |= bit 2) and, after the series, the restore */
        struct rnd_initrd g0;

        rnd_init_sample(s, &g0);
        fd_read = g0.cls != RND_INIT_NOREAD && g0.cls != RND_INIT_PARKED; /* window readable, no access fault, GPU not parked off (gpu_regs_ok) */
        if (fd_read)
            fd_old = agx_power_fender_dyn_gate_read(&s->g.dev);
        if (opt.fender) {
            if (!fd_read || s->os.fault) {
                LOG(s, "agxfw render bench: refused: bit 20 (dynamic Fender gating off) needs a readable GPU window and a GPU that is not parked off; nothing was written, nothing was sent\n");
                return 1;
            }
            agx_power_fender_dyn_gate_disable(&s->g.dev);
            fd_now = agx_power_fender_dyn_gate_read(&s->g.dev);
            fd_on = 1;
        }
    }
    saved[0] = s->g.rnd.cfg.set[AGX_RK_SKIP_TA];
    saved[1] = s->g.rnd.cfg.set[AGX_RK_SKIP_3D];
    if (!saved[0]) /* as stage C: both jobs run unless a SKIP knob was set by hand */
        (void)agx_rnd_cfg_set(&s->g.rnd.cfg, AGX_RK_SKIP_TA, 0);
    if (!saved[1])
        (void)agx_rnd_cfg_set(&s->g.rnd.cfg, AGX_RK_SKIP_3D, 0);
    rnd_dvfs_note(s, "agxfw render bench");
    rnd_grow_prepare(s, &s->g.rnd, 1, s->g.rnd.win6 ? AGX_RND_S6_STRIDE : 0, "render 19", 1); /* the heap configuration of the series, once (the repeats rebuild the same lists) */
    rb_tick_read(s, &tkh); /* DRAM only; before the first repeat, outside every interval */
    if (tkh.ok) {
        const uint8_t *pbh = (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW];
        const uint8_t *cfgh = s->g.fw.res[AGX_FWRES_CFG].va ? dvfs_cfg(s) : NULL;

        h_win = agx_dvfs_get32(pbh, AGX_DVFS_PB_WINDOW_AIC);
        h_q = agx_dvfs_get64(pbh, AGX_DVFS_PB_QUANTUM);
        h_st0 = agx_dvfs_get32(pbh, AGX_DVFS_PB_STATE0);
        h_st1 = agx_dvfs_get32(pbh, AGX_DVFS_PB_STATE1);
        h_idx = agx_dvfs_get32(pbh, AGX_DVFS_PB_STATE_IDX);
        h_cap[0] = agx_dvfs_get32(pbh, AGX_DVFS_PB_CAP_AVGPWR);
        h_cap[1] = agx_dvfs_get32(pbh, AGX_DVFS_PB_CAP_FASTDIE);
        h_cap[2] = agx_dvfs_get32(pbh, AGX_DVFS_PB_CAP_PPM);
        h_cap[3] = agx_dvfs_get32(pbh, AGX_DVFS_PB_CAP_4);
        h_cap[4] = agx_dvfs_get32(pbh, AGX_DVFS_PB_CAP_C);
        h_cap[5] = agx_dvfs_get32(pbh, AGX_DVFS_PB_CAP_F);
        if (cfgh) {
            h_cfg = 1;
            h_cfgcap = agx_dvfs_get32(cfgh, AGX_DVFS_CFG_CAP);
            h_min = agx_dvfs_min_cap(pbh, cfgh);
        }
    }
    tser = cnt_now();
    for (unsigned r = 0; r < n; r++) {
        struct rb_rep *p = &rep[r];
        struct agx_rb_poll pl;
        struct rnd_initrd gx;
        struct rb_svcx sx;
        uint64_t tp0, tp1, tw_done = 0;
        uint32_t ev_before[16], ev_hi_before, muted0, os_muted0;
        const volatile uint32_t *stw = (const volatile uint32_t *)s->g.ksm.b[AGX_KSM_B_STAMP].va;
        const uint8_t *pms = (const uint8_t *)s->g.rnd.b[AGX_RB_PMS].va, *plp = (const uint8_t *)s->g.rnd.b[AGX_RB_PML].va;
        const uint8_t *pb = s->g.fw.res[AGX_FWRES_T1].va ? (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW] : NULL;
        const volatile uint32_t *evwr = s->g.rings ? agx_fwring_write_word(&s->g.fwr, AGX_FWR_EVENT) : NULL, *evrd = s->g.rings ? agx_fwring_read_word(&s->g.fwr, AGX_FWR_EVENT) : NULL;
        uint32_t value, faults0, memreq0, ev = 0, m[4], lines0, evseen;
        uint64_t t0, t1;
        _Bool ta_noted = 0, d3_noted = 0;
        agx_status st;

        memset(p, 0, sizeof *p);
        RB_HOOK(AGX_RB_OP_REPEAT, r);
        rb_pending(s, &ev); /* untimed: answer what is still pending from before (a request left over must not be counted as this repeat's) */
        if (opt.warm) { /* warm-up job: prepare + pass + wait, all before this repeat's own prepare */
            const int w = rb_warm(s, p, r, opt.keep && r > 0, ms, &tw_done);

            s->os.log_mute = 0;
            p->nev = 0; /* what the warm-up's service dumped / counted is not this repeat's */
            p->svc_mbox = 0;
            memset(&p->gw, 0, sizeof p->gw);
            if (w) {
                p->warm_fail = (uint8_t)w;
                done = r + 1;
                rc = 1;
                break;
            }
            rb_pending(s, &ev);
        }
        s->rnd_which = 2;
        s->rnd_n++;
        value = 0x5a5a1000u + 2 * s->rnd_n;
        p->pst0 = s->g.fw.params.pwr_idle_off ? 0 : agx_rd32(&s->os.os, s->g.dev.gfx_base + 0xd4c004);
        faults0 = s->g.fwr.faults;
        memreq0 = s->g.fwr.memreqs;
        p->keep = (opt.keep && r > 0) || opt.warm; /* keep mode: repeat 0 is prepared as always, the later ones do not rewrite the target; with the warm-up job the timed repeat never does (the warm-up pass did) */
        p->gap_ms = (uint8_t)opt.gap_ms;
        rnd_grow_counters_reset(&s->g.rnd);
        tp0 = cnt_now();
        RB_HOOK(AGX_RB_OP_PREP_BEGIN, r);
        s->g.rnd.keep_rt = p->keep;
        st = agx_rnd_prepare(&s->g.dev, &s->g.ksm, &s->g.rnd, 2, value); /* untimed */
        s->g.rnd.keep_rt = 0;
        tp1 = cnt_now();
        RB_HOOK(AGX_RB_OP_PREP_END, r);
        p->t_prep = tp1 - tp0;
        if (st != AGX_OK) {
            rnd_log_rtm_refusal(s, st);
            p->prep_fail = 1;
            done = r + 1;
            rc = 1;
            break;
        }
        if (opt.gap_ms) { /* G1: the GPU idles for prepare + gap; what the firmware posted meanwhile is answered here, untimed */
            rb_gap(s, opt.gap_ms);
            RB_HOOK(AGX_RB_OP_GAP_END, r);
            rb_pending(s, &ev);
        }
        rb_tick_read(s, &p->tk_pre); /* tick words (DRAM), outside the interval, just before the gate read-out and the kick */
        rnd_init_sample(s, &gx); /* outside the interval, after prepare (and the gap), immediately before the clock read of the kick */
        p->gate_pre = (uint8_t)gx.cls;
        p->perf_pre = gx.perf;
        RB_HOOK(AGX_RB_OP_GATE_PRE, r);
        if (pms && plp) {
            p->pre_s2_54 = rd32p(pms + AGX_RND_PM_S2 + 0x54);
            p->pre_s1_70 = rd32p(pms + AGX_RND_PM_S1 + 0x70);
            p->pre_s1_74 = rd32p(pms + AGX_RND_PM_S1 + 0x74);
            p->pre_s1_78 = rd32p(pms + AGX_RND_PM_S1 + 0x78);
        }
        if (s->g.rnd.b[AGX_RB_3D].va)
            p->pre_20f4 = rd32p((const volatile uint8_t *)s->g.rnd.b[AGX_RB_3D].va + 0x20f4);
        for (unsigned k = 0; k < 16; k++)
            ev_before[k] = s->g.fwr.ev_type_n[k];
        ev_hi_before = 0;
        for (unsigned k = 16; k < 64; k++)
            ev_hi_before += s->g.fwr.ev_type_n[k];
        muted0 = s->g.fwr.muted + s->g.fwr1.muted;
        os_muted0 = s->os.log_muted;
        sx.s = s;
        sx.p = p;
        sx.seen0 = s->rnd_seen;
        lines0 = s->os.log_lines;
        agx_rb_poll_init(&pl);
        agx_rb_grow_init(&p->gw);
        evseen = evwr ? *evwr : 0;
        RB_HOOK(AGX_RB_OP_KICK, r);
        t0 = cnt_now();
        sx.t0 = t0;
        p->t0_abs = t0;
        p->t_kick_at = t0 - tser;
        p->t_wd_to_kick = opt.warm ? t0 - tw_done : 0;
        st = agx_rnd_kick(&s->g.dev, &s->g.rnd, 2, value);
        t1 = cnt_now();
        if (st != AGX_OK) {
            p->kick_fail = 1;
            done = r + 1;
            rc = 1;
            break;
        }
        /* The poll, with a watch on the event ring's write index (one load per pass). It returns when that word moved: the entries are peeked read-only (stamp entries of
         * the pass move it too: nothing is acked for them) and only a type-6 request is served, through the normal path's functions (quiet drain of the ring, then
         * rnd_event6_serve: no log line). The clock is read around the service. The poll then resumes with the same t0: raw times include the service. */
        if (opt.svc) { /* service mode: the same service as rnd_run's wait loop in every pass, quietly, no sleep */
            agx_rb_poll_svc(stw, qta, q3d, s->g.rnd.val_ta, s->g.rnd.val_3d, rb_clk, s, t0, (uint64_t)ms * (f / 1000u), (uint64_t)ms * 200000u, rb_svc_pass, &sx, &p->sv, &pl);
            p->gw.svc_at_ta = p->sv.at_ta; /* in service mode "of it service" counts all service, not only the growth answers */
            p->gw.svc_at_3d = p->sv.at_3d;
        }
        for (; !opt.svc;) {
            agx_rb_poll_ev(stw, qta, q3d, s->g.rnd.val_ta, s->g.rnd.val_3d, rb_clk, s, t0, (uint64_t)ms * (f / 1000u), (uint64_t)ms * 200000u, evwr, evseen, &pl);
            agx_rb_grow_note_stamps(&p->gw, &pl, &ta_noted, &d3_noted);
            if (!pl.ev)
                break;
            {
                const uint64_t t_seen = cnt_now() - t0;
                _Bool bad = 0;
                unsigned n6 = agx_fwring_peek_type(&s->g.fwr, AGX_FWR_EVENT, evseen, pl.ev_wr, AGX_FWR_TYPE_MEM_REQ, &bad);

                evseen = pl.ev_wr;
                if (bad) { /* an index beyond the ring: not ours to interpret inside the interval; the series ends after it */
                    p->ring_bad = 1;
                    break;
                }
                if (n6 != 0) {
                    const uint64_t s0 = cnt_now();
                    const uint32_t seen0 = s->rnd_seen;
                    const uint32_t m0 = s->g.fwr.muted;

                    (void)agx_fwring_drain_quiet(&s->g.fwr, &s->os.os);
                    while (s->rnd_seen < s->g.fwr.memreqs) {
                        struct rnd_ev6 tmp, *o = p->nev < RB_EVDUMP ? &p->ev[p->nev] : &tmp;

                        s->rnd_seen++;
                        rnd_event6_serve(s, o);
                        if (o != &tmp)
                            p->nev++;
                    }
                    agx_rb_grow_add(&p->gw, t_seen, s->rnd_seen - seen0, s0, cnt_now());
                    p->muted += s->g.fwr.muted - m0;
                    if (evrd != NULL)
                        evseen = *evrd; /* everything up to the read index is consumed; whatever was posted since shows as a moved write index */
                }
            }
        }
        RB_HOOK(AGX_RB_OP_INTERVAL_END, r);
        p->log_lines = s->os.log_lines - lines0; /* anything the monitor printed (or an interrupt handler logged) between the kick and the end of the poll */
        /* ---- the timed interval is over ---- */
        rnd_init_sample(s, &gx); /* the same read-out right after the 3D stamp */
        p->gate_post = (uint8_t)gx.cls;
        p->perf_post = gx.perf;
        RB_HOOK(AGX_RB_OP_GATE_POST, r);
        rb_tick_read(s, &p->tk_post); /* tick words (DRAM) right after the 3D stamp (after the timeout when there was none) */
        if (opt.svc) {
            uint32_t hi = 0;

            for (unsigned k = 0; k < 16; k++)
                p->ev_in[k] = (uint16_t)(s->g.fwr.ev_type_n[k] - ev_before[k]);
            for (unsigned k = 16; k < 64; k++)
                hi += s->g.fwr.ev_type_n[k];
            p->ev_in_hi = (uint16_t)(hi - ev_hi_before);
            p->muted = (s->g.fwr.muted + s->g.fwr1.muted) - muted0;
            p->os_muted = s->os.log_muted - os_muted0;
        }
        { /* the firmware's own time words (bytes at +0x950.. of the two records), after the stamps */
            const volatile uint8_t *ta = (const volatile uint8_t *)s->g.rnd.b[AGX_RB_TA].va, *r3 = (const volatile uint8_t *)s->g.rnd.b[AGX_RB_3D].va;

            if (ta && r3) {
                for (unsigned k = 0; k < 24; k++) {
                    p->w_ta[k] = ta[0x950 + k];
                    p->w_3d[k] = r3[0x950 + k];
                }
                p->ta_8a2 = ta[0x8a2];
                p->note_ta = rd32p(ta + AGX_RND_TA_NOTE + 0x20);
                p->note_3d = rd32p(r3 + AGX_RND_3D_NOTE + 0x20);
                p->post_20f4 = rd32p(r3 + 0x20f4);
            }
        }
        RB_HOOK(AGX_RB_OP_WORDS, r);
        p->t_kick = t1 - t0;
        p->ring_stopped = s->g.rings && s->g.fwr.ring[AGX_FWR_EVENT].stopped;
        p->t_ta = pl.t_ta;
        p->t_3d = pl.t_3d;
        p->polls = pl.polls;
        p->ta_seen = pl.ta_seen;
        p->d3_seen = pl.d3_seen;
        p->timed_out = pl.timed_out;
        p->order_bad = pl.order_bad;
        p->ta_stamp = stw[qta];
        p->d3_stamp = stw[q3d];
        p->pst1 = s->g.fw.params.pwr_idle_off ? 0 : agx_rd32(&s->os.os, s->g.dev.gfx_base + 0xd4c004);
        if (pb) {
            agx_dcache_clean(&s->os.os, pb, 0x40);
            p->pbcur = agx_dvfs_get32(pb, AGX_DVFS_PB_CUR);
        }
        (void)agx_gpu_poll_rtkit(&s->g, &ev);
        if (s->g.rings)
            s->drained += agx_gpu_drain_both(&s->g);
        while (s->rnd_seen < s->g.fwr.memreqs) { /* heap growth requests: answered now, after the stamps (a repeat that needed one before finishing shows as a timeout) */
            s->rnd_seen++;
            rnd_event6(s);
        }
        agx_fwring_take_stamps(&s->g.fwr, m);
        p->memreqs = s->g.fwr.memreqs - memreq0;
        p->gj_req = s->g.rnd.gj_req;
        p->gj_ok = s->g.rnd.gj_ok;
        p->gj_denied = s->g.rnd.gj_denied;
        p->gj_unanswered = s->g.rnd.gj_unanswered;
        p->gj_blocks = rnd_grow_blocks_end(&s->g.rnd);
        p->faults = s->g.fwr.faults - faults0;
        p->faulted = p->faults != 0 || s->os.fault || s->g.dev.sapt_fatal;
        if (pms && plp) {
            p->s1_14 = rd32p(pms + AGX_RND_PM_S1 + 0x14);
            p->s1_1c = rd32p(pms + AGX_RND_PM_S1 + 0x1c);
            p->s2_10 = rd32p(pms + AGX_RND_PM_S2 + 0x10);
            p->pml0 = rd32p(plp);
            p->stat = rd32p(pms + AGX_RND_PM_STAT);
            p->s2_54 = rd32p(pms + AGX_RND_PM_S2 + 0x54);
            p->s1_70 = rd32p(pms + AGX_RND_PM_S1 + 0x70);
            p->s1_74 = rd32p(pms + AGX_RND_PM_S1 + 0x74);
            p->s1_78 = rd32p(pms + AGX_RND_PM_S1 + 0x78);
        }
        if (!p->timed_out && !p->faulted && rnd_rec_partial(s, "agxfw render bench", &p->rec) < 0) { /* outside the timed interval; a failed recovery ends the series */
            done = r + 1;
            rc = 1;
            break;
        }
        done = r + 1;
        if (p->timed_out || p->order_bad || p->faulted || p->ring_bad || p->ring_stopped) {
            rc = 1;
            break;
        }
    }
    s->g.rnd.cfg.set[AGX_RK_SKIP_TA] = saved[0];
    s->g.rnd.cfg.set[AGX_RK_SKIP_3D] = saved[1];
    if (fd_on) { /* bit 20: the word goes back as it was read, whether the series completed or ended early (timeout, fault); not written when the window died meanwhile */
        if (!s->os.fault && agx_gpu_regs_ok(&s->g)) {
            agx_power_fender_dyn_gate_restore(&s->g.dev, fd_old);
            fd_back = agx_power_fender_dyn_gate_read(&s->g.dev);
            fd_restored = 1;
        }
    }
    /* ---- every line from here on is outside any timed interval ---- */
    LOG(s, "agxfw render bench: set id %u, %u of %u repeat(s) ran, clock cntpct %llu Hz (tick %llu ns), poll timeout %u ms per repeat; times are from right before the doorbell (TA kick) to the first poll that saw the stamp\n",
        (unsigned)(s->rplf_len ? s->rplf_id : 0u), done, n, (unsigned long long)f, (unsigned long long)agx_rb_ticks_to_ns(1, f), (unsigned)ms);
    LOG(s, "agxfw render bench opts: argument 0x%llx = N %u, gap %u ms (G1: after the prepare step, before the pre-kick read-out and the kick), keep mode %s, service mode %s, warm-up job %s, idle-off devctl 0x0a variant %s\n",
        (unsigned long long)arg, n, opt.gap_ms, opt.keep ? "ON" : "off", opt.svc ? "ON" : "off", opt.warm ? "ON" : "off", opt.idleoff ? "requested (NOT SENT, see next lines)" : "off");
    LOG(s, "agxfw render bench perf-state note: this command does not pin the performance state; every repeat line prints perf_state before -> after and the gate line the state word with GATED / FULL. "
           "`agxfw gpuon <state>` only requests a state (the firmware's controller puts the word back, SPEED.md section 3) and `agxfw dvfs 1 <state>` lowers the cap cfg+0x9c; reference section 8.5 gives no complete host-side pin\n");
    if (tkh.ok) {
        char wms[40], qms[40];

        rb_tk_diff(wms, sizeof wms, 1, 0, h_win);
        rb_tk_diff(qms, sizeof qms, 1, 0, (uint64_t)h_q);
        LOG(s, "agxfw render bench tick header: window PB+0x4 %u clocks (%s at 24 MHz) quantum PB+0x12310 0x%llx (%s) mode PB+0xc %u target PB+0x50 %u state PB+0x2c/0x30/idx %u/%u/%u | caps avg %u fd %u ppm %u c4 %u cc %u cf %u cfg+0x9c %u lowest %u%s | "
               "DRAM words, firmware timebase (24 MHz, agx_dvfs.h:49): offset to cntpct not established%s\n",
            (unsigned)h_win, wms + 1, (unsigned long long)h_q, qms + 1, (unsigned)tkh.mode, (unsigned)tkh.target, (unsigned)h_st0, (unsigned)h_st1, (unsigned)h_idx, (unsigned)h_cap[0], (unsigned)h_cap[1], (unsigned)h_cap[2],
            (unsigned)h_cap[3], (unsigned)h_cap[4], (unsigned)h_cap[5], (unsigned)h_cfgcap, (unsigned)h_min, h_cfg ? "" : " (no config block: 0)", s->g.fw.params.pwr_idle_off ? ", idle-off boot: stale while parked" : "");
    } else
        LOG(s, "agxfw render bench tick header: the power block is not available, no tick words\n");
    if (opt.idleoff) {
        const uint8_t *cfg = s->g.fw.res[AGX_FWRES_CFG].va ? dvfs_cfg(s) : NULL;

        LOG(s, "agxfw render bench: idle-off devctl 0x0a off: NOT SENT: the reference (agx3-render-and-firmware-reference.md section 3.5) names the opcode (GPU idle power off, sets F1 0x102310) but gives no payload / flag layout, and the allowlist (agx_submit.c) holds only 0x1b\n");
        LOG(s, "agxfw render bench: idle-off devctl 0x0a on: NOT SENT (nothing was changed, nothing to restore)\n");
        LOG(s, "agxfw render bench idle-off boot word: boot bit 0x200000 %s in this boot (pwr_idle_off %u)%s; the GPU read-out between jobs tells whether it is gated anyway\n", s->g.fw.params.pwr_idle_off ? "SET" : "clear",
            (unsigned)s->g.fw.params.pwr_idle_off, cfg ? "" : "; config block not available");
        if (cfg)
            LOG(s, "agxfw render bench idle-off config: cfg+0x30 %u, cfg+0x9c0 idle-off delay %u ms, cfg+0x9c4 fender delay %u ms, cfg+0x9c8 early wake %u ms\n", (unsigned)agx_dvfs_get32(cfg, AGX_DVFS_CFG_PWRMGT),
                (unsigned)agx_dvfs_get32(cfg, AGX_DVFS_CFG_IDLE_OFF_MS), (unsigned)agx_dvfs_get32(cfg, AGX_DVFS_CFG_FENDER_OFF_MS), (unsigned)agx_dvfs_get32(cfg, AGX_DVFS_CFG_EARLY_WAKE_MS));
    }
    if (fd_on) {
        LOG(s, "agxfw render bench: fender dyn gate 0x%08x -> 0x%08x (dynamic gating disabled for the series; GPU window +0xd06030, bit 2)\n", (unsigned)fd_old, (unsigned)fd_now);
        if (fd_restored)
            LOG(s, "agxfw render bench: fender dyn gate restored 0x%08x (read back 0x%08x)\n", (unsigned)fd_old, (unsigned)fd_back);
        else
            LOG(s, "agxfw render bench: fender dyn gate NOT restored: the GPU window was not readable after the series (word was 0x%08x before the series)\n", (unsigned)fd_old);
    } else if (fd_read) {
        LOG(s, "agxfw render bench: fender dyn gate word 0x%08x (read only; bit 20 of the argument disables dynamic gating for a series)\n", (unsigned)fd_old);
    } else {
        LOG(s, "agxfw render bench: fender dyn gate word not read (GPU window not readable or GPU parked off)\n");
    }
    if (opt.warm)
        LOG(s, "agxfw render bench warm-up mode: before every timed repeat one full TA + 3D pass of the staged set (service quietly) brings the GPU up; the timed repeat's prepare does not rewrite the target; verdict not meaningful\n");
    if (opt.keep)
        LOG(s, "agxfw render bench keep mode: target not rewritten from repeat 1 on (repeat 0 is prepared as always), verdict not meaningful\n");
    for (unsigned r = 0; r < done; r++) {
        const struct rb_rep *p = &rep[r];

        rb_fmt(&s->os.os, a, sizeof a, p->t_kick, !p->kick_fail && !p->prep_fail);
        rb_fmt(&s->os.os, b, sizeof b, p->t_ta, p->ta_seen);
        rb_fmt(&s->os.os, c, sizeof c, p->t_3d, p->d3_seen);
        LOG(s, "agxfw render bench rep %u%s: kick %s us TA %s us 3D %s us | perf_state %x -> %x pb_cur %u | %llu polls | stamps TA %08x 3D %08x | memreq %u type-4 %u | log lines in interval %u%s%s%s%s%s\n", r,
            r == 0 ? " (first run)" : "", a, b, c, (unsigned)p->pst0, (unsigned)p->pst1, (unsigned)p->pbcur, (unsigned long long)p->polls, (unsigned)p->ta_stamp, (unsigned)p->d3_stamp,
            (unsigned)p->memreqs, (unsigned)p->faults, (unsigned)p->log_lines, p->timed_out ? " TIMEOUT" : "", p->order_bad ? " ORDER(3D stamp before TA stamp)" : "", p->faulted ? " FAULT" : "",
            p->prep_fail ? " PREPARE-FAILED" : "", p->kick_fail ? " KICK-FAILED" : "");
        { /* heap-growth service inside the interval (new lines; the line above is unchanged) */
            char d[40], e2[40], g1[40], g2[40], g3[40], g4[40];

            rb_fmt(&s->os.os, d, sizeof d, p->gw.t_first, p->gw.n != 0);
            rb_fmt(&s->os.os, e2, sizeof e2, p->gw.svc_total, 1);
            rb_fmt(&s->os.os, g1, sizeof g1, p->t_ta, p->ta_seen);
            rb_fmt(&s->os.os, g2, sizeof g2, p->gw.svc_at_ta, p->ta_seen);
            rb_fmt(&s->os.os, g3, sizeof g3, p->t_3d, p->d3_seen);
            rb_fmt(&s->os.os, g4, sizeof g4, p->gw.svc_at_3d, p->d3_seen);
            LOG(s, "agxfw render bench rep %u grow: %u request(s) served in the interval, first %s us after the kick, service total %s us | raw TA %s us (of it service %s us) raw 3D %s us (of it service %s us) | fwring lines muted %u%s%s\n",
                r, (unsigned)p->gw.n, d, e2, g1, g2, g3, g4, (unsigned)p->muted, p->ring_bad ? " EVENT-RING-INDEX-BEYOND-SLOTS" : "", p->ring_stopped ? " EVENT-RING-STOPPED" : "");
            for (unsigned k = 0; k < p->nev; k++)
                rnd_event6_log(s, &p->ev[k]);
            if (p->gw.n > p->nev)
                LOG(s, "agxfw render bench rep %u grow: %u more request(s) served, dwords not kept\n", r, (unsigned)(p->gw.n - p->nev));
            LOG(s, "agxfw render grow: render 19 rep %u: job summary: %u growth request(s): %u served (grown 1), %u refused (grown 0, no block left), %u not answered; blocks at the end %u of maximum %u; maximum %s; %u request line pair(s) muted\n",
                r, (unsigned)p->gj_req, (unsigned)p->gj_ok, (unsigned)p->gj_denied, (unsigned)p->gj_unanswered, (unsigned)p->gj_blocks, rnd_knob_of(&s->g.rnd, AGX_RK_PM_BLOCKS), p->gj_denied ? "HIT" : "not hit",
                (unsigned)(p->gj_req > p->nev ? p->gj_req - p->nev : 0)); /* the bench keeps the dwords of the first RB_EVDUMP requests of a repeat and prints those; the others are counted */
            if (p->gj_denied) { /* a refused request: the repeat's picture is wrong and its time is not a render time; the series is marked */
                char gw[32];

                rg_f(s, gw, sizeof gw, "render 19 rep %u", r);
                rnd_grow_exhausted_norerun(s, gw, p->gj_req, p->gj_denied, p->gj_blocks, rnd_knob_of(&s->g.rnd, AGX_RK_PM_BLOCKS));
                ex_reps++;
            }
            if (r > 0) {
                v_gn[ngr] = p->gw.n;
                v_gs[ngr++] = p->gw.svc_total;
                if (p->gw.n)
                    v_gf[nfr++] = p->gw.t_first;
            }
        }
        { /* speed experiments: the new per-repeat lines (the lines above are unchanged) */
            char kt[40], pt[40], it[40], dt[40];
            uint64_t idle = 0, dd = 0;
            const int idle_ok = r > 0 && agx_rb_idle_ticks(rep[r - 1].d3_seen, rep[r - 1].t0_abs, rep[r - 1].t_3d, p->t0_abs, &idle);
            const _Bool dd_ok = p->ta_seen && p->d3_seen && p->t_3d >= p->t_ta;
            const uint32_t ta_s = (uint32_t)agx_rb_le(p->w_ta + 7, 4), ta_e = (uint32_t)agx_rb_le(p->w_ta + 15, 4), d3_s = (uint32_t)agx_rb_le(p->w_3d + 7, 4), d3_e = (uint32_t)agx_rb_le(p->w_3d + 15, 4);

            if (dd_ok)
                dd = p->t_3d - p->t_ta;
            rb_fmt(&s->os.os, kt, sizeof kt, p->t_kick_at, !p->prep_fail && !p->kick_fail);
            rb_fmt(&s->os.os, pt, sizeof pt, p->t_prep, 1);
            rb_fmt(&s->os.os, it, sizeof it, idle, idle_ok);
            rb_fmt(&s->os.os, dt, sizeof dt, dd, dd_ok);
            char rv[40], ri[120];

            ri[0] = 0;
            if (r > 0 && rep[r - 1].rec.ran) { /* the idle time of this repeat contains the recovery that ran after the previous one */
                size_t o2;

                rec_us(rv, sizeof rv, rep[r - 1].rec.ticks);
                o2 = ap(ri, 0, sizeof ri, " (CONTAINS the partial-render recovery after the previous repeat: ");
                o2 = ap(ri, o2, sizeof ri, rv);
                (void)ap(ri, o2, sizeof ri, " us)");
            }
            LOG(s, "agxfw render bench rep %u time: kick at %s us since the start of the series | prepare %s us%s | idle before kick (previous 3D stamp -> this kick) %s us%s | gap %u ms | 3D stamp - TA stamp %s us\n", r, kt, pt,
                p->keep ? " (keep: target not rewritten)" : "", it, ri, (unsigned)p->gap_ms, dt);
            if (p->rec.ran) {
                char rl[40];

                rec_us(rv, sizeof rv, p->rec.ticks);
                rec_us(rl, sizeof rl, p->rec.log_ticks);
                LOG(s, "agxfw render bench rep %u recover: %s us (of it console log output %s us in %u printed line(s), %u muted); it ran after this repeat's 3D stamp, outside the timed interval, and is part of the next repeat's idle time\n", r, rv, rl,
                    p->rec.lines, p->rec.muted);
                v_rc[nrc] = p->rec.ticks;
                v_rl[nrc++] = p->rec.log_ticks;
            } else
                LOG(s, "agxfw render bench rep %u recover: - (no recovery ran after this repeat: switch `render 22` off, no partial render, or a timed-out / faulted repeat)\n", r);
            LOG(s, "agxfw render bench rep %u gate: before kick %s perf_state %x | after 3D stamp %s perf_state %x | (GATED = the four registers of the `init kick` read-out all read 0)\n", r, rb_gate_name(p->gate_pre),
                (unsigned)p->perf_pre, rb_gate_name(p->gate_post), (unsigned)p->perf_post);
            { /* raw bytes + the candidate fields at the positions rnd_log_result prints */
                char hx[2][56];

                for (unsigned k2 = 0; k2 < 2; k2++) {
                    const uint8_t *w = k2 ? p->w_3d : p->w_ta;
                    size_t o = 0;

                    hx[k2][0] = 0;
                    for (unsigned k = 0; k < 24; k++) {
                        o = ap(hx[k2], o, sizeof hx[k2], w[k] < 16 ? "0" : "");
                        o = aphex(hx[k2], o, sizeof hx[k2], w[k]);
                    }
                }
                LOG(s, "agxfw render bench rep %u fw words (meaning not established, units unknown): TA rec +0x8a2 %u | notifier +0x20 TA %x 3D %x | raw +0x950..+0x967 TA %s 3D %s | u32 at +0x957 / +0x95f (the bytes `TA rec +0x8a2 ... start/end time words` prints): "
                       "TA %x %x 3D %x %x | candidate differences (mod 2^32): TA start->end %u, 3D start->end %u, TA end->3D start %u\n", r, (unsigned)p->ta_8a2, (unsigned)p->note_ta, (unsigned)p->note_3d, hx[0], hx[1],
                    (unsigned)ta_s, (unsigned)ta_e, (unsigned)d3_s, (unsigned)d3_e, (unsigned)(ta_e - ta_s), (unsigned)(d3_e - d3_s), (unsigned)(d3_s - ta_e));
            }
            LOG(s, "agxfw render bench rep %u partial: before kick S2 +54 %x S1 +70 %x +74 %x +78 %x 3D rec +20f4 %x | after S2 +54 %x S1 +70 %x +74 %x +78 %x 3D rec +20f4 %x\n", r, (unsigned)p->pre_s2_54,
                (unsigned)p->pre_s1_70, (unsigned)p->pre_s1_74, (unsigned)p->pre_s1_78, (unsigned)p->pre_20f4, (unsigned)p->s2_54, (unsigned)p->s1_70, (unsigned)p->s1_74, (unsigned)p->s1_78, (unsigned)p->post_20f4);
            { /* tick read-out: the power-block tick words before the kick and after the 3D stamp (new line; all reads were outside the interval) */
                const struct rb_tick *a0 = &p->tk_pre, *a1 = &p->tk_post;
                const _Bool both = a0->ok && a1->ok, moved = both && a1->t_last != a0->t_last, prev_ok = r > 0 && rep[r - 1].tk_post.ok && a0->ok;
                char tin[72], tgap[72], tpp[72], tnx[72], ts0[40], ts1[40];

                rb_tk_diff(tin, sizeof tin, both, a0->t_last, a1->t_last);
                rb_tk_diff(tgap, sizeof tgap, prev_ok, prev_ok ? rep[r - 1].tk_post.t_last : 0, a0->t_last);
                rb_tk_diff(tpp, sizeof tpp, r > 0 && rep[r - 1].tk_pre.ok && a0->ok, r > 0 ? rep[r - 1].tk_pre.t_last : 0, a0->t_last);
                rb_tk_diff(tnx, sizeof tnx, a0->ok, a0->t_last, a0->t_next);
                rb_fmt(&s->os.os, ts0, sizeof ts0, a0->clk - tser, a0->ok && a0->clk >= tser);
                rb_fmt(&s->os.os, ts1, sizeof ts1, a1->clk - tser, a1->ok && a1->clk >= tser);
                if (both) {
                    tk_n++;
                    tk_in += moved;
                    if (p->timed_out) {
                        tk_to++;
                        tk_to_adv += moved;
                        if (tk_to_rep < 0)
                            tk_to_rep = (int)r;
                    }
                }
                if (a0->ok && a1->ok) {
                    LOG(s, "agxfw render bench rep %u tick: before the kick (series +%s us): T_LAST 0x%llx T_NEXT 0x%llx T_DELTA %u mode %u target %u cur %u | after the 3D stamp%s (series +%s us): T_LAST 0x%llx T_NEXT 0x%llx "
                           "T_DELTA %u mode %u target %u cur %u\n", r, ts0, (unsigned long long)a0->t_last, (unsigned long long)a0->t_next, (unsigned)a0->delta, (unsigned)a0->mode,
                        (unsigned)a0->target, (unsigned)a0->cur, p->timed_out ? " (the timeout)" : "", ts1, (unsigned long long)a1->t_last, (unsigned long long)a1->t_next, (unsigned)a1->delta,
                        (unsigned)a1->mode, (unsigned)a1->target, (unsigned)a1->cur);
                    LOG(s, "agxfw render bench rep %u tick diff: T_LAST kick -> 3D stamp %s (%s) | T_LAST previous repeat's after-read -> this before-read %s | T_LAST previous before-read -> this before-read %s | T_NEXT - T_LAST before the kick %s | "
                           "firmware timebase, offset to cntpct not established\n", r, tin, moved ? "a tick inside the job" : "no tick inside the job", tgap, tpp, tnx);
                }
                else
                    LOG(s, "agxfw render bench rep %u tick: power block not readable, no tick words\n", r);
                if (a0->ok && a1->ok) { /* the sample window (T_WEND steps by PB+0x4 clocks): where in its window the repeat started and ended */
                    const uint32_t win = agx_dvfs_get32((const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW], AGX_DVFS_PB_WINDOW_AIC);
                    char ph0[72], ph1[72];

                    rb_tk_phase(ph0, sizeof ph0, a0->t_last, a0->t_wend, win);
                    rb_tk_phase(ph1, sizeof ph1, a1->t_last, a1->t_wend, win);
                    LOG(s, "agxfw render bench rep %u tick window: before the kick T_WEND 0x%llx, T_LAST %s into its window | after the 3D stamp%s T_WEND 0x%llx, T_LAST %s into its window | window end crossed between the two reads: %s | window %u ticks\n",
                        r, (unsigned long long)a0->t_wend, ph0, p->timed_out ? " (the timeout)" : "", (unsigned long long)a1->t_wend, ph1, a1->t_wend != a0->t_wend ? "YES" : "no", (unsigned)win);
                }
            }
            if (opt.warm) {
                char w1[40], w2[40], w3[40], w4[40];

                rb_fmt(&s->os.os, w1, sizeof w1, p->t_prep_w, 1);
                rb_fmt(&s->os.os, w2, sizeof w2, p->t_warm, !p->warm_fail);
                rb_fmt(&s->os.os, w3, sizeof w3, p->t_prep, 1);
                rb_fmt(&s->os.os, w4, sizeof w4, p->t_wd_to_kick, !p->prep_fail && !p->kick_fail);
                LOG(s, "agxfw render bench rep %u warm-up: warm-up prepare %s us, warm-up kick -> 3D stamp %s us | timed prepare (target not rewritten) %s us | warm-up completion -> timed kick (prepare + gap + read-out) %s us\n", r, w1, w2, w3, w4);
            }
            if (opt.svc) {
                char st[40], et[64];

                rb_fmt(&s->os.os, st, sizeof st, p->sv.total, 1);
                rb_ev_types(et, sizeof et, p);
                LOG(s, "agxfw render bench rep %u service: %u pass(es), %u with work, service total %s us | event-ring entries consumed in the interval by type (hex type:count) %s | mailbox words %u | muted lines: fwring %u, log %u\n", r,
                    (unsigned)p->sv.passes, (unsigned)p->sv.worked, st, et, (unsigned)p->svc_mbox, (unsigned)p->muted, (unsigned)p->os_muted);
            } else if (p->timed_out)
                LOG(s, "agxfw render bench hint: repeat %u timed out with service mode off; a pass with partial renders or heap growth needs the host service inside the interval: add bit 17 to the argument (0x%llx)\n", r,
                    (unsigned long long)(arg | AGX_RB_OPT_SVC));
            if (r > 0) {
                steady_n++;
                if (p->gate_pre == AGX_RND_INIT_GATED)
                    gated_steady++;
                v_pp[npp++] = p->t_prep;
                if (opt.warm && !p->warm_fail)
                    v_wk[nwk++] = p->t_wd_to_kick;
                if (idle_ok)
                    v_id[nid++] = idle;
                if (dd_ok)
                    v_dd[ndd++] = dd;
                if (opt.svc) {
                    v_sv[nsv] = p->sv.total;
                    v_sp[nsv++] = p->sv.passes;
                }
            }
            if (p->gate_pre == AGX_RND_INIT_GATED)
                gated_all++;
        }
        if (p->warm_fail)
            LOG(s, "agxfw render bench rep %u warm-up: FAILED (%s), the series ends here, nothing was timed for this repeat\n", r,
                p->warm_fail == 1 ? "prepare refused" : p->warm_fail == 2 ? "kick failed" : "stamps not seen within the timeout: with service mode off a partial-render set cannot finish; the warm-up always runs the quiet service");
        lines_in += p->log_lines;
        touts += p->timed_out;
        flts += p->faulted;
        if (r > 0 && p->ta_seen) /* repeats 1.. : the steady set (repeat 0 carries first-run effects: caches, first power-up) */
            v_ta[nta++] = p->t_ta;
        if (r > 0 && p->d3_seen)
            v_3d[n3d++] = p->t_3d;
        if (p->pst1 < pmin)
            pmin = p->pst1;
        if (p->pst1 > pmax)
            pmax = p->pst1;
    }
    if (done > 0) {
        rb_fmt(&s->os.os, a, sizeof a, rep[0].t_ta, rep[0].ta_seen);
        rb_fmt(&s->os.os, b, sizeof b, rep[0].t_3d, rep[0].d3_seen);
        LOG(s, "agxfw render bench first run: TA %s us 3D %s us (kept out of the statistics below)\n", a, b);
    }
    rb_stat_line(s, "TA", v_ta, nta);
    rb_stat_line(s, "3D", v_3d, n3d);
    rb_stat_line(s, "3D stamp - TA stamp", v_dd, ndd);
    rb_stat_line(s, "idle before kick", v_id, nid);
    {
        struct agx_rb_stat rs, rl;
        char a1[40], m1[40], x1[40], l1[40];

        agx_rb_stat_calc(v_rc, nrc, &rs);
        agx_rb_stat_calc(v_rl, nrc, &rl);
        rb_fmt(&s->os.os, a1, sizeof a1, rs.min, rs.n != 0);
        rb_fmt(&s->os.os, m1, sizeof m1, rs.med, rs.n != 0);
        rb_fmt(&s->os.os, x1, sizeof x1, rs.max, rs.n != 0);
        rb_fmt(&s->os.os, l1, sizeof l1, rl.med, rl.n != 0);
        LOG(s, "agxfw render bench partial-render recovery (all repeats that ran one, the first included): n %u min %s med %s max %s us; median console log output inside it %s us\n", (unsigned)rs.n, a1, m1, x1, l1);
    }
    rb_stat_line(s, "prepare", v_pp, npp);
    if (opt.warm)
        rb_stat_line(s, "warm-up completion -> timed kick", v_wk, nwk);
    if (opt.svc) {
        struct agx_rb_stat sp;

        rb_stat_line(s, "service total", v_sv, nsv);
        agx_rb_stat_calc(v_sp, nsv, &sp);
        LOG(s, "agxfw render bench steady service passes: n %u min %llu med %llu max %llu per repeat\n", sp.n, (unsigned long long)sp.min, (unsigned long long)sp.med, (unsigned long long)sp.max);
    }
    if (done > 0) {
        struct agx_rb_stat gst;

        rb_fmt(&s->os.os, a, sizeof a, rep[0].gw.svc_total, 1);
        rb_fmt(&s->os.os, b, sizeof b, rep[0].gw.t_first, rep[0].gw.n != 0);
        LOG(s, "agxfw render bench first run grow: %u request(s), first %s us after the kick, service total %s us (kept out of the statistics below)\n", (unsigned)rep[0].gw.n, b, a);
        agx_rb_stat_calc(v_gn, ngr, &gst);
        LOG(s, "agxfw render bench steady grows: n %u min %llu med %llu max %llu request(s) per repeat\n", gst.n, (unsigned long long)gst.min, (unsigned long long)gst.med, (unsigned long long)gst.max);
        rb_stat_line(s, "grow service", v_gs, ngr);
        rb_stat_line(s, "first grow at", v_gf, nfr);
    }
    if (done > 0)
        LOG(s, "agxfw render bench perf: perf_state before the first repeat %x, after each repeat min %x max %x (%s), pb_cur after the last %u (perf_state is the word at GPU +0xd4c004, 0 = GPU off; idle-off images read 0)\n",
            (unsigned)rep[0].pst0, (unsigned)pmin, (unsigned)pmax, pmin == pmax ? "constant" : "CHANGED during the series", (unsigned)rep[done - 1].pbcur);
    if (done > 0) {
        const struct rb_rep *p = &rep[done - 1];

        LOG(s, "agxfw render bench heap (after the last repeat): pm S1 +0x14 %x +0x1c %x | S2 +0x10 %08x | PML+0 %08x | stat %08x | s2 +54 %x (partial passes) S1 +70 %x +74 %x +78 %x | EL2 pool used %llu high %llu of %llu bytes\n",
            (unsigned)p->s1_14, (unsigned)p->s1_1c, (unsigned)p->s2_10, (unsigned)p->pml0, (unsigned)p->stat, (unsigned)p->s2_54, (unsigned)p->s1_70, (unsigned)p->s1_74, (unsigned)p->s1_78,
            (unsigned long long)s->os.pool_used, (unsigned long long)s->os.pool_high, (unsigned long long)s->os.pool_bytes);
    }
    if (npp) { /* the prepare step against the firmware's idle timers, when the config block says them */
        const uint8_t *cfg = s->g.fw.res[AGX_FWRES_CFG].va ? dvfs_cfg(s) : NULL;
        uint64_t mx = 0;

        for (unsigned k = 0; k < npp; k++)
            if (v_pp[k] > mx)
                mx = v_pp[k];
        rb_fmt(&s->os.os, a, sizeof a, mx, 1);
        if (cfg) {
            const uint32_t d0 = agx_dvfs_get32(cfg, AGX_DVFS_CFG_IDLE_OFF_MS), d1 = agx_dvfs_get32(cfg, AGX_DVFS_CFG_FENDER_OFF_MS);

            LOG(s, "agxfw render bench prepare vs idle timeout: max steady prepare %s us against cfg+0x9c0 idle-off delay %u ms (%s) and cfg+0x9c4 fender delay %u ms (%s); idle-off is %s in this boot word\n", a, (unsigned)d0,
                mx <= (uint64_t)d0 * (f / 1000u) ? "prepare is not longer" : "prepare is LONGER", (unsigned)d1, mx <= (uint64_t)d1 * (f / 1000u) ? "prepare is not longer" : "prepare is LONGER",
                s->g.fw.params.pwr_idle_off ? "ON" : "off, the delays are not applied by the firmware as far as we know");
        } else
            LOG(s, "agxfw render bench prepare vs idle timeout: max steady prepare %s us; the config block is not available, no timeout to compare with\n", a);
    }
    { /* one line per series */
        char m1[40], m2[40], m3[40], m4[40];

        rb_med_str(&s->os.os, m1, sizeof m1, v_ta, nta);
        rb_med_str(&s->os.os, m2, sizeof m2, v_dd, ndd);
        rb_med_str(&s->os.os, m3, sizeof m3, v_id, nid);
        rb_med_str(&s->os.os, m4, sizeof m4, v_pp, npp);
        LOG(s, "agxfw render bench summary: gap %u ms keep %u service %u | steady n %u: median TA stamp %s us, 3D stamp - TA stamp %s us, idle before kick %s us, prepare %s us | gated before the kick: %u of %u steady repeats (%u of %u incl. the first)\n",
            opt.gap_ms, (unsigned)opt.keep, (unsigned)opt.svc, steady_n, m1, m2, m3, m4, gated_steady, steady_n, gated_all, done);
    }
    LOG(s, "agxfw render bench tick summary: %u of %u repeat(s) with both reads have a change of T_LAST between the kick and the 3D stamp (a firmware tick inside the kick -> 3D interval); %s\n", tk_in, tk_n,
        tk_to == 0 ? "no timed-out repeat" : tk_to_adv == tk_to ? "timed-out repeat: T_LAST advanced during the wait (the firmware kept ticking while the job did not complete)" :
        tk_to_adv == 0 ? "timed-out repeat: T_LAST did NOT advance during the wait (no tick at all in the wait)" : "timed-out repeats: T_LAST advanced in some of them only");
    if (tk_to_rep >= 0)
        LOG(s, "agxfw render bench tick summary: first timed-out repeat %d (see its tick line)\n", tk_to_rep);
    LOG(s, "agxfw render bench: %s: %u of %u repeat(s) done, %u timeout(s), %u fault(s), %u log line(s) inside the timed intervals\n", rc == 0 && done == n && lines_in == 0 ? "COMPLETED" : "NOT completed", done, n,
        touts, flts, lines_in);
    if (ex_reps)
        LOG(s, "agxfw render grow: render 19: SERIES MARKED: %u of %u repeat(s) exhausted the heap (refused growth request, wrong picture, not a render time); exclude this series from any timing, rerun it with `render 25 0` or a bigger pool\n",
            ex_reps, n);
    return ksm_end(s, rc == 0 && done == n && lines_in == 0);
}
#endif /* AGX_DIAG */

/* The stick reads of `agxfw render 11` (agx_rplfile.h); the EL2 image overrides them (agx_fwboot_hw.c), the default is no stick */
__attribute__((weak)) int agx_rplfile_size(const char *path, uint64_t *size)
{
    (void)path;
    (void)size;
    return -2;
}
__attribute__((weak)) int agx_rplfile_read(const char *path, uint64_t off, void *dst, uint32_t n)
{
    (void)path;
    (void)off;
    (void)dst;
    (void)n;
    return -1;
}

/* replay data of `agxfw render 9`: the container of tools/agxcap/gen_replay.py when the image is built with AGX_REPLAY_C=<its --c-out file>, else none */
__attribute__((weak)) const void *agx_replay_data(size_t *len)
{
    *len = 0;
    return NULL;
}

/* The container `render 9` / `render 10` use: the one loaded from the stick (`render 11`) when there is one, else the one linked in (AGX_REPLAY_C) */
static const void *rnd_image(struct agx_fwboot *s, size_t *n)
{
    if (s->rplf_buf != NULL && s->rplf_len != 0) {
        *n = (size_t)s->rplf_len;
        return s->rplf_buf;
    }
    return agx_replay_data(n);
}

/* Read /agxreplay/<name>.crc + .rpl into dst (AGX_RPLF_MAX bytes), check CRC, magic, size and bounds. 0 = ok, *size set; 1 = refused (logged). */
static int rnd_read_piece(struct agx_fwboot *s, const char *name, void *dst, uint64_t *size_out)
{
    char path[64], crct[16];
    uint64_t size = 0, csize = 0;
    uint32_t want, got = 0;
    int rc;
    const char *why;

    agx_rplf_path_name(name, ".crc", path, sizeof path);
    rc = agx_rplfile_size(path, &csize);
    if (rc == -2) {
        LOG(s, "agxfw render 11: no stick volume mounted by the USB host stack (carrier plugged into the M5? `usb2` state), nothing read\n");
        return 1;
    }
    if (rc != 0 || csize < 8 || csize > sizeof crct) {
        LOG(s, "agxfw render 11: %s: missing or not 8..%u bytes (the sidecar is mandatory: tools/agx3asm/agxreplay-stage.sh writes it), nothing read\n", path, (unsigned)sizeof crct);
        return 1;
    }
    if (agx_rplfile_read(path, 0, crct, (uint32_t)csize) != (int)csize || agx_rplf_parse_crc(crct, (size_t)csize, &want) != 0) {
        LOG(s, "agxfw render 11: %s: unreadable or not 8 hex digits\n", path);
        return 1;
    }
    agx_rplf_path_name(name, ".rpl", path, sizeof path);
    rc = agx_rplfile_size(path, &size);
    if (rc != 0 || size < AGX_RPL_HDR || size > AGX_RPLF_MAX) {
        LOG(s, "agxfw render 11: %s: %s (limit %u bytes), nothing read\n", path, rc != 0 ? "no such file" : "size out of range", (unsigned)AGX_RPLF_MAX);
        return 1;
    }
    for (uint64_t off = 0; off < size; off += 0x100000u) {
        uint32_t n = size - off < 0x100000u ? (uint32_t)(size - off) : 0x100000u;

        if (agx_rplfile_read(path, off, (uint8_t *)dst + off, n) != (int)n) {
            LOG(s, "agxfw render 11: %s: short read at %llu\n", path, (unsigned long long)off);
            return 1;
        }
    }
    why = agx_rplf_check(dst, (size_t)size, want, &got);
    if (why) {
        LOG(s, "agxfw render 11: %s REFUSED (%s): %llu bytes, crc 0x%08x, sidecar 0x%08x\n", path, why, (unsigned long long)size, got, want);
        return 1;
    }
    LOG(s, "agxfw render 11: %s read: %llu bytes, crc 0x%08x matches the sidecar\n", path, (unsigned long long)size, got);
    *size_out = size;
    return 0;
}

/* the expected render target of a set: /agxreplay/<exp>.exp, AGXEXP01 with its own CRC (agx_rplfile.h) */
static int rnd_read_exp(struct agx_fwboot *s, const struct agx_rplf_set *set)
{
    char path[64];
    uint64_t size = 0;

    s->rplf_x_ok = 0;
    s->rplf_xname = NULL;
    agx_rplf_exp_path(set, path, sizeof path);
    if (agx_rplfile_size(path, &size) != 0 || size < 0x40 || size > AGX_EXP3_MAX) {
        LOG(s, "agxfw render 11: %s: missing or out of range (0x40..%u bytes, %u for AGXEXP03), nothing read\n", path, (unsigned)AGX_EXP_MAX, (unsigned)AGX_EXP3_MAX);
        return 1;
    }
    if (size > AGX_EXP_MAX) { /* only an AGXEXP03 (checksums of a big target) may be larger than the verbatim limit */
        uint8_t m[8];

        if (agx_rplfile_read(path, 0, m, 8) != 8 || memcmp(m, "AGXEXP03", 8) != 0) {
            LOG(s, "agxfw render 11: %s: %llu bytes: more than %u needs the AGXEXP03 format, nothing read\n", path, (unsigned long long)size, (unsigned)AGX_EXP_MAX);
            return 1;
        }
    }
    if (s->rplf_exp != NULL && s->rplf_exp_cap < size) { /* a gate 12 expectation larger than the buffer of an earlier load: take a bigger one */
        agx_free_coherent(&s->os.os, s->rplf_exp, s->rplf_exp_cap);
        s->rplf_exp = NULL;
    }
    if (s->rplf_exp == NULL) {
        uint64_t pa;
        uint32_t cap = size <= 0x10000 ? 0x10000u : (uint32_t)((size + 0xffff) & ~0xffffull); /* 64 KiB for a triangle set (as before), the file size rounded up for gate 12 */

        s->rplf_exp = agx_alloc_coherent(&s->os.os, cap, 0x4000, &pa);
        if (s->rplf_exp == NULL) {
            LOG(s, "agxfw render 11: the EL2 pool has no room for the %u-byte expected-target buffer (pool used %llu high %llu of %llu)\n", (unsigned)cap,
                (unsigned long long)s->os.pool_used, (unsigned long long)s->os.pool_high, (unsigned long long)s->os.pool_bytes);
            return 1;
        }
        s->rplf_exp_cap = cap;
    }
    s->rplf_x2_on = 0;
    for (uint64_t off = 0; off < size; off += 0x100000u) { /* 1 MiB reads, as the containers */
        uint32_t n = size - off < 0x100000u ? (uint32_t)(size - off) : 0x100000u;

        if (agx_rplfile_read(path, off, (uint8_t *)s->rplf_exp + off, n) != (int)n) {
            LOG(s, "agxfw render 11: %s: unreadable\n", path);
            return 1;
        }
    }
    if (((const uint8_t *)s->rplf_exp)[7] == '3') { /* AGXEXP03: chunk checksums of every target (agx_rplfile.h) */
        if (agx_exp3_open(&s->rplf_x2, s->rplf_exp, (size_t)size) != 0) {
            LOG(s, "agxfw render 11: %s: not a valid AGXEXP03 (magic, count, bounds, runs, chunking, tag plane, crc)\n", path);
            return 1;
        }
        s->rplf_x2_on = 1;
        s->rplf_x_ok = 1;
        s->rplf_xname = set->name;
        for (unsigned i = 0; i < s->rplf_x2.n; i++) {
            const struct agx_exp2_tgt *t = &s->rplf_x2.t[i];

            LOG(s, "agxfw render 11: %s target %u %s: %ux%u fmt %u, %u bytes at captured VA 0x%llx, %u pre-pass run(s), %u checksums of %u bytes%s, crc ok\n", set->name, i, t->name, (unsigned)t->w,
                (unsigned)t->h, (unsigned)t->fmt, (unsigned)t->len, (unsigned long long)t->gpu, (unsigned)t->nrun, (unsigned)t->nchunk, 1u << t->chunk_log2,
                t->tags ? " + tag plane" : "");
        }
        return 0;
    }
    if (((const uint8_t *)s->rplf_exp)[7] == '2') { /* AGXEXP02: gate 12, every target of the pass */
        if (agx_exp2_open(&s->rplf_x2, s->rplf_exp, (size_t)size) != 0) {
            LOG(s, "agxfw render 11: %s: not a valid AGXEXP02 (magic, count, bounds, runs, crc)\n", path);
            return 1;
        }
        s->rplf_x2_on = 1;
        s->rplf_x_ok = 1;
        s->rplf_xname = set->name;
        for (unsigned i = 0; i < s->rplf_x2.n; i++) {
            const struct agx_exp2_tgt *t = &s->rplf_x2.t[i];

            LOG(s, "agxfw render 11: %s target %u %s: %ux%u fmt %u, %u bytes at captured VA 0x%llx, %u pre-pass run(s)%s, crc ok\n", set->name, i, t->name, (unsigned)t->w,
                (unsigned)t->h, (unsigned)t->fmt, (unsigned)t->len, (unsigned long long)t->gpu, (unsigned)t->nrun, t->pre ? " + full pre-pass image" : "");
        }
        return 0;
    }
    if (agx_exp_open(&s->rplf_x, s->rplf_exp, (size_t)size) != 0) {
        LOG(s, "agxfw render 11: %s: unreadable or not a valid AGXEXP01 (magic, bounds, crc)\n", path);
        return 1;
    }
    s->rplf_x_ok = 1;
    s->rplf_xname = set->name;
    LOG(s, "agxfw render 11: %s read: expected render target %ux%u, storage %u bytes + %u tag bytes (%u of them 0x03), crc ok\n", path, (unsigned)s->rplf_x.w, (unsigned)s->rplf_x.h,
        (unsigned)s->rplf_x.sto, (unsigned)s->rplf_x.tag_len, (unsigned)s->rplf_x.ntag3);
    return 0;
}

/* `agxfw render 11 <id>` (agx_rplfile.h): read container(s) from the carrier stick into the EL2 pool, check CRC, magic, size and bounds, and make the result the container of
 * `render 9` / `render 10`. id 1..5: one container. id 6..: a triangle set = scene piece + heap pieces merged (agx_rpl_append) + the expected render target for `render 12`.
 * id 0 drops everything. The set buffer (AGX_RPLF_MAX) is taken from the pool once and reused; the piece buffer only while a set loads. */
static int rnd_load(struct agx_fwboot *s, uint64_t id)
{
    const struct agx_rplf_set *set = id > agx_rplf_count() ? agx_rplf_set((unsigned)id) : NULL;
    const char *piece[AGX_RPLF_SET_PIECES] = {agx_rplf_name((unsigned)id), NULL, NULL};
    uint64_t size = 0, len = 0;
    void *tmp = NULL;

    if (id == 0) {
        s->rplf_len = 0;
        s->rplf_id = 0;
        s->rplf_x_ok = 0;
        LOG(s, "agxfw render 11: loaded container dropped (render 9 / 10 use the linked-in one%s)\n", agx_replay_data(&(size_t){0}) ? "" : ", none is linked in");
        return 0;
    }
    if (set)
        for (unsigned i = 0; i < AGX_RPLF_SET_PIECES; i++)
            piece[i] = set->piece[i];
    if (!piece[0]) {
        LOG(s, "agxfw render 11: id %llu is not a container (1..%u: r2_clrsz_64x64, r_clear, r2_t0_heap, r_tri, r2_t0; %u..%u: sets tri, tri2, trifs, then the gate 12 sets g12_*; %u..%u: the second segment, big clear targets), nothing read\n", (unsigned long long)id,
            agx_rplf_count(), agx_rplf_count() + 1, agx_rplf_count() + agx_rplf_set_count(), AGX_RPLF_ID2, AGX_RPLF_ID2 + agx_rplf_set2_count() - 1);
        return 1;
    }
    if (s->rplf_buf == NULL) {
        uint64_t pa;

        s->rplf_buf = agx_alloc_coherent(&s->os.os, AGX_RPLF_MAX, 0x4000, &pa);
        if (s->rplf_buf == NULL) {
            LOG(s, "agxfw render 11: the EL2 pool has no room for the %u-byte load buffer (pool used %llu high %llu of %llu)\n", (unsigned)AGX_RPLF_MAX,
                (unsigned long long)s->os.pool_used, (unsigned long long)s->os.pool_high, (unsigned long long)s->os.pool_bytes);
            return 1;
        }
    }
    s->rplf_len = 0; /* a failed load leaves nothing half-loaded */
    s->rplf_id = 0;
    s->rplf_x_ok = 0;
    if (rnd_read_piece(s, piece[0], s->rplf_buf, &size))
        return 1;
    len = size;
    for (unsigned i = 1; i < AGX_RPLF_SET_PIECES && piece[i]; i++) {
        uint64_t pa, psz = 0;
        size_t l = (size_t)len;
        agx_status st;

        if (tmp == NULL) {
            tmp = agx_alloc_coherent(&s->os.os, AGX_RPLF_MAX, 0x4000, &pa);
            if (tmp == NULL) {
                LOG(s, "agxfw render 11: the EL2 pool has no room for the %u-byte piece buffer (pool used %llu high %llu of %llu)\n", (unsigned)AGX_RPLF_MAX,
                    (unsigned long long)s->os.pool_used, (unsigned long long)s->os.pool_high, (unsigned long long)s->os.pool_bytes);
                return 1;
            }
        }
        if (rnd_read_piece(s, piece[i], tmp, &psz)) {
            agx_free_coherent(&s->os.os, tmp, AGX_RPLF_MAX);
            return 1;
        }
        st = agx_rpl_append(s->rplf_buf, AGX_RPLF_MAX, &l, tmp, (size_t)psz);
        if (st != AGX_OK) {
            LOG(s, "agxfw render 11: merging %s into %s REFUSED (status %d: overlapping segment, a user block in the piece, or the set exceeds %u bytes)\n", piece[i], piece[0], (int)st,
                (unsigned)AGX_RPLF_MAX);
            agx_free_coherent(&s->os.os, tmp, AGX_RPLF_MAX);
            return 1;
        }
        len = l;
    }
    if (tmp)
        agx_free_coherent(&s->os.os, tmp, AGX_RPLF_MAX);
    s->rplf_len = len;
    s->rplf_id = (uint32_t)id;
    {
        struct agx_rpl r;

        (void)agx_rpl_open(&r, s->rplf_buf, (size_t)len);
        LOG(s, "agxfw render 11: %s loaded: %llu bytes, %u segments, %u relocation sites; render 9 / 10 now use it\n", set ? set->name : piece[0], (unsigned long long)len, (unsigned)r.nseg,
            (unsigned)r.nrel);
    }
    if (set && set->exp)
        (void)rnd_read_exp(s, set);
    return 0;
}

/* `agxfw render 12` and after every replay stage C: the loaded set's expected render target against the replayed one (clear verdict style) */
/* the stage offset of a captured GPU range in the staged replay (segment by captured VA, rpl.src); -1 when no segment holds all of it */
static int64_t rnd_stage_off(const struct agx_fwboot *s, uint64_t gpu, uint32_t len)
{
    return agx_gpu_render_stage_off(&s->g, gpu, len);
}

/* gate 12 verdict (AGXEXP02): one line per target, then one summary line */
static int rnd_tri_verdict2(struct agx_fwboot *s)
{
    unsigned bad = 0;

    for (unsigned i = 0; i < s->rplf_x2.n; i++) {
        const struct agx_exp2_tgt *t = &s->rplf_x2.t[i];
        int64_t o = rnd_stage_off(s, t->gpu, t->len);
        struct agx_exp2_res r;

        if (o < 0) {
            LOG(s, "agxfw render tri: %s target %u %s: FAIL: captured VA 0x%llx (+0x%x) is in no replay segment\n", s->rplf_xname, i, t->name, (unsigned long long)t->gpu,
                (unsigned)t->len);
            bad++;
            continue;
        }
        if (s->rplf_x2.crc) { /* AGXEXP03: checksums per chunk */
            struct agx_exp3_res c;

            agx_exp3_check(t, (const uint8_t *)s->g.rnd.rpl.stage + o, t->len, &c);
            LOG(s, "agxfw render tri: %s target %u %s %ux%u fmt %u: checksums of %u chunk(s) of %u bytes: %u = expected, %u still pre-pass, %u other; tag bytes %u: %u = expected, %u still pre-pass, "
                   "%u other; %u dead word(s) not compared; %s\n",
                s->rplf_xname, i, t->name, (unsigned)t->w, (unsigned)t->h, (unsigned)t->fmt, (unsigned)c.chunks, 1u << t->chunk_log2, (unsigned)c.eq, (unsigned)c.pre, (unsigned)c.other,
                (unsigned)c.tag_bytes, (unsigned)c.tag_eq, (unsigned)c.tag_pre, (unsigned)c.tag_other, (unsigned)c.dead_words, c.pass ? "PASS" : "FAIL");
            for (unsigned k = 0; k < c.nrng && k < AGX_EXP3_RNG; k++)
                LOG(s, "agxfw render tri: %s target %u %s: differing chunk(s) +0x%x..+0x%x\n", s->rplf_xname, i, t->name, (unsigned)c.rng[k][0], (unsigned)(c.rng[k][0] + c.rng[k][1]));
            if (c.nrng)
                LOG(s, "agxfw render tri: %s target %u %s: %u differing range(s), first at +0x%x, replayed words there %08x %08x %08x %08x\n", s->rplf_xname, i, t->name, c.nrng,
                    (unsigned)c.rng[0][0], (unsigned)c.first_got[0], (unsigned)c.first_got[1], (unsigned)c.first_got[2],
                    (unsigned)c.first_got[3]);
            if (c.nrng && c.tile_x >= 0)
                LOG(s, "agxfw render tri: %s target %u %s: first differing chunk starts at tile (%d,%d) = pixel (%d,%d)\n", s->rplf_xname, i, t->name, c.tile_x, c.tile_y, 16 * c.tile_x, 16 * c.tile_y);
            bad += !c.pass;
            continue;
        }
        agx_exp2_check(t, (const uint8_t *)s->g.rnd.rpl.stage + o, t->len, &r);
        LOG(s, "agxfw render tri: %s target %u %s %ux%u fmt %u: data words %u: %u = expected, %u still pre-pass, %u other; tag bytes %u: %u = expected, %u still pre-pass, %u other; %s\n",
            s->rplf_xname, i, t->name, (unsigned)t->w, (unsigned)t->h, (unsigned)t->fmt, (unsigned)r.data_words, (unsigned)r.data_eq, (unsigned)r.data_pre, (unsigned)r.data_other,
            (unsigned)r.tag_bytes, (unsigned)r.tag_eq, (unsigned)r.tag_pre, (unsigned)r.tag_other, r.pass ? "PASS" : "FAIL");
        if (r.data_dead)
            LOG(s, "agxfw render tri: %s target %u %s: %u of the %u data words not = expected lie past their tile's records (dead per the expected tags: not compared)\n",
                s->rplf_xname, i, t->name, (unsigned)r.data_dead, (unsigned)r.data_words);
        if (r.nrng)
            LOG(s, "agxfw render tri: %s target %u %s: %u differing range(s), first +0x%x..+0x%x got %08x %08x %08x %08x, expected %08x %08x %08x %08x\n", s->rplf_xname, i, t->name,
                r.nrng, (unsigned)r.rng0[0], (unsigned)(r.rng0[0] + r.rng0[1]), (unsigned)r.first_got[0], (unsigned)r.first_got[1], (unsigned)r.first_got[2], (unsigned)r.first_got[3],
                (unsigned)r.first_exp[0], (unsigned)r.first_exp[1], (unsigned)r.first_exp[2], (unsigned)r.first_exp[3]);
        bad += !r.pass;
    }
    if (s->rplf_x2.flags & AGX_EXP2_H_PIXELS) { /* pixels only: the byte lines above are information, the verdict is the image of the target it belongs to */
        const uint8_t *rt[AGX_EXP2_MAXT] = {0};
        int pv;

        for (unsigned i = 0; i < s->rplf_x2.n; i++) {
            int64_t o = rnd_stage_off(s, s->rplf_x2.t[i].gpu, s->rplf_x2.t[i].len);

            rt[i] = o >= 0 ? (const uint8_t *)s->g.rnd.rpl.stage + o : NULL;
        }
        pv = agx_fbc_pixel_verdict_set(s, s->rplf_xname, &s->rplf_x2, rt);
        if (pv >= 0) {
            LOG(s, "agxfw render tri: %s: %s: pixels-only set, the pixel verdict decides (byte compare: %u of %u target(s) differ, not required)\n", s->rplf_xname, pv ? "PASS" : "FAIL", bad,
                s->rplf_x2.n);
            return pv ? 0 : 1;
        } /* refused: no target a picture can belong to; the byte verdict below stands */
    }
    if (bad)
        LOG(s, "agxfw render tri: %s: FAIL: %u of %u target(s) differ from the macOS post-pass dump\n", s->rplf_xname, bad, s->rplf_x2.n);
    else
        LOG(s, "agxfw render tri: %s: PASS: all %u target(s) equal the macOS post-pass dump\n", s->rplf_xname, s->rplf_x2.n);
    return bad ? 1 : 0;
}

static int rnd_tri_verdict_body(struct agx_fwboot *s);

/* a parallel work stream-fixes defect 1 (monitor silent at `render 12` in batches, not reproduced on the host): AGX_DIAG breadcrumbs on the live console around the verdict (agx_os_el2 mirrors every
 * line to the console as it is logged, before the 64 KiB log buffer; that buffer is cumulative per boot and drops lines when full, the console mirror does not). The last
 * "verdict begin" without its "verdict end" in a silent run says the monitor stopped INSIDE the verdict; neither says it stopped before. The lines start with "agxfw render diag:",
 * which no verdict parser reads; the log fill is printed because a full buffer is the one per-boot state that grows with every set. */
static int rnd_tri_verdict(struct agx_fwboot *s)
{
    int rc;

#if AGX_DIAG
    LOG(s, "agxfw render diag: verdict begin: set %s, staged id %u, loaded id %u, log %llu of %llu bytes (%u lines dropped), pool used %llu high %llu of %llu\n", s->rplf_xname ? s->rplf_xname : "-",
        (unsigned)s->rplf_staged, (unsigned)(s->rplf_len ? s->rplf_id : 0u), (unsigned long long)s->os.log_len, (unsigned long long)s->os.log_cap, (unsigned)s->os.log_dropped,
        (unsigned long long)s->os.pool_used, (unsigned long long)s->os.pool_high, (unsigned long long)s->os.pool_bytes);
#endif
    rc = rnd_tri_verdict_body(s);
#if AGX_DIAG
    LOG(s, "agxfw render diag: verdict end: rc %d\n", rc);
#endif
    return rc;
}

static int rnd_tri_verdict_body(struct agx_fwboot *s)
{
    struct agx_exp_res r;
    const uint8_t *rt;

    if (!s->rplf_x_ok) {
        LOG(s, "agxfw render tri: no expected render target loaded (`agxfw render 11 6`: set tri)\n");
        return 1;
    }
    if (!s->g.rnd.rpl.on || (s->g.rnd.rpl.rt_bytes == 0 && !s->rplf_x2_on)) { /* AGXEXP02 finds every target by captured VA: a set whose only target is a sub-range
                                                                           * of a data segment (r_fmt_r8: +0x5000 in the vertex pool) has no target segment */
        LOG(s, "agxfw render tri: no replay is staged (`agxfw render 9 1` first)\n");
        return 1;
    }
    if (rnd_stage_is_stale(s)) {
        LOG(s, "agxfw render tri: no verdict: the staged replay is container id %u, the loaded expectation belongs to id %u (`agxfw render 9 1` did not stage it)\n",
            (unsigned)s->rplf_staged, (unsigned)(s->rplf_len ? s->rplf_id : 0u));
        return 1;
    }
    if (s->rplf_x2_on)
        return rnd_tri_verdict2(s);
    rt = (const uint8_t *)s->g.rnd.rpl.stage + s->g.rnd.rpl.rt_off;
    agx_exp_check(&s->rplf_x, rt, s->g.rnd.rpl.rt_bytes, (uint32_t)rnd_knob(s, AGX_RK_RT_SENTINEL), &r);
    LOG(s, "agxfw render tri: %s %ux%u: storage of %u words: %u = expected, %u still sentinel, %u other; tags of %u: %u = expected, %u still 7f, %u other; 03 groups %u of %u expected; tail %u of %u words differ\n",
        s->rplf_xname, (unsigned)s->rplf_x.w, (unsigned)s->rplf_x.h, (unsigned)r.sto_words, (unsigned)r.sto_eq, (unsigned)r.sto_pre, (unsigned)r.sto_other, (unsigned)r.tag_bytes,
        (unsigned)r.tag_eq, (unsigned)r.tag_pre, (unsigned)r.tag_other, (unsigned)r.tag3_got, (unsigned)r.tag3_exp, (unsigned)r.tail_bad, (unsigned)r.tail_words);
    for (unsigned k = 0; k < r.nrng && k < AGX_EXP_RNG; k++)
        LOG(s, "agxfw render tri: differs +0x%x..+0x%x%s\n", (unsigned)r.rng[k][0], (unsigned)(r.rng[k][0] + r.rng[k][1]), k == 0 ? "" : "");
    if (r.nrng)
        LOG(s, "agxfw render tri: %u differing range(s); first got %08x %08x %08x %08x, expected %08x %08x %08x %08x\n", r.nrng, (unsigned)r.first_got[0], (unsigned)r.first_got[1],
            (unsigned)r.first_got[2], (unsigned)r.first_got[3], (unsigned)r.first_exp[0], (unsigned)r.first_exp[1], (unsigned)r.first_exp[2], (unsigned)r.first_exp[3]);
    LOG(s, "agxfw render tri: %s\n", r.pass ? "PASS: the render target equals the macOS post-pass dump" : "FAIL: the render target differs from the macOS post-pass dump");
    return r.pass ? 0 : 1;
}

static int rnd_replay(struct agx_fwboot *s, uint64_t mode)
{
    size_t n;
    const void *img = rnd_image(s, &n);
    struct agx_rpl rp;
    agx_status st;

    if (img == NULL || agx_rpl_open(&rp, img, n) != AGX_OK) {
        LOG(s, "agxfw render 9: no valid replay data (load one with `agxfw render 11 <id>` or build with AGX_REPLAY_C=<gen_replay.py --c-out file>)\n");
        return 1;
    }
    LOG(s, "agxfw render 9: replay container: %u segments, %u relocation sites, user block %u bytes, %u bytes in all\n", (unsigned)rp.nseg, (unsigned)rp.nrel, (unsigned)rp.rec_len,
        (unsigned)n);
    if (mode == 0)
        return 0;
    if (!s->g.rnd.allocated) {
        LOG(s, "agxfw render 9: refused: run `agxfw render 3` first\n");
        return 1;
    }
    st = agx_gpu_render_stage(&s->g, img, n, (unsigned)mode);
    if (st == AGX_OK)
        s->rplf_staged = img == s->rplf_buf ? s->rplf_id : 0u;
    LOG(s, "agxfw render 9: replay mode %u: status %d%s\n", (unsigned)mode, (int)st,
        st == AGX_OK ? " (staged, mapped, knobs set; run stage C)" : s->g.rnd.rpl.on ? " (NOT staged: the earlier replay stays; run and verdict are refused)" : " (NOT staged)");
    if (st == AGX_OK && s->rplf_x_ok && s->rplf_x2_on && s->rplf_len && img == s->rplf_buf) { /* gate 12: every compared target starts from its macOS pre-pass image */
        struct agx_rnd_pre pre[AGX_RPL_MAXPRE];
        unsigned np = 0;

        for (unsigned i = 0; i < s->rplf_x2.n && np < AGX_RPL_MAXPRE; i++) {
            const struct agx_exp2_tgt *t = &s->rplf_x2.t[i];
            int64_t o = rnd_stage_off(s, t->gpu, t->len);

            if (o < 0) {
                LOG(s, "agxfw render 9: target %u %s (captured VA 0x%llx) is in no replay segment: not prefilled\n", i, t->name, (unsigned long long)t->gpu);
                continue;
            }
            pre[np].off = (uint32_t)o;
            pre[np].len = t->len;
            pre[np].nrun = t->nrun;
            pre[np].img = t->pre; /* AGXEXP02 flag 1: the full pre-pass image (it lives in rplf_exp as long as the set is loaded) */
            for (unsigned k = 0; k < AGX_EXP2_RUNS; k++)
                for (unsigned j = 0; j < 3; j++)
                    pre[np].run[k][j] = k < t->nrun ? t->run[k][j] : 0;
            np++;
        }
        st = agx_gpu_render_pre_set(&s->g, pre, np);
        LOG(s, "agxfw render 9: %u of %u target(s) set to the macOS pre-pass image (status %d)\n", np, s->rplf_x2.n, (int)st);
    }
    return st == AGX_OK ? 0 : 1;
}

/* `agxfw render 10 <mode>` (render-recipe-report.md): the built clear. The linked replay container (AGX_REPLAY_C, a fast clear such as r2_clrsz_64x64) gives the
 * layout and the two device blobs (USC shader heap, driver table); user block, VDM stream, state records, descriptors and the six ESL programs are zeroed in a copy
 * and written from formulas (agx_clr_build, host-tested byte-exact against 12 captured clears), then the copy replays through the same path as `render 9`. */
static uint64_t rnd_kv(const struct agx_fwboot *s, unsigned id) { return s->g.rnd.cfg.set[id] ? s->g.rnd.cfg.v[id] : agx_rnd_knob_default(id); }

static int rnd_built_clear(struct agx_fwboot *s, uint64_t mode)
{
    size_t n;
    const void *img = rnd_image(s, &n);
    struct agx_rpl rp;
    struct agx_clr_blob bl;
    struct agx_clr_params p = {0};
    struct agx_clr_info in;
    uint8_t *cp;
    uint64_t cp_pa, sz;
    agx_status st;

    if (img == NULL || agx_rpl_open(&rp, img, n) != AGX_OK) {
        LOG(s, "agxfw render 10: no valid replay data (load r2_clrsz_64x64 with `agxfw render 11 1` or build with AGX_REPLAY_C=<a fast-clear container>)\n");
        return 1;
    }
    if (agx_clr_blob_get(img, n, &bl) != AGX_OK) {
        LOG(s, "agxfw render 10: the linked container is not an RGBA8 fast clear (no launch / end-of-tile programs where expected)\n");
        return 1;
    }
    sz = rnd_kv(s, AGX_RK_CLR_SIZE);
    p.w = sz ? (uint32_t)(sz & 0xffff) : (uint32_t)(((const uint8_t *)agx_rpl_rec(&rp))[0x498] | ((const uint8_t *)agx_rpl_rec(&rp))[0x499] << 8);
    p.h = sz ? (uint32_t)((sz >> 16) & 0xffff) : (uint32_t)(((const uint8_t *)agx_rpl_rec(&rp))[0x49c] | ((const uint8_t *)agx_rpl_rec(&rp))[0x49d] << 8);
    p.rgba8 = (uint32_t)rnd_kv(s, AGX_RK_CLR_RGBA);
    p.passid = (uint32_t)rnd_kv(s, AGX_RK_CLR_PASSID);
    if (!p.passid) {
        const uint8_t *r = agx_rpl_rec(&rp);

        p.passid = r[0x810] | (uint32_t)r[0x811] << 8 | (uint32_t)r[0x812] << 16 | (uint32_t)r[0x813] << 24;
    }
    p.flag247 = (uint32_t)rnd_kv(s, AGX_RK_CLR_F247);
    p.eot = (uint32_t)rnd_kv(s, AGX_RK_CLR_EOT);
    p.stream = (uint32_t)rnd_kv(s, AGX_RK_CLR_STREAM);
    p.uncomp = (uint32_t)(rnd_kv(s, AGX_RK_FBC_UNCOMP) & 1); /* FBC_UNCOMP bit 0: attachment descriptors in the uncompressed form (agx_fbc_rt.h) */
    LOG(s, "agxfw render 10: built clear %ux%u colour 0x%08x passid 0x%08x f247 %u eot %u stream %u; blob: heap 0x%llx (k1 +0x%x k2 +0x%x eot +0x%x j +0x%x/+0x%x) table 0x%llx (+0x%x +0x%x +0x%x +0x%x)\n",
        (unsigned)p.w, (unsigned)p.h, (unsigned)p.rgba8, (unsigned)p.passid, (unsigned)p.flag247, (unsigned)p.eot, (unsigned)p.stream, (unsigned long long)bl.heap, (unsigned)bl.k1,
        (unsigned)bl.k2, (unsigned)bl.eot, (unsigned)bl.j1, (unsigned)bl.j2, (unsigned long long)bl.drv, (unsigned)bl.t1, (unsigned)bl.t2, (unsigned)bl.tbg, (unsigned)bl.teot);
    if (mode == 0 && !s->g.rnd.allocated) {
        /* build only (a check of the formulas on the target, no GPU state) */
    } else if (!s->g.rnd.allocated) {
        LOG(s, "agxfw render 10: refused: run `agxfw render 3` first\n");
        return 1;
    }
    cp = agx_alloc_coherent(&s->os.os, n, 0x4000, &cp_pa);
    if (!cp) {
        LOG(s, "agxfw render 10: no memory for the 0x%llx-byte copy\n", (unsigned long long)n);
        return 1;
    }
    for (size_t i = 0; i < n; i++)
        cp[i] = ((const uint8_t *)img)[i];
    st = agx_clr_build(cp, n, &p, &bl, &in);
    LOG(s, "agxfw render 10: build %d: storage 0x%llx tag plane 0x%llx pool 0x%llx, launches %u + %u groups, blocks %ux%u, expect %u tag bytes 0x03 and %u colour words\n", (int)st,
        (unsigned long long)in.rt, (unsigned long long)in.tag, (unsigned long long)in.d0, (unsigned)in.tiles32, (unsigned)(2 * in.tiles32), (unsigned)in.bw, (unsigned)in.bh,
        (unsigned)in.tag_bytes, (unsigned)(in.bw * in.bh * 8));
    if (st == AGX_OK && mode != 0) {
        st = agx_rnd_replay(&s->g.dev, &s->g.mm, &s->g.rnd, cp, n, (unsigned)mode);
        if (st == AGX_OK)
            s->rplf_staged = img == s->rplf_buf ? s->rplf_id : 0u;
        LOG(s, "agxfw render 10: replay mode %u of the built pass: status %d%s\n", (unsigned)mode, (int)st, st == AGX_OK ? " (staged, mapped, knobs set; run stage C)" : "");
    }
    agx_free_coherent(&s->os.os, cp, n);
    return st == AGX_OK ? 0 : 1;
}

/* `agxfw render 20` (S5 of the second driver-night list): the ABI blob of the loaded bridge container (agx_rplf_abi: header flag bit 0, abi_off / abi_len) through the function the
 * kernel driver's submit DDI calls, agx_gpu_submit_render: validated on a copy, knobs from the inline user block, staged-range checks, DVFS guard, the shared job tail, the partial-
 * render latch. The container must be loaded (`render 11 <id>`) and staged (`render 9 1`); `render 12` judges the target afterwards, as for a plain replay. The user half of the
 * context is VA 0 .. 2^41 (the replay windows: the table at 0, the USC heap at 2^40) and the shader window is the one the UMD fixes, 2^40. */
static int rnd_submit(struct agx_fwboot *s, uint32_t ms)
{
    const agx_submit_limits lim = {0, 1ull << 41, AGX_UMD_USC_EXEC_BASE, AGX_SUBMIT_MAX_PASSES, AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES), 0};
    struct agx_gpu_submit_res res;
    struct rec_part rp;
    struct agx_gpu_prec_hooks ph;
    uint32_t off = 0, alen = 0, mr0;
    agx_status st;

    if (s->rplf_len == 0 || s->rplf_buf == NULL) {
        LOG(s, "agxfw render 20: refused: no container is loaded (`agxfw render 11 <id>`, ids %u..: the bridge sets)\n", (unsigned)AGX_RPLF_ID3);
        return 1;
    }
    if (agx_rplf_abi(s->rplf_buf, (size_t)s->rplf_len, &off, &alen) != 0) {
        LOG(s, "agxfw render 20: refused: the loaded container (id %u) is not a submission set (header flag bit 0 clear, or the ABI blob is not inside the file)\n", (unsigned)s->rplf_id);
        return 1;
    }
    if (rnd_stage_is_stale(s) || !s->g.rnd.rpl.on) {
        LOG(s, "agxfw render 20: refused: the loaded container (id %u) is not staged (`agxfw render 9 1`, and check its status)\n", (unsigned)s->rplf_id);
        return 1;
    }
    if (!s->g.rnd.allocated || !s->g.rnd.queues) {
        LOG(s, "agxfw render 20: refused: run `agxfw render 3` first (allocate + register the queues)\n");
        return 1;
    }
    /* F6 of review 2: the submit path writes the knobs of the record (g->rnd.cfg) and the validated user block (g->rnd.rpl.rec) of the pass it ran. The monitor's replay state is what
     * `render 9` staged (and what the operator set by hand): save both and put them back, so that a later `render 6` / `render 20` starts from what it found */
    static struct agx_rnd_cfg keep_cfg;
    static uint8_t keep_rec[sizeof s->g.rnd.rpl.rec];

    keep_cfg = s->g.rnd.cfg;
    memcpy(keep_rec, s->g.rnd.rpl.rec, sizeof keep_rec);
    s->g.rnd.job_n = s->rnd_n; /* the stamps of this path continue the monitor's job numbers */
    mr0 = s->g.fwr.memreqs;
    rec_part_hooks(s, "agxfw render 20", NULL, &rp, &ph); /* a recovery after a partial render prints as the monitor's own automatic recovery (quiet unless `render 22 2`) */
    s->g.prec_obs = &ph;
    st = agx_gpu_submit_render(&s->g, (const uint8_t *)s->rplf_buf + off, alen, &lim, ms, &res);
    s->g.prec_obs = NULL;
    s->g.rnd.cfg = keep_cfg;
    memcpy(s->g.rnd.rpl.rec, keep_rec, sizeof keep_rec);
    s->rnd_n = s->g.rnd.job_n;
    s->rnd_seen = s->g.fwr.memreqs; /* the type-6 events of this path were answered in it */
    s->rnd_which = 2;
    LOG(s, "agxfw render 20: submission of container id %u (%u bytes of blob): status %d, %u of %u pass(es) done%s; %u ms, %u new type-4; blob verdict %d (%s); partial indicators S2+0x54 %x S1+0x70 %x%s\n",
        (unsigned)s->rplf_id, (unsigned)alen, (int)st, res.passes_done, res.passes, res.why == AGX_SUBMIT_WHY_NONE ? "" : " (stopped)", (unsigned)res.job.steps, (unsigned)res.job.new_faults,
        (int)res.vstatus, agx_submit_status_str(res.vstatus), (unsigned)res.s2_54, (unsigned)res.s1_70, res.latched_now ? ", LATCHED: later submissions are refused" : "");
    if (s->g.fwr.memreqs != mr0) /* growth requests (type-6 events) the core's service answered during the submission: otherwise invisible on the console */
        LOG(s, "agxfw render 20: heap growth requests during the submission: %u (answered by the core's service, one block each; PM blocks listed at the end of the job: %u)\n", (unsigned)(s->g.fwr.memreqs - mr0),
            (unsigned)s->g.rnd.exposed);
    if (res.grow_refused && res.grow_rerun) /* the core re-ran the pass with growth OFF after the recovery (merge of a feature branch: their fallback re-run, the task notes) */
        LOG(s, "agxfw render 20: rerun after refused growth: a heap growth request found no block left (the target contents of that run were invalid), the pass ran once more with growth OFF%s: status %d, reason %d%s\n",
            res.grow_fallback_now ? " (this instance runs the next submissions with growth OFF too)" : "", (int)st, (int)res.why, res.latched_now ? "; LATCHED" : "");
    else if (res.grow_refused)
        LOG(s, "agxfw render 20: growth refused: the target contents are invalid (a heap growth request found no block left; error status %d, reason %d%s%s)\n", (int)st, (int)res.why,
            res.grow_fallback_now ? "; this instance runs the next submissions with growth OFF" : "", res.latched_now ? "; LATCHED, no level-1 recovery covered it" : "");
    if (res.recoveries != 0) /* P1: S1+0x70 non-zero after a job: the core ran the level-1 recovery before accepting anything else */
        LOG(s, "agxfw render 20: partial renders: %u, recovered (%u level-1 recovery(ies) in this submission, %u in this boot); the next job is accepted\n", (unsigned)res.partial_renders,
            res.recoveries, (unsigned)s->g.partial_rec_n);
    return ksm_end(s, st == AGX_OK);
}

/* ---- task F item 2: several contexts and jobs at once (`agxfw render 20 <test>`, PLAN.md, QUESTIONS.md) ----
 * Everything below is a CANDIDATE: none of it ever ran on hardware. Built only with AGX_MULTI=1; with 0 the command prints "built only with AGX_MULTI=1; nothing touched".
 * The monitor holds ONE render job in `s->g.rnd` (+ the `rplf_*` group of the staged set). Test a keeps a second and third instance in `mu_slots[]` and swaps the whole group into
 * `s->g.rnd` / `s->rplf_*` whenever an existing single-job function (`rnd_replay`, `rnd_load`, `rnd_tri_verdict`, `rnd_event6`) is to run on it: no single-job code is duplicated. */
/* the EL2 image has no libc formatter: the monitor's own (io->vfmt) */
static __attribute__((unused)) int mu_f(struct agx_fwboot *s, char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = s->os.io->vfmt(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

static void mu_say(struct agx_fwboot *s, unsigned test, enum agx_mu_state st, const char *reason)
{
    char line[320];

    agx_mu_set_fmt(s->os.io->vfmt);
    (void)agx_mu_verdict_line(line, sizeof line, test, st, reason);
    LOG(s, "%s\n", line);
}

/* The leak check collector, shared by `agxfw stop` (task E) and the destroy rounds of `agxfw render 20 3` (task F): DRAM and a remembered TTBAT address only; the result is a
 * struct agx_stop_leak (agx_restart.h), printed by agx_leak_line. nuctx = the user contexts 1..nuctx whose GPTBAT records are checked. */
static void leak_collect(struct agx_fwboot *s, struct agx_stop_leak *l, uint64_t ttbat_pa, unsigned nuctx)
{
    const uint64_t *p;
    const uint64_t lo = s->os.pool_pa, hi = s->os.pool_pa + s->os.pool_bytes;

    l->pool_high = s->os.pool_high;
    l->pool_used_before_reset = s->os.pool_used;
    l->leaked_frees = s->os.leaked_frees;
    l->mm_extents = s->g.mm.n;
    l->shl2_ours = 0;
    if ((p = s->in.shl2_pa ? agx_os_el2_map_phys(&s->os.os, s->in.shl2_pa, AGX_UAT_PAGE) : NULL) != NULL)
        for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++) {
            const uint64_t pa = p[i] & 0x1fffffff000ULL;

            if ((p[i] & 3) == 3 && pa >= lo && pa < hi)
                l->shl2_ours++;
        }
    l->ttbat_user_valid = l->ttbat_user_nonzero = 0;
    if (ttbat_pa != 0 && (p = agx_os_el2_map_phys(&s->os.os, ttbat_pa, 16 * (nuctx + 1))) != NULL)
        for (unsigned id = 1; id <= nuctx; id++) {
            l->ttbat_user_valid += ((p[2 * id] | p[2 * id + 1]) & 1) != 0;
            l->ttbat_user_nonzero += (p[2 * id] | p[2 * id + 1]) != 0;
        }
}

#if !AGX_MULTI
static int rnd_bridge_ctx(struct agx_fwboot *s, uint64_t arg, uint32_t ms)
{
    (void)arg;
    (void)ms;
    LOG(s, "agxfw render 23: the bridge container in a user context is built only with AGX_MULTI=1; nothing touched\n");
    return 1;
}

static int rnd_judge_ctx(struct agx_fwboot *s, uint64_t arg)
{
    (void)arg;
    LOG(s, "agxfw render 12: the verdict on a user-context instance is built only with AGX_MULTI=1; nothing touched\n");
    return 1;
}

static int rnd_multi(struct agx_fwboot *s, uint64_t arg, uint32_t ms)
{
    struct agx_mu_arg a;

    (void)ms;
    agx_mu_arg_decode(arg, &a);
    mu_say(s, a.test >= AGX_MU_A && a.test <= AGX_MU_E ? a.test : 0, AGX_MU_REFUSED, "built only with AGX_MULTI=1; nothing touched");
    return 1;
}
#else
struct agx_mu_slot agx_mu_slots[2]; /* declared in agx_fwboot.h; global so that the host tests' fake firmware can reach the instances */
#define mu_slots agx_mu_slots

static void mu_xchg(void *a, void *b, size_t n)
{
    uint8_t t[64], *x = a, *y = b;

    while (n) {
        const size_t c = n < sizeof t ? n : sizeof t;

        memcpy(t, x, c);
        memcpy(x, y, c);
        memcpy(y, t, c);
        x += c;
        y += c;
        n -= c;
    }
}

/* swap the slot's job state with the monitor's single one (call twice = back): the render instance by the core (agx_gpu_rctx_enter / _leave, U1), the container / expectation group
 * (rplf_*, monitor-only) here */
static void mu_swap(struct agx_fwboot *s, struct agx_mu_slot *m)
{
#define MU_X(f) mu_xchg(&s->f, &m->f, sizeof s->f)
    agx_gpu_rctx_enter(&s->g, &m->rc); /* the render job state lives in struct agx_gpu (s->g.rnd) since S3 */
    MU_X(rplf_buf);
    MU_X(rplf_exp);
    MU_X(rplf_len);
    MU_X(rplf_id);
    MU_X(rplf_staged);
    MU_X(rplf_exp_cap);
    MU_X(rplf_x);
    MU_X(rplf_x2);
    MU_X(rplf_xname);
    MU_X(rplf_x_ok);
    MU_X(rplf_x2_on);
#undef MU_X
}

static _Bool mu_preconditions(struct agx_fwboot *s, unsigned test, _Bool need_render)
{
    if (!s->g.dm_done || !s->g.ksm.gpu_r6 || !s->g.ksm.gen_layout) {
        mu_say(s, test, AGX_MU_REFUSED, "needs a boot with the generated layout and the range-6 buffers (agxfw boot 1614: bits 64 and 2) and a completed `agxfw dmring 2`; nothing touched");
        return 0;
    }
    if (need_render && !s->g.ksm.b[AGX_KSM_B_STAMP].va) {
        mu_say(s, test, AGX_MU_REFUSED, "no stamp buffer; nothing touched");
        return 0;
    }
    return 1;
}

/* the buffer lines of one instance: every buffer with its VA in context 0 and in the user context, and its size (CTX0-MAP.md, how to read a fault VA) */
static void mu_bufs_log(struct agx_fwboot *s, const struct agx_rnd *r, unsigned k, unsigned ctx)
{
    static const char *const nm[AGX_RB_COUNT] = {"KQ_TA", "KQ_3D", "CH_TA", "CH_3D", "TA", "3D", "PMS", "PML", "PMB", "RTM", "STREAM", "CSW", "ARR", "RT", "USER", "OPB"}; /* (rnd_bufname is AGX_DIAG only) */
    struct agx_mu_bufrow rows[AGX_RB_COUNT + 4];
    char line[700];
    unsigned n = 0;
    const struct { const char *name; unsigned buf; uint64_t va; } al[4] = {{"PMB+alias", AGX_RB_PMB, r->pmb_alias}, {"RTM+alias", AGX_RB_RTM, r->rtm_alias},
                                                                           {"PML+alias", AGX_RB_PML, r->pml_alias}, {"OPB+alias", AGX_RB_OPB, r->opb_alias}};

    for (unsigned i = 0; i < AGX_RB_COUNT; i++, n++) {
        rows[n].name = nm[i];
        rows[n].c0_va = r->c0_mask >> i & 1 ? r->b[i].gpu : 0;
        rows[n].u_va = r->c0_only >> i & 1 ? 0 : r->b[i].gpu;
        rows[n].bytes = (uint32_t)r->b[i].bytes;
    }
    for (unsigned a = 0; a < 4; a++)
        if (al[a].va) {
            rows[n].name = al[a].name;
            rows[n].c0_va = r->c0_mask >> al[a].buf & 1 ? al[a].va : 0;
            rows[n].u_va = r->c0_only >> al[a].buf & 1 ? 0 : al[a].va;
            rows[n++].bytes = (uint32_t)r->b[al[a].buf].bytes;
        }
    agx_mu_set_fmt(s->os.io->vfmt);
    (void)agx_mu_bufs_line(line, sizeof line, k, ctx, 1, rows, n < 8 ? n : 8);
    LOG(s, "%s\n", line);
    if (n > 8) {
        (void)agx_mu_bufs_line(line, sizeof line, k, ctx, 2, rows + 8, n - 8);
        LOG(s, "%s\n", line);
    }
}

/* the host's lines of agx_gpu_rctx_create: exactly what agx_fwboot_ctxcfg(ctx | 1 << 12) and the old inline chain printed, as the core's hook events */
struct mu_hk {
    struct agx_fwboot *s;
    unsigned k;
};

static void mu_ctx_ev(void *ctx, unsigned id, enum agx_gpu_rctx_ctx_ev ev, agx_status st, const uint64_t rec[2])
{
    struct agx_fwboot *s = ((struct mu_hk *)ctx)->s;

    switch (ev) {
    case AGX_RCTX_CTX_REFUSED:
        LOG(s, "agxfw ctx: refused: id %u (1..3) or no generated layout (`agxfw boot 78`)\n", id);
        break;
    case AGX_RCTX_CTX_CREATED:
        LOG(s, "agxfw ctx %u: own tables, mirror %u, OUT %s: status %d\n", id, 1u, "mapped to a private buffer", (int)st);
        break;
    case AGX_RCTX_CTX_INSTALLED:
        LOG(s, "agxfw ctx %u: TTBAT record 0x%016llx 0x%016llx, install (invalidate %u, flags 0x%x): status %d\n", id, (unsigned long long)rec[0], (unsigned long long)rec[1], 0u, 0u, (int)st);
        break;
    case AGX_RCTX_CTX_EXISTS:
        LOG(s, "agxfw ctx %u: exists in this boot (own tables kept)\n", id);
        break;
    case AGX_RCTX_CTX_READY:
        LOG(s, "agxfw ctx: context %u selected for `agxfw kern`\n", id);
        break;
    case AGX_RCTX_CTX_REUSED:
        LOG(s, "agxfw ctx %u: parked context written again: TTBAT record 0x%016llx 0x%016llx, replace + CPU TLBI by ASID: status %d\n", id, (unsigned long long)rec[0], (unsigned long long)rec[1], (int)st);
        break;
    }
}

/* merge of a feature branch (2ad55dba): the growth default of a multi-test instance (the monitor's own command): a group knob the operator set on the monitor's cfg (s->g.rnd) is the
 * instance's too; without one the policy chooses for the instance (heap from what the pool still holds, shared with the instances after it, within its window) and prints its line. agx_gpu_rctx_create
 * calls it between the instance's knobs and its allocation (where the old mu_slot_setup did it). Not for `render 23` (the driver policy). */
static void mu_knobs_ev(void *ctx, struct agx_rnd *r)
{
    struct mu_hk *h = ctx;
    struct agx_fwboot *s = h->s;
    static const unsigned grp[] = {AGX_RK_PM_BLOCKS, AGX_RK_PM_EXPOSE, AGX_RK_TA_PMFLAG, AGX_RK_GROW};
    char who[32];

    for (unsigned i = 0; i < sizeof grp / sizeof grp[0]; i++)
        if (s->g.rnd.cfg.set[grp[i]] && !s->g.rnd.autos[grp[i]])
            (void)agx_rnd_cfg_set(&r->cfg, grp[i], s->g.rnd.cfg.v[grp[i]]);
    mu_f(s, who, sizeof who, "multi slot %u", h->k);
    rnd_grow_prepare(s, r, 2u - h->k, AGX_RND_S6_STRIDE, who, 1);
}

static void mu_alloc_ev(void *ctx, const struct agx_gpu_rctx *rc, agx_status st)
{
    struct mu_hk *h = ctx;

    LOG(h->s, "agxfw multi: slot %u (ctx %u): buffers in the context's own tables, queues TA %u 3D %u, HW-buffer ID %u: status %d\n", h->k, rc->ctx, 3u + 2u * h->k, 4u + 2u * h->k, (unsigned)rc->hwbuf, (int)st);
    if (st == AGX_OK)
        mu_bufs_log(h->s, &h->s->g.rnd, h->k, rc->ctx); /* the instance is swapped into g.rnd while the hook runs */
}

/* the chain of a slot up to its channels: context, knobs, buffers in the context's tables, channels (record 0xf with ctx) = agx_gpu_rctx_create (core, lifted from here in U1). 0 = the
 * channels line was printed (m->rc.ready says whether they completed), 1 = refused / failed before it (logged). The slot stays set up for the boot (nothing here is released). */
static int mu_slot_create(struct agx_fwboot *s, unsigned k, unsigned ctx, uint32_t ms, unsigned driver_policy)
{
    struct agx_mu_slot *m = &mu_slots[k];
    struct mu_hk hc = {s, k};
    const struct agx_gpu_rctx_hooks hk = {mu_ctx_ev, mu_alloc_ev, &hc, driver_policy ? NULL : mu_knobs_ev};
    struct agx_gpu_rctx_res res;
    struct agx_gpu_render_policy pol = agx_gpu_render_policy_driver();

    const _Bool was_parked = m->rc.parked;

    if (was_parked) { /* a destroyed slot (agx_gpu_rctx_destroy parked it): the instance stays, the container staged for the previous owner is forgotten (it was unmapped and its memory zeroed) */
        m->rplf_staged = 0;
        m->ready = 0;
        m->set = 0;
        m->value = 0;
    } else
        memset(m, 0, sizeof *m); /* the old chain cleared the slot after its context step; nothing here depends on the difference (a slot must not be ready to get here) */
    /* the operator's verdict / prefill knobs are taken from the monitor's own cfg (the single instance, s->g.rnd) */
    /* driver_policy (`render 23` only): 1 = the instance gets the driver's heap policy (growth service on, 96-block heap, agx_gpu_render_policy_driver); 2 (`render 23` with op 4) = the four heap
     * knobs of the policy (PM_BLOCKS, PM_EXPOSE, GROW, TA_PMFLAG) are the operator's own, typed before the instance is made (`agxfw render 0x3001 <n>` ... ; unset = the monitor's defaults 4 / 0 / 0 / 0, which
     * partial-render a heavy set); 0 = the multi tests keep the operator's knobs and defaults */
    if (driver_policy == 2) {
        const struct agx_rnd_cfg *c = &s->g.rnd.cfg;
        const uint8_t *au = s->g.rnd.autos; /* merge of a feature branch: a value the monitor's growth default put there (`render 3`) is not the operator's: unset for op 4 */
#define OPK(id) (c->set[id] && !au[id])

        pol.heap_blocks = (uint32_t)(OPK(AGX_RK_PM_BLOCKS) ? c->v[AGX_RK_PM_BLOCKS] : agx_rnd_knob_default(AGX_RK_PM_BLOCKS));
        pol.listed_blocks = (uint32_t)(OPK(AGX_RK_PM_EXPOSE) ? c->v[AGX_RK_PM_EXPOSE] : 0);
        pol.grow = (uint32_t)(OPK(AGX_RK_GROW) ? c->v[AGX_RK_GROW] : agx_rnd_knob_default(AGX_RK_GROW));
        pol.ta_pmflag = (uint32_t)(OPK(AGX_RK_TA_PMFLAG) ? c->v[AGX_RK_TA_PMFLAG] : agx_rnd_knob_default(AGX_RK_TA_PMFLAG));
#undef OPK
        LOG(s, "agxfw multi: slot %u (ctx %u): heap knobs are the operator's (op 4), not the driver policy: PM_BLOCKS %u, PM_EXPOSE %u, GROW %u, TA_PMFLAG %u\n", k, ctx, (unsigned)pol.heap_blocks,
            (unsigned)pol.listed_blocks, (unsigned)pol.grow, (unsigned)pol.ta_pmflag);
    }
    (void)agx_gpu_rctx_create_policy(&s->g, &m->rc, k, ctx, &s->g.rnd.cfg, ms, &hk, &res, driver_policy ? &pol : NULL);
    s->drained += res.drained;
    s->g.ctx_sel = 0;
    if (res.ctx_st != AGX_OK || res.alloc_st != AGX_OK)
        return 1;
    if (was_parked) {
        LOG(s, "agxfw multi: slot %u (ctx %u): parked instance reused (owner %u): the context record was written again, nothing allocated, the two channels (record 0xf with context %u) and the buffers kept\n", k, ctx,
            (unsigned)m->rc.owners, ctx);
        return m->rc.ready ? 0 : 1;
    }
    LOG(s, "agxfw multi: slot %u (ctx %u): channels (record 0xf with context %u): status %d, %s\n", k, ctx, ctx, (int)res.chan_st, m->rc.rnd.queues ? "COMPLETED" : "NOT completed");
    m->adopted_from = -1;
    if (m->rc.rnd.queues)
        m->bound_after = s->mu_h.kicked; /* the channels are registered with the firmware now: after this many jobs */
    return 0;
}

/* the chain of a slot of test a / test e SETUP: mu_slot_create, then (stage) the set: `render 11 <id>` + `render 9 1` on the swapped-in slot. Returns 0 ok, 1 refused / failed (logged). */
static int mu_slot_setup(struct agx_fwboot *s, unsigned k, unsigned ctx, unsigned set, uint32_t ms, _Bool stage)
{
    struct agx_mu_slot *m = &mu_slots[k];
    int rc = 1;

    if (mu_slot_create(s, k, ctx, ms, 0) != 0)
        return 1;
    m->set = set;
    mu_swap(s, m);
    if (s->g.rnd.queues && !stage)
        rc = 0; /* test e SETUP without staging: the set follows by RESTAGE */
    else if (s->g.rnd.queues && rnd_load(s, set) == 0 && rnd_replay(s, 1) == 0 && s->g.rnd.rpl.on)
        rc = 0;
    mu_swap(s, m);
    m->ready = rc == 0;
    m->staged = rc == 0 && stage;
    return rc;
}

static _Bool mu_done(struct agx_fwboot *s, const struct agx_mu_slot *m)
{
    return agx_rnd_done(&s->g.ksm, &m->rc.rnd, 2);
}

/* serve the type-6 requests that arrived: each goes to the instance whose HW-buffer ID it names (agx_gpu_rctx_events, core, lifted from here in U1); one nobody owns is counted and left unanswered */
static void mu_ev_unowned(void *ctx, uint32_t n, uint32_t slot)
{
    LOG(((struct mu_hk *)ctx)->s, "agxfw multi: heap growth request #%u names HW-buffer ID %u, which no instance owns: not answered\n", (unsigned)n, (unsigned)slot);
}

static void mu_ev_served(void *ctx, struct agx_gpu_rctx *rc, const uint32_t *memreq, uint32_t n, const struct agx_rnd_grow *d, const struct agx_gpu_event6 *r)
{
    struct agx_fwboot *s = ((struct mu_hk *)ctx)->s;

    if (!rnd_ev6_print(&rc->rnd, r)) /* merge of 2ad55dba: the instance's own job counters decide (the core reply counted the request on it) */
        return;
    rnd_ev6_line(s, memreq, n, d);
    rnd_ev6_log_done(s, r);
}

static unsigned mu_events(struct agx_fwboot *s, unsigned nslot)
{
    struct agx_gpu_rctx *rcs[2] = {&mu_slots[0].rc, &mu_slots[1].rc};
    struct mu_hk hc = {s, 0};
    const struct agx_gpu_rctx_ev6_hooks hk = {mu_ev_unowned, mu_ev_served, &hc};

    return agx_gpu_rctx_events(&s->g, rcs, nslot, &s->rnd_seen, &hk);
}

/* ---- the diagnostics of the next hardware run (cheap DRAM reads only): per instance before the kick and after the wait ----
 * hw f10-3..5 printed only "stamps seen" and a verdict, which could not tell a job that ran from one the firmware skipped. These lines say, per instance: the stamp words of its two queues (value
 * found, value wanted), the skip bits of the two kick entries (0 = runs, 2 = skipped: the firmware writes the stamp without running the job), the partial-render counters S1 +70 / +74 / +78 and
 * S2 +54 of its PM page, and whether ANY word of the render target changed (an FNV-1a hash over the staged target, and the count of words still at the sentinel). */
struct mu_snap {
    uint32_t st[2], skip[2], s1[3], s2_54, hash, sent, words, note[2], rec8a2;
};

static uint64_t mu_knob(const struct agx_rnd *r, unsigned id)
{
    return r->cfg.set[id] ? r->cfg.v[id] : agx_rnd_knob_default(id);
}

/* kicked = 0: the entries of the prepared job (ts[]); 1: of the job that was kicked (last_*_ts) */
static void mu_snap_take(const struct agx_fwboot *s, const struct agx_rnd *r, _Bool kicked, struct mu_snap *o)
{
    const volatile uint32_t *stw = (const volatile uint32_t *)s->g.ksm.b[AGX_KSM_B_STAMP].va;
    const volatile uint8_t *pms = (const volatile uint8_t *)r->b[AGX_RB_PMS].va;
    const volatile uint8_t *kqt = (const volatile uint8_t *)r->b[AGX_RB_KQ_TA].va, *kq3 = (const volatile uint8_t *)r->b[AGX_RB_KQ_3D].va;
    const volatile uint8_t *rt = r->rpl.on && r->rpl.stage ? (const volatile uint8_t *)r->rpl.stage + r->rpl.rt_off : NULL;
    const uint32_t sent = (uint32_t)mu_knob(r, AGX_RK_RT_SENTINEL);

    memset(o, 0, sizeof *o);
    o->hash = 0x811c9dc5u;
    if (stw) {
        o->st[0] = stw[mu_knob(r, AGX_RK_Q_TA)];
        o->st[1] = stw[mu_knob(r, AGX_RK_Q_3D)];
    }
    if (kqt && kq3) {
        o->skip[0] = kqt[(((kicked ? r->last_ta_ts : r->ts[0]) & 0xff) * AGX_KSM_ENTRY_BYTES)] & 3u;
        o->skip[1] = kq3[(((kicked ? r->last_3d_ts : r->ts[1]) & 0xff) * AGX_KSM_ENTRY_BYTES)] & 3u;
    }
    {
        const volatile uint8_t *ta = (const volatile uint8_t *)r->b[AGX_RB_TA].va, *r3 = (const volatile uint8_t *)r->b[AGX_RB_3D].va;

        if (ta && r3) { /* the notifier words the firmware moves when a job ends (#1440) and the TA record's job counter byte */
            o->note[0] = rd32p(ta + AGX_RND_TA_NOTE + 0x20);
            o->note[1] = rd32p(r3 + AGX_RND_3D_NOTE + 0x20);
            o->rec8a2 = ta[0x8a2];
        }
    }
    if (pms) {
        for (unsigned i = 0; i < 3; i++)
            o->s1[i] = rd32p(pms + AGX_RND_PM_S1 + 0x70 + 4 * i);
        o->s2_54 = rd32p(pms + AGX_RND_PM_S2 + 0x54);
    }
    if (rt)
        for (uint32_t i = 0; i + 4 <= r->rpl.rt_bytes; i += 4) {
            const uint32_t w = rd32p(rt + i);

            o->hash = (o->hash ^ w) * 0x01000193u;
            o->sent += w == sent;
            o->words++;
        }
}

static void mu_snap_log(struct agx_fwboot *s, const char *who, const struct agx_rnd *r, uint32_t want, const struct mu_snap *n, const struct mu_snap *before)
{
    const unsigned ta_ok = n->st[0] == want, d3_ok = n->st[1] == want + 1;

    if (before == NULL)
        LOG(s, "%s before kick: stamp words TA 0x%08x 3D 0x%08x, wanted TA 0x%08x 3D 0x%08x, kick entry skip bits TA %u 3D %u (0 = runs, 2 = skipped), S1 +70 %x +74 %x +78 %x S2 +54 %x, target %u words, %u at the sentinel 0x%08x, hash 0x%08x, notifier +0x20 TA %x 3D %x, TA rec +0x8a2 %u\n",
            who, (unsigned)n->st[0], (unsigned)n->st[1], (unsigned)want, (unsigned)(want + 1), (unsigned)n->skip[0], (unsigned)n->skip[1], (unsigned)n->s1[0], (unsigned)n->s1[1], (unsigned)n->s1[2],
            (unsigned)n->s2_54, (unsigned)n->words, (unsigned)n->sent, (unsigned)mu_knob(r, AGX_RK_RT_SENTINEL), (unsigned)n->hash, (unsigned)n->note[0], (unsigned)n->note[1],
            (unsigned)n->rec8a2);
    else
        LOG(s, "%s after: stamp words TA 0x%08x 3D 0x%08x (wanted TA 0x%08x 3D 0x%08x, TA %s 3D %s), kick entry skip bits TA %u 3D %u, S1 +70 %x +74 %x +78 %x S2 +54 %x, target changed %s (hash 0x%08x -> 0x%08x, %u of %u words at the sentinel, were %u), notifier +0x20 TA %x 3D %x, TA rec +0x8a2 %u\n",
            who, (unsigned)n->st[0], (unsigned)n->st[1], (unsigned)want, (unsigned)(want + 1), ta_ok ? "ok" : "NOT it", d3_ok ? "ok" : "NOT it", (unsigned)n->skip[0], (unsigned)n->skip[1], (unsigned)n->s1[0],
            (unsigned)n->s1[1], (unsigned)n->s1[2], (unsigned)n->s2_54, n->hash != before->hash ? "yes" : "no", (unsigned)before->hash, (unsigned)n->hash, (unsigned)n->sent, (unsigned)n->words, (unsigned)before->sent,
            (unsigned)n->note[0], (unsigned)n->note[1], (unsigned)n->rec8a2);
}

/* the ring events of the test (type-1 stamp-index mask: bit q = the firmware raised the completion event of queue q; stamp bits of test a: 3 4 5 6 = 0x78 in word 0) and the skip warning */
static void mu_ring_log(struct agx_fwboot *s, const char *test)
{
    uint32_t m[4];

    agx_fwring_take_stamps(&s->g.fwr, m);
    LOG(s, "agxfw multi %s: ring events: type-1 mask %08x %08x %08x %08x; type-4 %u type-7 %u type-6 %u other %u, %u drained\n", test, (unsigned)m[0], (unsigned)m[1], (unsigned)m[2], (unsigned)m[3],
        (unsigned)s->g.fwr.faults, (unsigned)s->g.fwr.chan_errors, (unsigned)s->g.fwr.memreqs, (unsigned)s->g.fwr.other, (unsigned)s->drained);
}

static void mu_skip_warn(struct agx_fwboot *s, const char *test, const char *what, const struct mu_snap *n)
{
    if ((n->skip[0] | n->skip[1]) != 0)
        LOG(s, "agxfw multi %s: WARNING: a kick entry carries skip bits (%s TA %u 3D %u): the firmware completes a skipped job and writes its stamp without running it, so `stamps seen` proves nothing here; only the target does\n", test, what,
            (unsigned)n->skip[0], (unsigned)n->skip[1]);
}

/* ---- the jobs of the boot (agx_multi.h struct agx_mu_hist): every render job that is kicked is described, and before it the log says what it shares with the one before ---- */
static void mu_job_of(const struct agx_fwboot *s, int place, struct agx_mu_job *j)
{
    const _Bool single = place == AGX_MU_PLACE_SINGLE;
    const struct agx_rnd *r = single ? &s->g.rnd : &mu_slots[place].rc.rnd;

    memset(j, 0, sizeof *j);
    j->place = place;
    j->ctx = (unsigned)mu_knob(r, AGX_RK_CTX);
    j->q_ta = (unsigned)mu_knob(r, AGX_RK_Q_TA);
    j->q_3d = (unsigned)mu_knob(r, AGX_RK_Q_3D);
    j->hwbuf = (unsigned)mu_knob(r, AGX_RK_PM_PAGES);
    j->uma_slot = (unsigned)mu_knob(r, AGX_RK_UMA_SLOT);
    j->set = single ? s->rplf_staged : mu_slots[place].set;
    j->bound_after = single ? s->mu_h.single_bound : mu_slots[place].bound_after;
    j->adopted_from = single ? -1 : mu_slots[place].adopted_from;
}

static void mu_note_kick(struct agx_fwboot *s, int place)
{
    struct agx_mu_job cur;
    char line[800];

    mu_job_of(s, place, &cur);
    agx_mu_set_fmt(s->os.io->vfmt);
    for (unsigned part = 1; part <= 2; part++)
        if (agx_mu_share_line(line, sizeof line, part, &s->mu_h, &cur) > 0)
            LOG(s, "%s\n", line);
    agx_mu_hist_kick(&s->mu_h, &cur);
}

static void mu_note_done(struct agx_fwboot *s, _Bool done, unsigned partial)
{
    agx_mu_hist_done(&s->mu_h, done, partial);
}

/* a user context's tables are not grow-only guarded (uat.fw_live is set for context 0 only): a second arena staged at the same captured VAs would REPLACE the leaves the first one mapped, with no TLB invalidate; CTX0-MAP / CTX-SEP.md */
#define MU_ARENA_CLASH(op, what) op ": the other slot is in the same context and already mapped replay VAs there; a second staging arena at the same captured VAs would replace its page-table leaves without an invalidate (only context 0 is grow-only guarded): " what "; nothing touched"
static _Bool mu_set_ok(unsigned set)
{
    return set > agx_rplf_count() && set <= agx_rplf_count() + agx_rplf_set_count();
}

/* ---- test e (agx_multi.h): SETUP / RESTAGE / RUN of one render instance as separate commands; the operator's list decides the order, the log says what each job shares with the one before ---- */
static int mu_e_setup(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    const unsigned k = a->e_slot;
    struct agx_mu_slot *m = &mu_slots[k];
    char why[260];

    if (m->ready) {
        mu_f(s, why, sizeof why, "SETUP: slot %u is already set up in this boot (its buffers, context and arena are kept, nothing is released while the firmware is live); nothing touched", k);
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, why);
        return 1;
    }
    if (a->e_ctx < 1 || a->e_ctx > AGX_FWBOOT_UCTX_N) {
        mu_f(s, why, sizeof why, "SETUP: context %u is not a user context (1..%u); nothing touched", a->e_ctx, (unsigned)AGX_FWBOOT_UCTX_N);
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, why);
        return 1;
    }
    if (a->e_nostage ? a->e_set != 0 : !mu_set_ok(a->e_set)) {
        mu_f(s, why, sizeof why, "SETUP: set id %u is %s (ids %u..%u: `agxfw render 11 <id>`; 0 only with the no-staging bit); nothing touched", a->e_set, a->e_nostage ? "given although no staging was asked for" : "not a set with an expected render target",
             agx_rplf_count() + 1, agx_rplf_count() + agx_rplf_set_count());
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, why);
        return 1;
    }
    if (!a->e_nostage && mu_slots[k ^ 1u].ready && mu_slots[k ^ 1u].rc.ctx == a->e_ctx && mu_slots[k ^ 1u].rc.rnd.rpl.arena_va) {
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, MU_ARENA_CLASH("SETUP", "set up without staging (bit 20) and stage it later with RESTAGE + ADOPT"));
        return 1;
    }
    if (!mu_preconditions(s, AGX_MU_E, 1))
        return 1;
    if (mu_slot_setup(s, k, a->e_ctx, a->e_set, ms, !a->e_nostage) != 0) {
        mu_f(s, why, sizeof why, "SETUP: slot %u (ctx %u%s) could not be set up (see the lines above)", k, a->e_ctx, a->e_nostage ? ", no staging" : "");
        mu_say(s, AGX_MU_E, AGX_MU_FAIL, why);
        return 1;
    }
    LOG(s, "agxfw multi e: slot %u set up: ctx %u, queues TA %u 3D %u, HW-buffer ID %u, %s; its channels (record 0xf) were registered after %u kicked job(s) of this boot\n", k, a->e_ctx, 3u + 2u * k, 4u + 2u * k,
        (unsigned)m->rc.hwbuf, a->e_nostage ? "no set staged yet (RESTAGE follows)" : "set staged", m->bound_after);
    mu_f(s, why, sizeof why, "SETUP: slot %u ready (ctx %u, queues TA %u 3D %u, HW-buffer ID %u%s)", k, a->e_ctx, 3u + 2u * k, 4u + 2u * k, (unsigned)m->rc.hwbuf, a->e_nostage ? ", nothing staged" : "");
    mu_say(s, AGX_MU_E, AGX_MU_PASS, why);
    return 0;
}

static int mu_e_restage(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    const unsigned k = a->e_slot;
    struct agx_mu_slot *m = &mu_slots[k], *o = &mu_slots[k ^ 1u];
    _Bool ok;
    char why[300];

    (void)ms;
    if (!m->ready) {
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, "RESTAGE: the slot is not set up (SETUP first); nothing touched");
        return 1;
    }
    if (!mu_set_ok(a->e_set)) {
        mu_f(s, why, sizeof why, "RESTAGE: set id %u is not a set with an expected render target (ids %u..%u: `agxfw render 11 <id>`); nothing touched", a->e_set, agx_rplf_count() + 1, agx_rplf_count() + agx_rplf_set_count());
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, why);
        return 1;
    }
    if (a->e_adopt) {
        const char *bad = !o->ready || !o->staged || !o->rc.rnd.rpl.arena_va ? "the other slot is not set up with a staged arena replay" : o->rc.ctx != m->rc.ctx ? "the other slot is in another context (its mappings are not this context's)" :
                          m->rc.rnd.rpl.arena_va ? "this slot has a staging arena of its own already" : NULL;

        if (bad) {
            mu_f(s, why, sizeof why, "RESTAGE: adopt refused: %s; nothing touched", bad);
            mu_say(s, AGX_MU_E, AGX_MU_REFUSED, why);
            return 1;
        }
    }
    if (!a->e_adopt && o->ready && o->rc.ctx == m->rc.ctx && o->rc.rnd.rpl.arena_va && !m->rc.rnd.rpl.arena_va) {
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, MU_ARENA_CLASH("RESTAGE", "use the ADOPT bit"));
        return 1;
    }
    if (!mu_preconditions(s, AGX_MU_E, 1))
        return 1;
    mu_swap(s, m);
    if (a->e_adopt) { /* the captured VAs are mapped in the context once: this instance stages into the arena the other one already mapped (its page bitmaps come with it) */
        s->g.rnd.rpl.arena_va = o->rc.rnd.rpl.arena_va;
        s->g.rnd.rpl.arena_pa = o->rc.rnd.rpl.arena_pa;
        memcpy(s->g.rnd.rpl.amap, o->rc.rnd.rpl.amap, sizeof s->g.rnd.rpl.amap);
        memcpy(s->g.rnd.rpl.aalias, o->rc.rnd.rpl.aalias, sizeof s->g.rnd.rpl.aalias);
    }
    ok = rnd_load(s, a->e_set) == 0 && rnd_replay(s, 1) == 0 && s->g.rnd.rpl.on;
    if (a->e_adopt)
        for (unsigned i = 0; i < sizeof s->g.rnd.rpl.amap; i++) { /* pages this staging mapped are the context's: the other slot must not map them again */
            o->rc.rnd.rpl.amap[i] |= s->g.rnd.rpl.amap[i];
            o->rc.rnd.rpl.aalias[i] |= s->g.rnd.rpl.aalias[i];
        }
    mu_swap(s, m);
    if (ok) {
        m->staged = 1;
        m->set = a->e_set;
        m->adopted_from = a->e_adopt ? (int)(k ^ 1u) : m->adopted_from;
    }
    mu_f(s, why, sizeof why, "RESTAGE: slot %u (ctx %u) %s set %u%s", k, m->rc.ctx, ok ? "now holds" : "could NOT stage", a->e_set, a->e_adopt ? " (in the arena of the other slot: that slot must not run again)" : "");
    mu_say(s, AGX_MU_E, ok ? AGX_MU_PASS : AGX_MU_FAIL, why);
    return ok ? 0 : 1;
}

static int mu_e_run(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    const unsigned k = a->e_slot;
    struct agx_mu_slot *m = &mu_slots[k];
    struct agx_rnd *r = &m->rc.rnd;
    const volatile uint8_t *pms = (const volatile uint8_t *)r->b[AGX_RB_PMS].va;
    struct mu_snap snap0, now;
    unsigned f0, faults, t, partial = 0, unowned = 0;
    agx_status st;
    int vr = 1;
    _Bool done, ok;
    char who[80], why[300];

    if (!m->ready || !m->staged) {
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, "RUN: the slot is not set up with a staged set (SETUP, and RESTAGE when it was set up without staging); nothing touched");
        return 1;
    }
    if (!mu_preconditions(s, AGX_MU_E, 1))
        return 1;
    if (a->e_gap_s) {
        LOG(s, "agxfw multi e: idle gap of %u s before the job (the rings are served, nothing is kicked)\n", a->e_gap_s);
        for (t = 0; t < a->e_gap_s * 1000u && !s->os.fault && !s->g.dev.sapt_fatal; t++) {
            uint32_t e = 0;

            (void)agx_gpu_poll_rtkit(&s->g, &e);
            if (s->g.rings)
                s->drained += agx_gpu_drain_both(&s->g);
            unowned += mu_events(s, 2);
            agx_udelay(&s->os.os, 1000);
        }
    }
    {
        const uint32_t base = 0x5a5a3000u + 4u * s->rnd_n;

        s->rnd_n++;
        m->value = base + 0x10u * k;
    }
    rnd_grow_counters_reset(r); /* the growth service's counters of this job (the policy itself was applied at SETUP, as for the other multi tests) */
    st = agx_rnd_prepare(&s->g.dev, &s->g.ksm, r, 2, m->value);
    if (st != AGX_OK) {
        mu_f(s, why, sizeof why, "RUN: prepare of slot %u failed (status %d); nothing kicked", k, (int)st);
        mu_say(s, AGX_MU_E, AGX_MU_FAIL, why);
        return ksm_end(s, 0);
    }
    f0 = s->g.fwr.faults;
    mu_f(s, who, sizeof who, "agxfw multi e: slot %u (id %u, ctx %u)", k, m->set, m->rc.ctx);
    mu_snap_take(s, r, 0, &snap0);
    mu_snap_log(s, who, r, m->value, &snap0, NULL);
    mu_note_kick(s, (int)k);
    rnd_log_regwin(s, "e kick"); /* GPU register read-out as `render 6` prints it (AGX_DIAG; reads only): what the window shows of the job before this one */
    st = agx_rnd_kick(&s->g.dev, r, 2, m->value);
    LOG(s, "agxfw multi e: kicked slot %u (kick status %d), stamps wanted TA 0x%08x 3D 0x%08x; no recovery runs before or after it\n", k, (int)st, (unsigned)m->value, (unsigned)(m->value + 1));
    for (t = 0; t < ms && st == AGX_OK && !s->os.fault && !s->g.dev.sapt_fatal && !mu_done(s, m); t++) {
        uint32_t e = 0;

        (void)agx_gpu_poll_rtkit(&s->g, &e);
        if (s->g.rings)
            s->drained += agx_gpu_drain_both(&s->g);
        unowned += mu_events(s, 2);
        agx_udelay(&s->os.os, 1000);
    }
    if (s->g.rings)
        s->drained += agx_gpu_drain_both(&s->g);
    faults = s->g.fwr.faults - f0;
    done = st == AGX_OK && mu_done(s, m);
    rnd_log_regwin(s, done ? "e done" : "e hang"); /* the same read-out after the wait: is this job's TA list in the registers (1ca10 = its TA stamp value, 1c830 = its HW-buffer ID)? */
    mu_snap_take(s, r, 1, &now);
    mu_snap_log(s, who, r, m->value, &now, &snap0);
    mu_skip_warn(s, "e", "the job", &now);
    mu_ring_log(s, "e");
    if (pms)
        partial = rd32p(pms + AGX_RND_PM_S1 + 0x70);
    LOG(s, "agxfw multi e: slot %u (id %u, ctx %u): %s after %u ms, %u fault(s); partial renders S1 +70 %x +74 %x +78 %x (%s)\n", k, m->set, m->rc.ctx, done ? "stamps both seen" : "stamps NOT both seen", t, faults,
        pms ? (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x70) : 0u, pms ? (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x74) : 0u, pms ? (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x78) : 0u,
        partial ? "had partial renders" : "plain, no partial render");
    mu_note_done(s, done, partial);
    {
        char gw[40];

        mu_f(s, gw, sizeof gw, "multi e slot %u", k);
        rnd_grow_summary(s, r, gw);
        if (r->gj_denied)
            rnd_grow_exhausted_norerun(s, gw, r->gj_req, r->gj_denied, rnd_grow_blocks_end(r), rnd_knob_of(r, AGX_RK_PM_BLOCKS));
    }
    mu_swap(s, m);
    if (done)
        vr = rnd_tri_verdict(s);
    mu_swap(s, m);
    LOG(s, "agxfw multi e: slot %u (id %u, ctx %u): verdict %s\n", k, m->set, m->rc.ctx, done ? (vr == 0 ? "PASS" : "FAIL") : "not judged (no completion)");
    ok = done && vr == 0 && faults == 0 && unowned == 0;
    mu_f(s, why, sizeof why, "RUN: slot %u (id %u, ctx %u, %s) %s, %u fault(s), %u unowned growth request(s)", k, m->set, m->rc.ctx, partial ? "partial renders" : "plain", done ? "completed" : "did NOT complete", faults, unowned);
    mu_say(s, AGX_MU_E, ok ? AGX_MU_PASS : AGX_MU_FAIL, why);
    return ksm_end(s, ok);
}

static int mu_e(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    if (a->reserved) {
        mu_say(s, AGX_MU_E, AGX_MU_REFUSED, "reserved bits set or a bad op / slot in the argument (test e: bits 11:8 op 1 SETUP 2 RESTAGE 3 RUN, bits 13:12 slot 0..1; SETUP: 19:16 context, 20 no staging, 47:32 set id; RESTAGE: 21 adopt, 47:32 set id; RUN: 27:24 idle gap in s; every other bit reserved); nothing touched");
        return 1;
    }
    switch (a->e_op) {
    case AGX_MU_E_SETUP:
        return mu_e_setup(s, a, ms);
    case AGX_MU_E_RESTAGE:
        return mu_e_restage(s, a, ms);
    default:
        return mu_e_run(s, a, ms);
    }
}

/* test a, sequential variant (bit 24; experiment E4 of the task notes, the task notes): A is prepared, kicked and waited for (stamps or the timeout) and judged, and only then B is prepared, kicked,
 * waited for and judged. The counters of the partial renders of each instance are printed (S1 +70 TA suspends, +74 partial 3D passes, +78 TA resumes). Question: does a plain set B in another context / queues /
 * HW-buffer ID complete after a set A with partial renders (and the swapped order as control)? Both instances are set up (contexts, channels, staging) BEFORE A is kicked, as in the back-to-back form. */
static int mu_a_seq(struct agx_fwboot *s, const unsigned set[2], uint32_t ms)
{
    const uint32_t base = 0x5a5a3000u + 4u * s->rnd_n;
    unsigned ok_sets = 0, partial[2] = {0, 0}, unowned = 0, faults_all = 0;
    _Bool done[2] = {0, 0};
    char why[240];
    _Bool all_ok;

    s->rnd_n++;
    for (unsigned k = 0; k < 2; k++)
        LOG(s, "agxfw multi a: set %c (id %u, ctx %u): staged %s\n", 'A' + k, set[k], mu_slots[k].rc.ctx, mu_slots[k].rc.rnd.rpl.arena ? "in the arena" : "in its OWN buffer (not an arena set)");
    for (unsigned k = 0; k < 2; k++) {
        struct agx_rnd *r = &mu_slots[k].rc.rnd;
        const volatile uint8_t *pms = (const volatile uint8_t *)r->b[AGX_RB_PMS].va;
        unsigned f0, faults, t;
        agx_status st;
        int vr = 1;
        char who[64];
        struct mu_snap snap0, now;

        mu_slots[k].value = base + 0x10u * k;
        rnd_grow_counters_reset(r);
        st = agx_rnd_prepare(&s->g.dev, &s->g.ksm, r, 2, mu_slots[k].value);
        if (st != AGX_OK) {
            mu_f(s, why, sizeof why, "sequential: prepare of context %c failed (status %d); nothing kicked for it", 'A' + k, (int)st);
            mu_say(s, AGX_MU_A, AGX_MU_FAIL, why);
            return ksm_end(s, 0);
        }
        f0 = s->g.fwr.faults;
        mu_f(s, who, sizeof who, "agxfw multi a: set %c (id %u, ctx %u)", 'A' + k, set[k], mu_slots[k].rc.ctx);
        mu_snap_take(s, r, 0, &snap0);
        mu_snap_log(s, who, r, mu_slots[k].value, &snap0, NULL);
        mu_note_kick(s, (int)k);
        st = agx_rnd_kick(&s->g.dev, r, 2, mu_slots[k].value);
        LOG(s, "agxfw multi a: sequential: kicked %c (kick status %d), stamps wanted TA 0x%08x 3D 0x%08x%s\n", 'A' + k, (int)st, (unsigned)mu_slots[k].value, (unsigned)(mu_slots[k].value + 1),
            k ? " (A's job is finished or timed out)" : " (B is not prepared yet)");
        for (t = 0; t < ms && st == AGX_OK && !s->os.fault && !s->g.dev.sapt_fatal && !mu_done(s, &mu_slots[k]); t++) {
            uint32_t e = 0;

            (void)agx_gpu_poll_rtkit(&s->g, &e);
            if (s->g.rings)
                s->drained += agx_gpu_drain_both(&s->g);
            unowned += mu_events(s, 2);
            agx_udelay(&s->os.os, 1000);
        }
        if (s->g.rings)
            s->drained += agx_gpu_drain_both(&s->g);
        faults = s->g.fwr.faults - f0;
        faults_all += faults;
        done[k] = st == AGX_OK && mu_done(s, &mu_slots[k]);
        mu_snap_take(s, r, 1, &now);
        mu_snap_log(s, who, r, mu_slots[k].value, &now, &snap0);
        mu_skip_warn(s, "a", k ? "set B" : "set A", &now);
        mu_ring_log(s, "a");
        {
            char gw[40];

            mu_f(s, gw, sizeof gw, "multi a seq set %c", 'A' + k);
            rnd_grow_summary(s, r, gw);
            if (r->gj_denied)
                rnd_grow_exhausted_norerun(s, gw, r->gj_req, r->gj_denied, rnd_grow_blocks_end(r), rnd_knob_of(r, AGX_RK_PM_BLOCKS));
        }
        if (pms)
            partial[k] = rd32p(pms + AGX_RND_PM_S1 + 0x70);
        mu_note_done(s, done[k], partial[k]);
        LOG(s, "agxfw multi a: set %c (id %u, ctx %u): %s after %u ms, %u fault(s); partial renders S1 +70 %x +74 %x +78 %x (%s)\n", 'A' + k, set[k], mu_slots[k].rc.ctx, done[k] ? "stamps both seen" : "stamps NOT both seen", t,
            faults, pms ? (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x70) : 0u, pms ? (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x74) : 0u, pms ? (unsigned)rd32p(pms + AGX_RND_PM_S1 + 0x78) : 0u,
            partial[k] ? "had partial renders" : "plain, no partial render");
        mu_swap(s, &mu_slots[k]);
        if (done[k])
            vr = rnd_tri_verdict(s);
        mu_swap(s, &mu_slots[k]);
        LOG(s, "agxfw multi a: set %c (id %u, ctx %u): verdict %s\n", 'A' + k, set[k], mu_slots[k].rc.ctx, done[k] ? (vr == 0 ? "PASS" : "FAIL") : "not judged (no completion)");
        ok_sets += done[k] && vr == 0;
        if (s->os.fault || s->g.dev.sapt_fatal)
            break;
    }
    all_ok = ok_sets == 2 && faults_all == 0 && unowned == 0;
    mu_f(s, why, sizeof why, "sequential: A (id %u, %s) %s, then B (id %u, %s) %s; %u of 2 sets pass, %u fault(s), %u unowned growth request(s)", set[0], partial[0] ? "partial renders" : "plain",
         done[0] ? "completed" : "did NOT complete", set[1], partial[1] ? "partial renders" : "plain", done[1] ? "completed" : "did NOT complete", ok_sets, faults_all, unowned);
    mu_say(s, AGX_MU_A, all_ok ? AGX_MU_PASS : AGX_MU_FAIL, why);
    return ksm_end(s, all_ok);
}

/* test a: two user contexts, each renders its own set, both submitted back to back before either completes */
static int mu_a(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    struct agx_mu_order ord = {0};
    unsigned f0, faults, t, unowned = 0, ok_sets = 0;
    uint32_t base;
    agx_status st[2] = {AGX_OK, AGX_OK};
    char why[200];
    _Bool all_ok;
    struct mu_snap snap0[2];
    const unsigned set[2] = {a->set_a, a->set_b};

    if (a->reserved) {
        mu_say(s, AGX_MU_A, AGX_MU_REFUSED, "reserved bits set in the argument (test a: bit 24 sequential, bit 25 wide ids at 47:32 / 63:48; every other bit above 23 is reserved, and with bit 25 bits 23:8 too); nothing touched");
        return 1;
    }
    if (!mu_preconditions(s, AGX_MU_A, 1))
        return 1;
    if (mu_slots[0].ready || mu_slots[1].ready) {
        mu_say(s, AGX_MU_A, AGX_MU_REFUSED, "test a already ran in this boot (its buffers, contexts and arenas are kept, nothing is released while the firmware is live): boot again; nothing touched");
        return 1;
    }
    for (unsigned k = 0; k < 2; k++)
        if (set[k] <= agx_rplf_count() || set[k] > agx_rplf_count() + agx_rplf_set_count()) {
            mu_f(s, why, sizeof why, "set id %u of context %c is not a set with an expected render target (ids %u..%u: `agxfw render 11 <id>`); nothing touched", set[k], 'A' + k, agx_rplf_count() + 1,
                     agx_rplf_count() + agx_rplf_set_count());
            mu_say(s, AGX_MU_A, AGX_MU_REFUSED, why);
            return 1;
        }
    for (unsigned k = 0; k < 2; k++)
        if (mu_slot_setup(s, k, 1u + k, set[k], ms, 1) != 0) {
            mu_f(s, why, sizeof why, "context %c (ctx %u, set %u) could not be set up (see the lines above); the second context and the jobs were not started", 'A' + k, 1u + k, set[k]);
            mu_say(s, AGX_MU_A, AGX_MU_FAIL, why);
            return 1;
        }
    if (a->sequential)
        return mu_a_seq(s, set, ms);
    base = 0x5a5a3000u + 4u * s->rnd_n;
    s->rnd_n++;
    for (unsigned k = 0; k < 2; k++) { /* untimed: both jobs are built before either is kicked */
        mu_slots[k].value = base + 0x10u * k;
        rnd_grow_counters_reset(&mu_slots[k].rc.rnd);
        st[k] = agx_rnd_prepare(&s->g.dev, &s->g.ksm, &mu_slots[k].rc.rnd, 2, mu_slots[k].value);
        if (st[k] != AGX_OK) {
            mu_f(s, why, sizeof why, "prepare of context %c failed (status %d); nothing kicked", 'A' + k, (int)st[k]);
            mu_say(s, AGX_MU_A, AGX_MU_FAIL, why);
            return 1;
        }
    }
    f0 = s->g.fwr.faults;
    for (unsigned k = 0; k < 2; k++) { /* before the kicks, so that no log line sits between the doorbells and the first stamp check (the console is slow: a line there let the jobs finish before "0 ms") */
        char who[64];

        mu_f(s, who, sizeof who, "agxfw multi a: set %c (id %u, ctx %u)", 'A' + k, set[k], mu_slots[k].rc.ctx);
        mu_snap_take(s, &mu_slots[k].rc.rnd, 0, &snap0[k]);
        mu_snap_log(s, who, &mu_slots[k].rc.rnd, mu_slots[k].value, &snap0[k], NULL);
        mu_note_kick(s, (int)k);
    }
    for (unsigned k = 0; k < 2; k++) { /* back to back: no completion wait between the two kicks (2 doorbells of A, then 2 of B) */
        st[k] = agx_rnd_kick(&s->g.dev, &mu_slots[k].rc.rnd, 2, mu_slots[k].value);
        if (st[k] == AGX_OK)
            agx_mu_order_note(&ord, k);
    }
    for (t = 0; t < ms && st[0] == AGX_OK && st[1] == AGX_OK && !s->os.fault && !s->g.dev.sapt_fatal && !(a->recover ? mu_done(s, &mu_slots[0]) : (mu_done(s, &mu_slots[0]) && mu_done(s, &mu_slots[1]))); t++) {
        uint32_t e = 0;

        (void)agx_gpu_poll_rtkit(&s->g, &e);
        if (s->g.rings)
            s->drained += agx_gpu_drain_both(&s->g);
        unowned += mu_events(s, 2);
        agx_udelay(&s->os.os, 1000);
    }
    if (a->recover) { /* K4: A has stamped (or the time ran out); B was kicked right behind it and may be in flight now. The level-1 recovery for A's partial renders runs HERE, with B's job possibly still running, then B is waited for */
        const _Bool a_done = st[0] == AGX_OK && mu_done(s, &mu_slots[0]);
        const _Bool b_before = st[1] == AGX_OK && mu_done(s, &mu_slots[1]);
        struct rec_time rt = {0, 0, 0, 0, 0};
        const unsigned t_a = t;
        unsigned s1_a = 0;
        int rr = 0;
        uint32_t t_b0;

        if (s->g.rings)
            s->drained += agx_gpu_drain_both(&s->g);
        mu_swap(s, &mu_slots[0]);
        s1_a = s->g.rnd.b[AGX_RB_PMS].va != NULL ? rd32p((const volatile uint8_t *)s->g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S1 + 0x70) : 0u;
        if (a_done)
            rr = rnd_rec_partial(s, "agxfw multi a: recover", &rt); /* the monitor's own recovery step on A's instance: 1 = ran and completed, 0 = none due, -1 = failed */
        mu_swap(s, &mu_slots[0]);
        LOG(s, "agxfw multi a: recover: A (id %u, ctx %u) %s after %u ms, S1 +0x70 = %u; B (id %u, ctx %u) at that moment: stamps %s (kicked right behind A)\n", set[0], mu_slots[0].rc.ctx, a_done ? "stamped" : "did NOT stamp",
            t_a, s1_a, set[1], mu_slots[1].rc.ctx, b_before ? "ALREADY seen" : "NOT yet seen (in flight or hung)");
        LOG(s, "agxfw multi a: recover: level-1 recovery for A %s%s\n", !a_done ? "not run (A did not stamp)" : rr > 0 ? "COMPLETE" : rr < 0 ? "FAILED" : "not due (no partial render counted)",
            rr != 0 && b_before ? "; B had finished before it" : rr != 0 ? "; B was NOT finished when it ran" : "");
        t_b0 = t;
        for (; t < ms && st[1] == AGX_OK && a_done && !s->os.fault && !s->g.dev.sapt_fatal && !mu_done(s, &mu_slots[1]); t++) {
            uint32_t e = 0;

            (void)agx_gpu_poll_rtkit(&s->g, &e);
            if (s->g.rings)
                s->drained += agx_gpu_drain_both(&s->g);
            unowned += mu_events(s, 2);
            agx_udelay(&s->os.os, 1000);
        }
        LOG(s, "agxfw multi a: recover: B (id %u, ctx %u) %s (waited %u ms after the recovery; `agxfw render 12 2` judges B's target when it completed)\n", set[1], mu_slots[1].rc.ctx,
            b_before ? "completed BEFORE the recovery" : mu_done(s, &mu_slots[1]) ? "completed AFTER the recovery" : "NEVER completed", t - t_b0);
    }
    if (s->g.rings)
        s->drained += agx_gpu_drain_both(&s->g);
    faults = s->g.fwr.faults - f0;
    LOG(s, "agxfw multi a: doorbells rung in the order %s (kick status A %d B %d), stamps wanted A TA 0x%08x 3D 0x%08x, B TA 0x%08x 3D 0x%08x\n", agx_mu_order_is_sequential(&ord) ? "A then B" : "NOT A then B",
        (int)st[0], (int)st[1], (unsigned)mu_slots[0].value, (unsigned)(mu_slots[0].value + 1), (unsigned)mu_slots[1].value, (unsigned)(mu_slots[1].value + 1));
    LOG(s, "agxfw multi a: %u ms, %u fault(s) (type-4), %u unowned growth request(s)\n", t, faults, unowned);
    for (unsigned k = 0; k < 2; k++) {
        char who[64];
        struct mu_snap now;

        mu_f(s, who, sizeof who, "agxfw multi a: set %c (id %u, ctx %u)", 'A' + k, set[k], mu_slots[k].rc.ctx);
        mu_snap_take(s, &mu_slots[k].rc.rnd, 1, &now);
        mu_snap_log(s, who, &mu_slots[k].rc.rnd, mu_slots[k].value, &now, &snap0[k]);
        mu_skip_warn(s, "a", k ? "set B" : "set A", &now);
    }
    mu_ring_log(s, "a");
    for (unsigned k = 0; k < 2; k++) {
        char gw[40];

        mu_f(s, gw, sizeof gw, "multi a set %c", 'A' + k);
        rnd_grow_summary(s, &mu_slots[k].rc.rnd, gw);
        if (mu_slots[k].rc.rnd.gj_denied)
            rnd_grow_exhausted_norerun(s, gw, mu_slots[k].rc.rnd.gj_req, mu_slots[k].rc.rnd.gj_denied, rnd_grow_blocks_end(&mu_slots[k].rc.rnd), rnd_knob_of(&mu_slots[k].rc.rnd, AGX_RK_PM_BLOCKS));
    }
    for (unsigned k = 0; k < 2; k++) {
        const _Bool done = mu_done(s, &mu_slots[k]);
        int vr = 1;

        LOG(s, "agxfw multi a: set %c (id %u, ctx %u): stamps %s\n", 'A' + k, set[k], mu_slots[k].rc.ctx, done ? "both seen" : "NOT both seen");
        if (k == 1) /* the two jobs were in flight together: the history knows the later one as last; the earlier outcome is not tracked here */
            mu_note_done(s, done, 0);
        mu_swap(s, &mu_slots[k]);
        if (done)
            vr = rnd_tri_verdict(s);
        mu_swap(s, &mu_slots[k]);
        LOG(s, "agxfw multi a: set %c (id %u, ctx %u): verdict %s\n", 'A' + k, set[k], mu_slots[k].rc.ctx, done ? (vr == 0 ? "PASS" : "FAIL") : "not judged (no completion)");
        ok_sets += done && vr == 0;
    }
    all_ok = ok_sets == 2 && faults == 0 && unowned == 0 && agx_mu_order_is_sequential(&ord);
    mu_f(s, why, sizeof why, "%u of 2 sets pass in their own contexts (ctx 1, ctx 2), submitted back to back %s, %u fault(s), %u unowned growth request(s)%s", ok_sets,
             agx_mu_order_is_sequential(&ord) ? "(A then B)" : "(order broken)", faults, unowned, a->recover ? ", recovery for A while B may be in flight (lines `recover:` above)" : "");
    mu_say(s, AGX_MU_A, all_ok ? AGX_MU_PASS : AGX_MU_FAIL, why);
    return ksm_end(s, all_ok);
}

/* test b: a render job and a compute job in flight together */
static int mu_b(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    struct agx_mu_boot b = {.perf_tables = s->in.perf_n != 0, .dvfs_caps = s->in.dvfs_caps, .dvfs_nolimit = s->in.dvfs_nolimit, .dvfs_lim1_off = s->in.dvfs_lim1_off, .dvfs_fixcaps = s->in.dvfs_fixcaps,
                            .dvfs_perf_pct = s->in.dvfs_perf_pct, .dvfs_util = s->in.dvfs_util, .kern_built = agx_ktab_any(a->kern) != NULL, .gen_layout = s->g.ksm.gen_layout, .dm_done = s->g.dm_done};
    char miss[600], why[260];
    unsigned nmiss, t, f0, unowned = 0;
    uint32_t value;
    struct agx_ktab_res r;
    agx_status st;
    int rv = 1;
    _Bool rdone, cdone, ok;
    uint8_t skip_saved[2];
    struct mu_snap snap0, now;

    if (!s->g.rnd.allocated || !s->g.rnd.queues || !s->g.rnd.rpl.on || rnd_stage_is_stale(s)) {
        mu_say(s, AGX_MU_B, AGX_MU_REFUSED, "needs the render sequence first (`agxfw render 3; render 11 <id>; render 9 1`) with a current stage; nothing touched");
        return 1;
    }
    nmiss = agx_mu_missing_for_compute(&b, miss, sizeof miss);
    if (nmiss != 0) {
        LOG(s, "agxfw multi b: this boot lacks %u thing(s) that a compute job needs: %s\n", nmiss, miss);
        mu_say(s, AGX_MU_B, AGX_MU_REFUSED, "a render boot (word 1614) lacks the compute boot word's setup (list above); nothing touched");
        return 1;
    }
    if (dvfs_guard(s) != AGX_DVFS_OK) {
        mu_say(s, AGX_MU_B, AGX_MU_REFUSED, "the kern DVFS guard refused the compute job (line above); nothing kicked");
        return 1;
    }
    if (!s->g.ksm.hw && (st = agx_ksm_hw_config(&s->g.dev, &s->g.ksm)) != AGX_OK) {
        mu_say(s, AGX_MU_B, AGX_MU_FAIL, "agx_ksm_hw_config failed; nothing kicked");
        return 1;
    }
    s->rnd_which = 2;
    s->rnd_n++;
    value = 0x5a5a1000u + 2 * s->rnd_n;
    s->g.ksm.cl_ctx = 0;
    /* as rnd_run's stage C (force_run): both kick entries say "run" unless the operator set the skip knobs by hand; the override lasts for this job (hw f10-2: default 2 = skipped, stamps without drawing) */
    skip_saved[0] = s->g.rnd.cfg.set[AGX_RK_SKIP_TA];
    skip_saved[1] = s->g.rnd.cfg.set[AGX_RK_SKIP_3D];
    if (!skip_saved[0])
        (void)agx_rnd_cfg_set(&s->g.rnd.cfg, AGX_RK_SKIP_TA, 0);
    if (!skip_saved[1])
        (void)agx_rnd_cfg_set(&s->g.rnd.cfg, AGX_RK_SKIP_3D, 0);
    rnd_grow_job_begin(s, "multi b");
    st = agx_rnd_prepare(&s->g.dev, &s->g.ksm, &s->g.rnd, 2, value);
    (void)agx_gpu_next_stamp(&s->g); /* nop_v = 0x5a5a0001 + nops++ (core, S6) */
    if (st != AGX_OK) {
        s->g.rnd.cfg.set[AGX_RK_SKIP_TA] = skip_saved[0];
        s->g.rnd.cfg.set[AGX_RK_SKIP_3D] = skip_saved[1];
        mu_say(s, AGX_MU_B, AGX_MU_FAIL, "render prepare failed; nothing kicked");
        return 1;
    }
    f0 = s->g.fwr.faults;
    mu_snap_take(s, &s->g.rnd, 0, &snap0);
    mu_snap_log(s, "agxfw multi b: render", &s->g.rnd, value, &snap0, NULL);
    st = agx_rnd_kick(&s->g.dev, &s->g.rnd, 2, value); /* the render doorbells (queues TA, 3D), then at once the compute job (queue 0): nothing waits in between */
    if (st == AGX_OK)
        st = agx_ksm_ktab_send(&s->g.dev, &s->g.ksm, s->g.nop_v, a->kern);
    s->g.rnd.cfg.set[AGX_RK_SKIP_TA] = skip_saved[0];
    s->g.rnd.cfg.set[AGX_RK_SKIP_3D] = skip_saved[1];
    LOG(s, "agxfw multi b: render stamps wanted TA 0x%08x 3D 0x%08x, compute kernel %u stamp wanted 0x%08x: kick status %d\n", (unsigned)value, (unsigned)(value + 1), a->kern, (unsigned)s->g.nop_v, (int)st);
    for (t = 0; t < ms && st == AGX_OK && !s->os.fault && !s->g.dev.sapt_fatal && !(rnd_done(s) && agx_gpu_nop_done(&s->g)); t++) {
        uint32_t e = 0;

        (void)agx_gpu_poll_rtkit(&s->g, &e);
        if (s->g.rings)
            s->drained += agx_gpu_drain_both(&s->g);
        while (s->rnd_seen < s->g.fwr.memreqs) {
            s->rnd_seen++;
            rnd_event6(s);
        }
        agx_udelay(&s->os.os, 1000);
    }
    if (s->g.rings)
        s->drained += agx_gpu_drain_both(&s->g);
    rdone = rnd_done(s);
    cdone = agx_gpu_nop_done(&s->g);
    mu_snap_take(s, &s->g.rnd, 1, &now);
    mu_snap_log(s, "agxfw multi b: render", &s->g.rnd, value, &now, &snap0);
    rnd_grow_summary(s, &s->g.rnd, "multi b");
    if (s->g.rnd.gj_denied)
        rnd_grow_exhausted_norerun(s, "multi b", s->g.rnd.gj_req, s->g.rnd.gj_denied, rnd_grow_blocks_end(&s->g.rnd), rnd_knob_of(&s->g.rnd, AGX_RK_PM_BLOCKS));
    mu_skip_warn(s, "b", "render", &now);
    mu_ring_log(s, "b");
    (void)agx_ktab_check(a->kern, (const uint8_t *)ksm_w(s, AGX_KSM_B_OUT, 0), &r);
    if (rdone && s->rplf_x_ok)
        rv = rnd_tri_verdict(s);
    LOG(s, "agxfw multi b: %u ms: render stamps %s, compute stamp %s, compute output %u of %u words wrong %u stray, %u fault(s)\n", t, rdone ? "seen" : "NOT seen", cdone ? "seen" : "NOT seen",
        (unsigned)r.bad, (unsigned)agx_ktab_nout(agx_ktab_any(a->kern)), (unsigned)r.stray, (unsigned)(s->g.fwr.faults - f0));
    (void)unowned;
    ok = st == AGX_OK && rdone && cdone && r.bad == 0 && r.stray == 0 && rv == 0 && s->g.fwr.faults == f0;
    mu_f(s, why, sizeof why, "render %s, compute kernel %u %s, %u fault(s)", rdone ? (rv == 0 ? "pass" : "pixels differ or not judged") : "did not complete", a->kern,
             cdone ? (r.bad == 0 && r.stray == 0 ? "pass" : "output wrong") : "did not complete", (unsigned)(s->g.fwr.faults - f0));
    mu_say(s, AGX_MU_B, ok ? AGX_MU_PASS : AGX_MU_FAIL, why);
    return ksm_end(s, ok);
}

/* the leak check of one round of test c: the collector with the TTBAT address read now (the GPU is on), the pool words as the round saw them */
static void mu_leak_fill(struct agx_fwboot *s, struct agx_stop_leak *l, unsigned cycle, uint64_t mark, uint64_t before, int keep)
{
    uint32_t ttba = agx_rd32(&s->os.os, s->g.dev.gfx_base + AGX_MMU_UAT_TTBA_ROOT) & AGX_MMU_UAT_TTBA_ROOT_MASK;

    memset(l, 0, sizeof *l);
    leak_collect(s, l, ttba ? (uint64_t)ttba << AGX_MMU_UAT_TTBA_ROOT_SHIFT : 0, AGX_MU_NCTX);
    l->cycle = cycle;
    l->pool_used_before_reset = before;
    l->pool_used_after_reset = s->os.pool_used;
    l->pool_mark = mark;
    l->keep_mem = keep != 0;
}

/* test c: 8 contexts created, used once (a compute kernel in each), destroyed (SPTM remove sequence + CPU TLBI by ASID, then the pool rewound to before the first create unless the
 * arg says keep), repeated; one leak line per round, constant from round 1 on */
static int mu_c(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    struct agx_stop_leak first = {0}, cur, base;
    char why[240], line[400];
    unsigned round;

    if (!mu_preconditions(s, AGX_MU_C, 0))
        return 1;
    for (unsigned i = 0; i < AGX_MU_NCTX; i++)
        if (s->g.uctx[i].ready) {
            mu_say(s, AGX_MU_C, AGX_MU_REFUSED, "contexts 1..8 must not exist yet (an earlier `nop 0x10000000 | id` or test a made some): boot again; nothing touched");
            return 1;
        }
    if (agx_ktab_any(a->kern) == NULL) {
        mu_say(s, AGX_MU_C, AGX_MU_REFUSED, "the kernel is not in the image's table (AGX_KTAB_WIN); nothing touched");
        return 1;
    }
    mu_leak_fill(s, &base, 0, 0, 0, 0); /* the shared-L2 and extent counts before the first round: a round must give them back */
    for (round = 1; round <= a->rounds; round++) {
        const uint64_t mark = agx_os_el2_pool_mark(&s->os);
        uint64_t before;
        unsigned id;

        for (id = 1; id <= AGX_MU_NCTX; id++) /* create: invalidate mode 6 = replace a stale record (round 2 on) + CPU TLBI by ASID */
            if (agx_fwboot_ctxcfg(s, id | (1u << 12) | (6u << 8)) != 0) {
                mu_f(s, why, sizeof why, "round %u: context %u could not be created (see above); the contexts made so far are left as they are", round, id);
                mu_say(s, AGX_MU_C, AGX_MU_FAIL, why);
                return 1;
            }
        for (id = 1; id <= AGX_MU_NCTX; id++) { /* used once each */
            s->g.ctx_sel = id;
            if (agx_fwboot_kern(s, a->kern, 1, ms) != 0 || s->kern_ran != 1 || s->kern_pass != 1) {
                s->g.ctx_sel = 0;
                mu_f(s, why, sizeof why, "round %u: the kernel %u in context %u did not pass (ran %u pass %u; lines above); contexts are left as they are", round, a->kern, id, (unsigned)s->kern_ran,
                         (unsigned)s->kern_pass);
                mu_say(s, AGX_MU_C, AGX_MU_FAIL, why);
                return 1;
            }
        }
        s->g.ctx_sel = 0;
        before = s->os.pool_used;
        for (id = AGX_MU_NCTX; id >= 1; id--) { /* destroy, newest first (the pool is a bump pointer) */
            agx_status st = agx_gpu_ctx_remove(&s->g, id); /* core (U1): record removed + CPU TLBI by ASID, the context's state cleared */

            if (st != AGX_OK) {
                mu_f(s, why, sizeof why, "round %u: removing the record of context %u failed (status %d); nothing freed", round, id, (int)st);
                mu_say(s, AGX_MU_C, AGX_MU_FAIL, why);
                return 1;
            }
        }
        if (!a->keep_mem && agx_os_el2_pool_rewind(&s->os, (size_t)mark) != 0) {
            mu_f(s, why, sizeof why, "round %u: the pool cannot be rewound to the mark 0x%llx (it is above the bump pointer)", round, (unsigned long long)mark);
            mu_say(s, AGX_MU_C, AGX_MU_FAIL, why);
            return 1;
        }
        mu_leak_fill(s, &cur, round, mark, before, a->keep_mem);
        cur.mm_extents_before = base.mm_extents;
        cur.shl2_before = base.shl2_ours;
        (void)agx_leak_line(line, sizeof line, s->os.io->vfmt, "agxfw multi destroy: ", &cur);
        LOG(s, "%s\n", line);
        if (!agx_leak_clean(&cur)) {
            mu_f(s, why, sizeof why, "round %u: leak check LEAK (pool, valid records, shared-L2 or extents)", round);
            mu_say(s, AGX_MU_C, AGX_MU_FAIL, why);
            return 1;
        }
        if (round == 1)
            first = cur;
        else if (!a->keep_mem && !agx_leak_same(&first, &cur)) {
            mu_f(s, why, sizeof why, "round %u: the leak line differs from round 1 (a round leaks something the first did not)", round);
            mu_say(s, AGX_MU_C, AGX_MU_FAIL, why);
            return 1;
        }
    }
    mu_f(s, why, sizeof why, "%u round(s) x %u contexts created, used once (kernel %u), destroyed; leak line %s over the rounds", a->rounds, AGX_MU_NCTX, a->kern,
             a->keep_mem ? "grows by request (memory kept)" : "constant");
    mu_say(s, AGX_MU_C, AGX_MU_PASS, why);
    return 0;
}

/* test d: a context destroyed (record removed, CPU TLBI) while its job is in flight. The outcome is UNKNOWN: this only records it. Built only with AGX_MULTI_DESTROY_INFLIGHT=1. */
#if AGX_MULTI_DESTROY_INFLIGHT
static int mu_d(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    char why[260];
    uint32_t f0, t, ev = 0;
    struct agx_ktab_res r;
    agx_status st, rm;
    const char *outcome;
    _Bool completed, faulted, control_ok = 0, ok;

    if (!mu_preconditions(s, AGX_MU_D, 0))
        return 1;
    if (s->g.uctx[0].ready || agx_ktab_any(a->kern) == NULL) {
        mu_say(s, AGX_MU_D, AGX_MU_REFUSED, "context 1 must not exist yet and the kernel must be in the table; nothing touched");
        return 1;
    }
    if (dvfs_guard(s) != AGX_DVFS_OK) {
        mu_say(s, AGX_MU_D, AGX_MU_REFUSED, "the kern DVFS guard refused the job (line above); nothing kicked");
        return 1;
    }
    if (agx_fwboot_ctxcfg(s, 1u | (1u << 12)) != 0)
        return 1;
    if (!s->g.ksm.hw && agx_ksm_hw_config(&s->g.dev, &s->g.ksm) != AGX_OK) {
        mu_say(s, AGX_MU_D, AGX_MU_FAIL, "agx_ksm_hw_config failed; nothing kicked");
        return 1;
    }
    (void)agx_gpu_next_stamp(&s->g); /* nop_v = 0x5a5a0001 + nops++ (core, S6) */
    s->g.ksm.cl_ctx = 1;
    agx_ksm_uctx_exchange_out(&s->g.ksm, &s->g.uctx[0]);
    f0 = s->g.fwr.faults;
    st = agx_ksm_ktab_send(&s->g.dev, &s->g.ksm, s->g.nop_v, a->kern);
    agx_udelay(&s->os.os, a->delay_us);
    rm = agx_uat_ctx_remove(&s->g.dev, &s->g.uctx[0].uat, 1, AGX_UAT_INV_CPU, 0, s->os.os.tlbi_asid); /* the record goes while the job runs; the tables are NOT freed */
    LOG(s, "agxfw multi d: kernel %u sent in ctx 1 (status %d), %u us later the record was removed + CPU TLBI by ASID (status %d); was the stamp already there: %s\n", a->kern, (int)st, a->delay_us, (int)rm,
        agx_gpu_nop_done(&s->g) ? "yes (the job had finished before the remove: raise the delay or pick a longer kernel)" : "no");
    t = pump(s, ms, agx_gpu_nop_done, &ev);
    completed = agx_gpu_nop_done(&s->g);
    faulted = s->g.fwr.faults != f0;
    (void)agx_ktab_check(a->kern, (const uint8_t *)ksm_w(s, AGX_KSM_B_OUT, 0), &r);
    agx_ksm_uctx_exchange_out(&s->g.ksm, &s->g.uctx[0]);
    s->g.ksm.cl_ctx = 0;
    outcome = completed && !faulted ? (r.bad == 0 && r.stray == 0 ? "E1: the job completed with the right output (the translation was already cached or the record is read only at a context switch)"
                                                                 : "E1b: the job completed with a wrong or empty output")
              : faulted ? "E2: a type-4 fault event arrived (does the fault line of `agxfw stat` name ctx 1?)"
                        : "E3: no completion and no fault within the timeout (hang)";
    LOG(s, "agxfw multi d: after %u ms: %s; output %u words wrong %u stray; type-4 %u\n", t, outcome, (unsigned)r.bad, (unsigned)r.stray, (unsigned)(s->g.fwr.faults - f0));
    if (!completed || faulted) {
        const int rc = agx_fwboot_recover(s, 2, 3000);

        LOG(s, "agxfw multi d: recovery after the experiment: %s\n", rc == 0 ? "handshake complete" : "NOT complete (E4: the firmware does not come back; a reboot is needed)");
    }
    s->g.ctx_sel = 0;
    (void)agx_fwboot_kern(s, a->kern, 1, ms); /* the control: the same kernel in context 0 */
    control_ok = s->kern_ran == 1 && s->kern_pass == 1;
    LOG(s, "agxfw multi d: control kernel %u in context 0: %s\n", a->kern, control_ok ? "PASS (the GPU is usable after the experiment)" : "FAILED (the GPU is not usable after the experiment)");
    ok = (completed || faulted) && control_ok && st == AGX_OK && rm == AGX_OK;
    mu_f(s, why, sizeof why, "%s; control %s", outcome, control_ok ? "passes" : "fails");
    mu_say(s, AGX_MU_D, ok ? AGX_MU_PASS : AGX_MU_FAIL, why);
    return ok ? 0 : 1;
}
#else
static int mu_d(struct agx_fwboot *s, const struct agx_mu_arg *a, uint32_t ms)
{
    (void)a;
    (void)ms;
    mu_say(s, AGX_MU_D, AGX_MU_REFUSED, "destroying a context while its job is in flight is an experiment the hardware run must ask for: built only with AGX_MULTI_DESTROY_INFLIGHT=1; nothing touched");
    return 1;
}
#endif

/* ---- U3 of the third driver-night list: the bridge container in a USER context (`agxfw render 23`, built with AGX_MULTI=1) ----
 * `agxfw render 20` (argument 0) submits the loaded bridge container's ABI blob through the instance of context 0 (render 3 / render 9 1: rnd_submit, unchanged). `agxfw render 23 <arg>` does
 * the same in a user context, through the instance agx_gpu_rctx_create makes and agx_gpu_submit_render_ctx runs: arg bits 7:0 = the user context (1 .. AGX_GPU_UCTX_N; 0 for a destroy), bits 15:8 = the
 * slot (0 or 1: window, queue pair, HW-buffer ID; context k + 1 for slot k is the proven pairing, any other is allowed), bits 23:16 = 0 submit / 1 destroy / 4 submit with the OPERATOR's heap knobs (PM_BLOCKS,
 * PM_EXPOSE, GROW, TA_PMFLAG typed with `render 0x3001 n`, `0x3201`, `0x0d01`, `0x3a01` before the instance is made; unset = the monitor's defaults, a heavy set then partial-renders; it differs from 0 only when the slot is
 * created by this command: an existing instance keeps its heap), everything else must be 0.
 * Submit: the loaded container (`render 11 <id>`, ids 500..507) is staged in the slot's context (the same `render 9` code on the swapped-in instance: segments, relocations, the gate-12
 * pre-pass images) unless that slot already holds it, the instance is created first when the slot is empty, then the container's ABI blob goes through agx_gpu_submit_render_ctx.
 * `agxfw render 12 <slot + 1>` judges the target in that instance's staging (plain `render 12` judges the context-0 instance as before). The single instance (render 3 / 9 / 6) is not touched:
 * its staged id (s->rplf_staged), knobs and replay block stay as they were. Destroy: agx_gpu_rctx_destroy (the context's record removed + CPU TLBI; buffers and channels stay: the firmware is live). */
static int rnd_bridge_ctx(struct agx_fwboot *s, uint64_t arg, uint32_t ms)
{
    const agx_submit_limits lim = {0, 1ull << 41, AGX_UMD_USC_EXEC_BASE, AGX_SUBMIT_MAX_PASSES, AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES), 0};
    static struct agx_rnd_cfg keep_cfg;
    static uint8_t keep_rec[sizeof s->g.rnd.rpl.rec];
    const unsigned ctx = (unsigned)(arg & 0xff), k = (unsigned)(arg >> 8 & 0xff), op = (unsigned)(arg >> 16 & 0xff);
    struct agx_mu_slot *m;
    struct agx_gpu_submit_res res;
    struct rec_part rp;
    struct agx_gpu_prec_hooks ph;
    uint32_t off = 0, alen = 0, mr0;
    agx_status st;

    if ((arg >> 24) != 0 || (op > 1 && op != 4) || (op != 1 && (ctx == 0 || ctx > AGX_GPU_UCTX_N)) || (op == 1 && ctx != 0) || k >= 2) {
        LOG(s, "agxfw render 23: refused: argument 0x%llx is not <user context 1..%u> | slot 0..1 << 8 (submit) or slot << 8 | 1 << 16 (destroy, context bits 0); context 0 is `agxfw render 20`; nothing touched\n", (unsigned long long)arg,
            (unsigned)AGX_GPU_UCTX_N);
        return 1;
    }
    m = &mu_slots[k];
    if (op == 1) {
        if (!m->rc.ready) {
            LOG(s, "agxfw render 23: refused: slot %u holds no render instance (made by a `render 23` submit or test a); nothing touched\n", k);
            return 1;
        }
        st = agx_gpu_rctx_destroy(&s->g, &m->rc);
        LOG(s, "agxfw render 23: destroy slot %u (ctx %u): status %d%s\n", k, m->rc.ctx, (int)st,
            st == AGX_OK ? " (parked: record removed + CPU TLBI by ASID, user mappings removed, target / stream / heap memory zeroed; the buffers and the two render channels are kept for the next owner of this slot: `render 23 <ctx> | slot << 8` writes the record again; AGX UNRESOLVED(render-channel-release))"
                         : st == AGX_EAGAIN ? " (its last job has not stamped yet; nothing changed)" : st == AGX_EUNRESOLVED ? " (no CPU TLBI by ASID hook: nothing changed)" : "");
        if (st == AGX_OK)
            m->ready = 0;
        return st == AGX_OK ? 0 : 1;
    }
    if (s->rplf_len == 0 || s->rplf_buf == NULL) {
        LOG(s, "agxfw render 23: refused: no container is loaded (`agxfw render 11 <id>`, ids %u..: the bridge sets)\n", (unsigned)AGX_RPLF_ID3);
        return 1;
    }
    if (agx_rplf_abi(s->rplf_buf, (size_t)s->rplf_len, &off, &alen) != 0) {
        LOG(s, "agxfw render 23: refused: the loaded container (id %u) is not a submission set (header flag bit 0 clear, or the ABI blob is not inside the file)\n", (unsigned)s->rplf_id);
        return 1;
    }
    if (!s->g.dm_done || !s->g.ksm.gpu_r6 || !s->g.ksm.gen_layout || !s->g.ksm.b[AGX_KSM_B_STAMP].va) {
        LOG(s, "agxfw render 23: refused: needs a boot with the generated layout and the range-6 buffers (agxfw boot 1614: bits 64 and 2), a completed `agxfw dmring 2` and the stamp buffer; nothing touched\n");
        return 1;
    }
    if (!m->rc.ready) {
        if (mu_slot_create(s, k, ctx, ms, op == 4 ? 2u : 1u) != 0 || !m->rc.ready) {
            LOG(s, "agxfw render 23: refused: the render instance of slot %u (ctx %u) could not be made (see the lines above); nothing was submitted\n", k, ctx);
            return 1;
        }
    } else if (m->rc.ctx != ctx) {
        LOG(s, "agxfw render 23: refused: slot %u belongs to context %u, not %u (a context is not rebound while the firmware is live)\n", k, m->rc.ctx, ctx);
        return 1;
    }
    if (!m->rc.rnd.rpl.on || m->rplf_staged != s->rplf_id) { /* stage the loaded container in the slot's context: the code of `render 9 1` on the swapped-in instance, the single instance's staged id kept */
        const uint32_t staged0 = s->rplf_staged;
        int rc;

        agx_gpu_rctx_enter(&s->g, &m->rc);
        rc = rnd_replay(s, 1);
        agx_gpu_rctx_leave(&s->g, &m->rc);
        if (rc == 0)
            m->rplf_staged = s->rplf_staged;
        s->rplf_staged = staged0;
        if (rc != 0 || !m->rc.rnd.rpl.on) {
            LOG(s, "agxfw render 23: refused: the container (id %u) could not be staged in context %u (see the lines above); nothing was submitted\n", (unsigned)s->rplf_id, ctx);
            return 1;
        }
    }
    /* F6 of review 2, as in rnd_submit: the knobs and the user block of the instance's replay state are what `render 9` staged: save and restore around the call */
    keep_cfg = m->rc.rnd.cfg;
    memcpy(keep_rec, m->rc.rnd.rpl.rec, sizeof keep_rec);
    m->rc.rnd.job_n = s->rnd_n; /* the stamps continue the monitor's job numbers */
    mr0 = s->g.fwr.memreqs;
    rec_part_hooks(s, "agxfw render 23", NULL, &rp, &ph); /* as in rnd_submit: a recovery after a partial render prints as the monitor's own (device-wide, whatever the context) */
    s->g.prec_obs = &ph;
    st = agx_gpu_submit_render_ctx(&s->g, &m->rc, (const uint8_t *)s->rplf_buf + off, alen, &lim, ms, &res);
    s->g.prec_obs = NULL;
    m->rc.rnd.cfg = keep_cfg;
    memcpy(m->rc.rnd.rpl.rec, keep_rec, sizeof keep_rec);
    s->rnd_n = m->rc.rnd.job_n;
    s->rnd_seen = s->g.fwr.memreqs; /* the type-6 events of this path were answered in it */
    s->rnd_which = 2;
    LOG(s, "agxfw render 23: submission of container id %u in ctx %u (slot %u): %u bytes of blob: status %d, %u of %u pass(es) done%s; %u ms, %u new type-4; blob verdict %d (%s); partial indicators S2+0x54 %x S1+0x70 %x%s\n",
        (unsigned)s->rplf_id, m->rc.ctx, k, (unsigned)alen, (int)st, res.passes_done, res.passes, res.why == AGX_SUBMIT_WHY_NONE ? "" : " (stopped)", (unsigned)res.job.steps, (unsigned)res.job.new_faults,
        (int)res.vstatus, agx_submit_status_str(res.vstatus), (unsigned)res.s2_54, (unsigned)res.s1_70, res.latched_now ? ", LATCHED: later submissions are refused" : "");
    if (s->g.fwr.memreqs != mr0)
        LOG(s, "agxfw render 23: heap growth requests during the submission: %u (answered by the core's service, one block each; PM blocks listed at the end of the job: %u)\n", (unsigned)(s->g.fwr.memreqs - mr0),
            (unsigned)m->rc.rnd.exposed);
    if (res.grow_refused && res.grow_rerun) /* the core re-ran the pass with growth OFF after the recovery (merge of a feature branch: their fallback re-run, the task notes) */
        LOG(s, "agxfw render 23: rerun after refused growth: a heap growth request found no block left (the target contents of that run were invalid), the pass ran once more with growth OFF%s: status %d, reason %d%s\n",
            res.grow_fallback_now ? " (this instance runs the next submissions with growth OFF too)" : "", (int)st, (int)res.why, res.latched_now ? "; LATCHED" : "");
    else if (res.grow_refused)
        LOG(s, "agxfw render 23: growth refused: the target contents are invalid (a heap growth request found no block left; error status %d, reason %d%s%s)\n", (int)st, (int)res.why,
            res.grow_fallback_now ? "; this instance runs the next submissions with growth OFF" : "", res.latched_now ? "; LATCHED, no level-1 recovery covered it" : "");
    if (res.recoveries != 0)
        LOG(s, "agxfw render 23: partial renders: %u, recovered (%u level-1 recovery(ies) in this submission, %u in this boot); the next job is accepted\n", (unsigned)res.partial_renders, res.recoveries,
            (unsigned)s->g.partial_rec_n);
    return ksm_end(s, st == AGX_OK);
}

/* `agxfw render 12 <slot + 1>`: the verdict on the target staged in that slot's instance (the loaded expectation, the slot's staged id) */
static int rnd_judge_ctx(struct agx_fwboot *s, uint64_t arg)
{
    struct agx_mu_slot *m;
    uint32_t staged0;
    int rc;

    if (arg > 2 || !mu_slots[arg - 1].rc.ready) {
        LOG(s, "agxfw render 12: refused: argument %llu names no render instance (1 = slot 0, 2 = slot 1, made by `agxfw render 23` or test a); plain `render 12` judges the context-0 instance\n", (unsigned long long)arg);
        return 1;
    }
    m = &mu_slots[arg - 1];
    if (m->rplf_x_ok) { /* a slot of `render 20` test a holds its own container and expectation (mu_slot_setup): judged as test a judges it */
        mu_swap(s, m);
        rc = rnd_tri_verdict(s);
        mu_swap(s, m);
        return rc;
    }
    staged0 = s->rplf_staged;
    s->rplf_staged = m->rplf_staged;
    agx_gpu_rctx_enter(&s->g, &m->rc);
    rc = rnd_tri_verdict(s);
    agx_gpu_rctx_leave(&s->g, &m->rc);
    s->rplf_staged = staged0;
    return rc;
}

static int rnd_multi(struct agx_fwboot *s, uint64_t arg, uint32_t ms)
{
    struct agx_mu_arg a;

    agx_mu_arg_decode(arg, &a);
    switch (a.test) {
    case AGX_MU_A:
        return mu_a(s, &a, ms);
    case AGX_MU_B:
        return mu_b(s, &a, ms);
    case AGX_MU_C:
        return mu_c(s, &a, ms);
    case AGX_MU_D:
        return mu_d(s, &a, ms);
    case AGX_MU_E:
        return mu_e(s, &a, ms);
    default:
        mu_say(s, 0, AGX_MU_REFUSED, "unknown test (1 = a, 2 = b, 3 = c, 4 = d, 5 = e); nothing touched");
        return 1;
    }
}
#endif /* AGX_MULTI */

int agx_fwboot_render(struct agx_fwboot *s, uint32_t ctl, uint64_t arg, uint32_t ms)
{
    const unsigned act = ctl & 0xff; /* bits 7..0 (the triangle branch used 4: 0..15; the fbc family 16..18); knob ids / buffer B stay ctl >> 8 */
    unsigned id = rnd_knob_id(s, ctl);
    agx_status st;

    if (s == NULL || !s->g.ready || !s->g.ksm_on)
        return -1;
    switch (act) {
    case 0:
        LOG(s, "agxfw render: allocated %u queues %u hw %u/%u runs %u ts %llu/%llu\n", (unsigned)s->g.rnd.allocated, (unsigned)s->g.rnd.queues, (unsigned)s->g.rnd.hw[0],
            (unsigned)s->g.rnd.hw[1], (unsigned)s->rnd_n, (unsigned long long)s->g.rnd.ts[0], (unsigned long long)s->g.rnd.ts[1]);
        rnd_log_knobs(s, 0);
        return 0;
    case 8:
        rnd_log_knobs(s, 1);
        return 0;
    case 9:
        return rnd_replay(s, arg);
    case 10:
        return rnd_built_clear(s, arg);
    case 11:
        return rnd_load(s, arg);
    case 12: /* `agxfw render 12` = the verdict on the context-0 instance; `agxfw render 12 <slot + 1>` = on the instance of a user-context slot (U3, `render 23`) */
        return arg == 0 ? rnd_tri_verdict(s) : rnd_judge_ctx(s, arg);
    case 23: /* U3: the bridge container's ABI blob in a user context through its own render instance (rnd_bridge_ctx; AGX_MULTI=1) */
        return rnd_bridge_ctx(s, arg, ms);
    case 20: /* two commands share the number (merge of a development stream and a feature branch, both run on hardware with these forms):
              * `agxfw render 20` (argument 0) = the submission blob of the loaded bridge container through agx_gpu_submit_render (rnd_submit);
              * `agxfw render 20 <test | args << 8>` (test 1..4 in bits 7:0, never 0) = the several-contexts family of task F (rnd_multi, AGX_MULTI=1) */
        return arg == 0 ? rnd_submit(s, ms) : rnd_multi(s, arg, ms);
#if AGX_DIAG
    case 14: /* `agxfw render 0x<B>0e <len << 32 | off>`: hex of render buffer B (enum agx_rnd_buf) from off, len bytes (default 0x200, max 0x1000); only non-zero 32-byte lines */
        if (id == 0xff) /* `agxfw render 0xff0e <len << 32 | va - 0x10000000000>`: the replay segment holding that captured VA (len 0: summary per 4 KiB) */
            return rnd_seg_hex(s, 0x10000000000ull + (arg & 0xffffffffull), arg >> 32);
        if (!s->g.rnd.allocated || id >= AGX_RB_COUNT || !s->g.rnd.b[id].va) {
            LOG(s, "agxfw render hex: refused: nothing allocated or no buffer %u\n", id);
            return 1;
        }
        {
            uint64_t off = arg & 0xffffffffull, len = arg >> 32 ? arg >> 32 : 0x200, bytes = s->g.rnd.b[id].bytes;
            unsigned nz = 0;

            if (len > 0x1000)
                len = 0x1000;
            off &= ~0x1full;
            if (off >= bytes) {
                LOG(s, "agxfw render hex: refused: +%llx is past buffer %u (0x%llx bytes)\n", (unsigned long long)off, id, (unsigned long long)bytes);
                return 1;
            }
            if (off + len > bytes)
                len = bytes - off;
            agx_dcache_clean(&s->os.os, (const uint8_t *)s->g.rnd.b[id].va + off, (size_t)len);
            for (uint64_t r = 0; r + 32 <= len; r += 32) {
                const volatile uint8_t *w = (const volatile uint8_t *)s->g.rnd.b[id].va + off + r;
                uint32_t v[8], any = 0;

                for (unsigned k = 0; k < 8; k++)
                    any |= v[k] = rd32p(w + 4 * k);
                if (!any)
                    continue;
                nz++;
                LOG(s, "agxfw render hex %u +%05llx: %08x %08x %08x %08x %08x %08x %08x %08x\n", id, (unsigned long long)(off + r), (unsigned)v[0], (unsigned)v[1], (unsigned)v[2],
                    (unsigned)v[3], (unsigned)v[4], (unsigned)v[5], (unsigned)v[6], (unsigned)v[7]);
            }
            LOG(s, "agxfw render hex %u (gpu 0x%llx) +%llx len 0x%llx: %u non-zero line(s)\n", id, (unsigned long long)(s->g.rnd.b[id].gpu + off), (unsigned long long)off,
                (unsigned long long)len, nz);
        }
        return 0;
    case 15: /* `agxfw render 0x<B>0f <value << 32 | off>`: write one u32 into render buffer B at off (between a TA-only and a 3D-only stage: which TA output does the 3D follow?) */
        if (!s->g.rnd.allocated || id >= AGX_RB_COUNT || !s->g.rnd.b[id].va || (arg & 3) || (arg & 0xffffffffull) + 4 > s->g.rnd.b[id].bytes) {
            LOG(s, "agxfw render poke: refused: nothing allocated, no buffer %u, or +%llx unaligned / past the end\n", id, (unsigned long long)(arg & 0xffffffffull));
            return 1;
        }
        {
            volatile uint32_t *w = (volatile uint32_t *)((uint8_t *)s->g.rnd.b[id].va + (arg & 0xffffffffull));
            uint32_t old = *w;

            *w = (uint32_t)(arg >> 32);
            agx_dcache_clean(&s->os.os, (const void *)w, 4);
            LOG(s, "agxfw render poke %u +%llx (gpu 0x%llx): %08x -> %08x\n", id, (unsigned long long)(arg & 0xffffffffull),
                (unsigned long long)(s->g.rnd.b[id].gpu + (arg & 0xffffffffull)), (unsigned)old, (unsigned)*w);
        }
        return 0;
#else
    case 14: /* hex dump / segment read-out and poke of the render buffers: diagnostics, built only with AGX_DIAG=1 */
    case 15:
        LOG(s, "agxfw render %u: a diagnostic (buffer hex dump / poke), built only with AGX_DIAG=1; nothing touched\n", act);
        return 1;
#endif
#if AGX_DIAG
    case 19: /* `agxfw render 19 <N>`: time the staged TA + 3D pass N times (default 8, max 64), trace-free polling, one summary after the last repeat (rnd_bench) */
        return rnd_bench(s, arg, ms);
#else
    case 19:
        LOG(s, "agxfw render 19: the render pass timing is a diagnostic, built only with AGX_DIAG=1; nothing touched\n");
        return 1;
#endif
#if AGX_RND_REBIND
    case 21: /* `agxfw render 21 <op>`: log / repeat the once-only render setup between two jobs (AGX_RND_REBIND=1; the task notes) */
        return rnd_rebind(s, arg, ms);
#else
    case 21:
        LOG(s, "agxfw render 21: refused: the once-only setup repeat experiments are built only with AGX_RND_REBIND=1 (default 0); nothing touched\n");
        return 1;
#endif
    case 22: /* `agxfw render 22 <0|1|2>`: recover level 1 by the monitor after every render job with partial renders (rnd_rec_partial). DEFAULT ON, quiet
              * (hardware x1 / x1b / x1c / n5: the only known cure; 1.9 ms). 0 = off, 1 = on with the recovery's own lines muted, 2 = on with them printed */
        if (arg > 2) {
            LOG(s, "agxfw render 22: refused: the argument is 0 (off), 1 (on, quiet: the default) or 2 (on, with the recovery's own lines); nothing changed\n");
            return 1;
        }
        s->rnd_rec_partial = (uint32_t)arg + 1;
        LOG(s, "agxfw render 22: recovery level 1 after a render job with partial renders: %s (%u run so far)\n", arg == 0 ? "off" : arg == 1 ? "ON, quiet" : "ON, with its lines",
            (unsigned)s->rnd_rec_partial_n);
        return 0;
    case 25: /* `agxfw render 25 <0|1>` (their `render 23 <0|1>`: merge of a feature branch, 23 is the bridge in a user context, rnd_bridge_ctx): the heap-growth service as the default of every render path. 1 = ON (the default: PM_EXPOSE 4, TA_PMFLAG 1, GROW 1, PM_BLOCKS = the
              * most the pool holds, up to 128), 0 = the old behaviour (no gate, no reply, 4 blocks, partial renders and the recovery). Knobs set by hand win over both. Before `render 3`
              * it also decides the heap size; after it only the gate / reply / exposed blocks (the heap stays allocated, the unused blocks are not listed). */
        if (arg > 1) {
            LOG(s, "agxfw render 25: refused: the argument is 1 (growth service ON: the default) or 0 (OFF: the old behaviour); nothing changed\n");
            return 1;
        }
        s->rnd_grow_mode = arg ? 2 : 1;
        LOG(s, "agxfw render 25: heap-growth service %s%s\n", arg ? "ON" : "OFF (the old behaviour)", s->g.rnd.allocated ? " (the heap is already allocated: its size does not change)" : "");
        rnd_grow_prepare(s, &s->g.rnd, 1, s->g.rnd.win6 ? AGX_RND_S6_STRIDE : 0, "render 25", 1);
        return 0;
    case 24: /* `agxfw render 24 <0|1>`: the fallback re-run of a `render 4/5/6` job that exhausted the tiler heap (a refused growth request): 1 = ON (the default), 0 = off (that job's picture is wrong
              * and says so; the task notes) */
        if (arg > 1) {
            LOG(s, "agxfw render 24: refused: the argument is 1 (fallback re-run after heap exhaustion ON: the default) or 0 (OFF); nothing changed\n");
            return 1;
        }
        s->rnd_fb_mode = arg ? 0 : 1;
        LOG(s, "agxfw render 24: heap-exhaustion fallback re-run %s (%u started so far in this boot)\n", arg ? "ON" : "OFF", (unsigned)s->rnd_fb_n);
        return 0;
    case 13: /* unload the replay. An arena replay (mode 1 inside the arena windows, agx_render.h) unloads with nothing unmapped and `render 9` restages over it anyway;
              * a replay with its own buffer cannot be unloaded while the firmware is live (status 5, boot cf-1) */
        st = agx_rnd_replay_off(&s->g.dev, &s->g.mm, &s->g.rnd);
        LOG(s, "agxfw render 13: replay unload: status %d (the knobs the load set are back as before it; `agxfw render 2` resets all)\n", (int)st);
        return st == AGX_OK ? 0 : 1;
    case 1:
        st = agx_rnd_cfg_set(&s->g.rnd.cfg, id, arg);
        if (st == AGX_OK)
            agx_rnd_grow_hand(s->g.rnd.autos, id); /* a knob set by hand is the operator's from now on: the growth defaults give way (the whole group of four) */
        LOG(s, "agxfw render: knob %u %s := 0x%llx: %s\n", id, agx_rnd_knob_name(id), (unsigned long long)arg, st == AGX_OK ? "set" : "REFUSED (no such id)");
        return st == AGX_OK ? 0 : 1;
    case 2:
        agx_rnd_cfg_reset(&s->g.rnd.cfg);
        for (unsigned i = 0; i < AGX_RK_COUNT; i++)
            s->g.rnd.autos[i] = 0;
        LOG(s, "agxfw render: every knob back to its default (the growth defaults are applied again at the next `render 3` / job)\n");
        return 0;
    case 3:
        if (!s->g.dm_done || !s->g.ksm.gpu_r6) {
            LOG(s, "agxfw render: refused: needs a completed dmring and `agxfw boot` with the range-6 buffers (mode bit 2)\n");
            return 1;
        }
        if (!s->g.rnd.allocated) {
            rnd_grow_prepare(s, &s->g.rnd, 1, 0, "render 3", 1); /* the heap is allocated once: the policy chooses its size (PM_BLOCKS = the maximum) from the pool free now */
            st = agx_rnd_alloc(&s->g.dev, &s->g.mm, &s->g.ksm, &s->g.rnd);
            LOG(s, "agxfw render: alloc %d: 15 buffers, GPU range 6 from 0x%llx, queues TA %u 3D %u\n", (int)st, (unsigned long long)AGX_RND_R6_BASE,
                (unsigned)(s->g.rnd.cfg.set[AGX_RK_Q_TA] ? s->g.rnd.cfg.v[AGX_RK_Q_TA] : 1), (unsigned)(s->g.rnd.cfg.set[AGX_RK_Q_3D] ? s->g.rnd.cfg.v[AGX_RK_Q_3D] : 2));
            if (st != AGX_OK)
                return ksm_end(s, 0);
        }
        if (!s->g.rnd.queues) {
            uint32_t ev = 0, t;

            st = agx_gpu_render_queues(&s->g, ms, &ev, &s->drained, &t); /* S9: the send and the wait are core/agx_gpu.c */
#if AGX_MULTI
            if (s->g.rnd.queues) { /* the single instance's channels are registered now, after this many kicked jobs (agxfw multi share: lines) */
                s->mu_h.single_bound = s->mu_h.kicked;
                s->mu_h.single_bound_set = 1;
            }
#endif
            LOG(s, "agxfw render: channels (record 0xf, DM rings TA / 3D): status %d, %s after %u ms, %u gfx event(s)\n", (int)st, s->g.rnd.queues ? "COMPLETED" : "NOT completed", (unsigned)t,
                (unsigned)ev);
            return ksm_end(s, s->g.rnd.queues);
        }
        LOG(s, "agxfw render: already set up\n");
        return 0;
    case 4:
        return rnd_run(s, 1, 0, ms);
    case 5:
        return rnd_run(s, 2, 0, ms);
    case 6:
        return rnd_run(s, 2, 1, ms);
    case 7:
        if (!s->g.rnd.allocated) {
            LOG(s, "agxfw render: nothing allocated\n");
            return 1;
        }
        rnd_log_result(s, 2);
        {
            volatile uint32_t *ta = (volatile uint32_t *)s->g.rnd.b[AGX_RB_TA].va, *r3 = (volatile uint32_t *)s->g.rnd.b[AGX_RB_3D].va;

            LOG(s, "agxfw render: TA rec %08x %08x %08x %08x +0x20 %08x%08x +0x28 %08x%08x; 3D rec %08x %08x %08x %08x +0x20 %08x%08x\n", (unsigned)ta[0], (unsigned)ta[1],
                (unsigned)ta[2], (unsigned)ta[3], (unsigned)ta[9], (unsigned)ta[8], (unsigned)ta[11], (unsigned)ta[10], (unsigned)r3[0], (unsigned)r3[1], (unsigned)r3[2],
                (unsigned)r3[3], (unsigned)r3[9], (unsigned)r3[8]);
        }
        return 0;
#ifndef AGX_FBC_OFF
    case 16: /* image verdict / dumps */
    case 17: /* load the expected image <name>.rgba */
    case 18: /* pre-fill the target (agx_fbc_cmd.h) */
        return agx_fwboot_fbc(s, act - 16, arg);
#endif
    default:
        LOG(s, "agxfw render: unknown action %u (0 status, 1 set knob, 2 reset, 3 setup, 4 stage A, 5 stage B, 6 stage C, 7 dump, 8 list, 9 replay, 10 built clear, 11 load a container or set from the stick, 12 triangle verdict, 13 unmap the replay, 14 hex of a buffer, 15 poke a u32, 16 image verdict, 17 load the expected image, 18 pre-fill the target, 19 time the staged pass N times)\n", act);
        return 1;
    }
}

#else
int agx_fwboot_render(struct agx_fwboot *s, uint32_t ctl, uint64_t arg, uint32_t ms)
{
    (void)ctl;
    (void)arg;
    (void)ms;
    if (s != NULL)
        LOG(s, "agxfw render: not in this image (built with AGX_RENDER=0)\n");
    return 1;
}
#endif /* AGX_RENDER_OFF */

int agx_fwboot_dvfs(struct agx_fwboot *s, uint32_t op, uint32_t p)
{
    uint8_t *c, *pb;
    const volatile uint32_t *w1 = NULL, *w0 = NULL;
    uint32_t base, top, w, t0 = 0;
    uint64_t q, tc0, tc1;

    if (s == NULL || !s->g.ready || s->g.fw.res[AGX_FWRES_T1].va == NULL || s->g.fw.res[AGX_FWRES_CFG].va == NULL)
        return -1;
    base = s->g.fw.params.pwr.base_pstate ? s->g.fw.params.pwr.base_pstate : 1;
    top = s->g.fw.params.pwr.max_state ? s->g.fw.params.pwr.max_state : 13;
    if (top > 13)
        top = 13; /* host clamp: the highest state measured on hardware (speed-hw-report.md) */
    if (op == 9) { /* arm the force word for the next `agxfw kern` only (agx_dvfs_kick_check3) */
        s->dvfs_force = p;
        LOG(s, "agxfw dvfs force: %s for the next kern\n", p == AGX_DVFS_FORCE_WORD ? "ARMED" : "wrong word, not armed");
        return p == AGX_DVFS_FORCE_WORD ? 0 : 1;
    }
    if (op == 2) { /* read only: the tick clock twice 20 ms apart, the GFX1 state, and the dashboard request word GFX1 waits on */
        uint64_t a = dvfs_tick(s, "t0"), b;

        agx_udelay(&s->os.os, 20000);
        b = dvfs_tick(s, "t20");
        LOG(s, "agxfw dvfs tick: clock %llx -> %llx in 20 ms (%s)\n", (unsigned long long)a, (unsigned long long)b, a != b ? "TICKING" : "not moving");
        stat_reg(s, "dvfs_dash_req", s->g.dev.gfx_base + AGX_DVFS_G_DASH_REQ, 32);
        (void)gfx1_crash_line(s);
        return 0;
    }
#if !AGX_DIAG
    if (op == 10 || op == 12) {
        LOG(s, "agxfw dvfs: op %u (wake trace / utilisation sampler) is a diagnostic, built only with AGX_DIAG=1; nothing touched\n", (unsigned)op);
        return 1;
    }
#else
    if (op == 10) { /* every following kern traces PB+0x38 for p ms after its kick (1..200, 0 = off); read only */
        s->pwr_trace_ms = p > 200 ? 200 : p;
        LOG(s, "agxfw dvfs trace: %u ms after every kick (PB+0x38 from DRAM, 50 us steps)%s\n", (unsigned)s->pwr_trace_ms, p ? "" : ": off");
        if (p)
            pwr_readout(s, "armed");
        return 0;
    }
    if (op == 12) { /* read only: with `dvfs 10 ms`, sample the GFX1 <-> role 0 utilisation exchange during the job (wake-p13-report.md) */
        s->util_x = p != 0;
        LOG(s, "agxfw dvfs util-x: %s (needs dvfs 10; GPU registers read only while the GPU is on)\n", p ? "on" : "off");
        return 0;
    }
#endif
    if (op == 13) { /* the later-wake demand reset: 0 off, 1 short job after the park (default), 2 write PB+0xbd4 (experiment); other values leave it and print it */
        if (p < AGX_WAKE_RESET_NMODE)
            s->g.wr.mode = (uint8_t)p;
        LOG(s, "agxfw dvfs wake-reset: mode %u (%s), issued %u, demand PB+0xbd4 %u base PB+0xb94 %u\n", (unsigned)s->g.wr.mode,
            s->g.wr.mode == AGX_WAKE_RESET_JOB ? "short job" : s->g.wr.mode == AGX_WAKE_RESET_WORD ? "word write" : "off", (unsigned)s->g.wr.issued,
            (unsigned)agx_dvfs_get32(dvfs_pb(s), AGX_DVFS_PB_PERF_REQ), (unsigned)agx_dvfs_get32(dvfs_pb(s), AGX_DVFS_PB_PERF_BASE));
        return p < AGX_WAKE_RESET_NMODE || p == 0xffffffffu ? 0 : 1;
    }
    if (op == 11) { /* read only, DRAM only: on/off state, residency s0 (off), idle-off timer, config words */
        pwr_readout(s, "now");
        util_readout(s, "now");
        (void)gfx1_crash_line(s);
        return 0;
    }
    if (op == 1) {
        c = dvfs_cfg(s);
        w = agx_dvfs_set_cap(c, p, base, top);
        agx_dcache_clean(&s->os.os, c, 0x100);
        LOG(s, "agxfw dvfs cap: asked %u, wrote cfg+0x9c = %u (state %u, clamp %u..%u); GFX1 reads it every sample tick\n", (unsigned)p,
            (unsigned)(w * 100), (unsigned)w, (unsigned)base, (unsigned)top);
    } else if (op != 0) {
        LOG(s, "agxfw dvfs: op %u unknown (0 read-out, 1 run-time cap, 2 tick + dashboard read-out, 9 force word, 10 ms per-job state trace, 11 power read-out, 12 util-x, 13 wake-reset mode), nothing touched\n", (unsigned)op);
        return 1;
    }
    if (s->g.fw1.dev.asc_started) {
        w1 = (const volatile uint32_t *)stat_map(s, "fw1-data", FW1_PA(0x100000), 0x4000);
        w0 = (const volatile uint32_t *)stat_map(s, "fw1-data", FW1_PA(0xff000), 0x1000);
    }
#define F1W(va) ((unsigned)((va) >= 0x100000u ? w1[((va) - 0x100000u) / 4] : w0[((va) - 0xff000u) / 4]))
    if (w1 != NULL && w0 != NULL)
        t0 = F1W(AGX_DVFS_F1_TICK);
    tc0 = dvfs_tick(s, "before");
    agx_udelay(&s->os.os, 20000); /* 20 ms: the tick rate (2.4 ticks at 8.3 ms per window; continuous ticking shows as many more) */
    pb = dvfs_pb(s);
    c = dvfs_cfg(s);
    q = agx_dvfs_get32(pb, AGX_DVFS_PB_QUANTUM) | (uint64_t)agx_dvfs_get32(pb, AGX_DVFS_PB_QUANTUM + 4) << 32;
    LOG(s, "agxfw dvfs pb: mode %u state %u/%u idx %u cur %u limiter %u target %u target2 %u afr_cur %u on_state %u afr_req %u perf_req %u window_aic %x quantum %llx\n",
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_MODE), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_STATE0), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_STATE1),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_STATE_IDX), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_CUR), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_LIMITER),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_TARGET), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_TARGET2), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_AFR_CUR),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_ON_STATE), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_AFR_REQ), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_PERF_REQ),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_WINDOW_AIC), (unsigned long long)q);
    LOG(s, "agxfw dvfs caps: avgpwr %u fastdie %u ppm %u c4 %u cc %u cf %u floor %u floor_fix %u duty %u min %u\n",
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_CAP_AVGPWR), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_CAP_FASTDIE), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_CAP_PPM),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_CAP_4), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_CAP_C), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_CAP_F),
        (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FLOOR), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_FLOOR_FIX), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_DUTY),
        (unsigned)agx_dvfs_min_cap(pb, c));
    LOG(s, "agxfw dvfs cfg: cap %u pwrif %u aux %u lim0 %u lim1 %u\n", (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_CAP), (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_PWRIF),
        (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_PWRIF_AUX), (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_LIM0), (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_LIM1));
    LOG(s, "agxfw dvfs afr: lim1 %u afr_cur %u -> %s\n", (unsigned)agx_dvfs_get32(c, AGX_DVFS_CFG_LIM1), (unsigned)agx_dvfs_get32(pb, AGX_DVFS_PB_AFR_CUR),
        agx_dvfs_afr_crash_class(q, agx_dvfs_get32(c, AGX_DVFS_CFG_LIM0), agx_dvfs_get32(c, AGX_DVFS_CFG_LIM1), agx_dvfs_get32(pb, AGX_DVFS_PB_AFR_CUR))
            ? "CRASH CLASS: request 4 aborts GFX1 at F1:0x1a9c8 on the first sample (use boot +0x400000)" : "no AFR-limiter abort");
    (void)gfx1_crash_line(s);
    util_readout(s, "pb");
    if (w1 != NULL && w0 != NULL) {
        unsigned i = F1W(AGX_DVFS_F1_TICK) & 0x7f, r = AGX_DVFS_F1_RING + 16 * i;

        LOG(s, "agxfw dvfs f1: window %u sample %u quantum %x%08x pwrctl %u fixed %u afr_n %u afr_max %u\n", F1W(AGX_DVFS_F1_WINDOW), F1W(AGX_DVFS_F1_SAMPLE),
            F1W(AGX_DVFS_F1_QUANTUM + 4), F1W(AGX_DVFS_F1_QUANTUM), F1W(AGX_DVFS_F1_PWRCTL), F1W(AGX_DVFS_F1_FIXED), F1W(AGX_DVFS_F1_AFR_N), F1W(AGX_DVFS_F1_AFR_MAX));
        LOG(s, "agxfw dvfs f1 tick: index %u -> %u in 20 ms, rollover %u, due %x, quanta %u; ring[%u] demand %u cap %u w4 %x ids %x\n", (unsigned)t0, F1W(AGX_DVFS_F1_TICK),
            F1W(AGX_DVFS_F1_ROLL), F1W(AGX_DVFS_F1_DUE), F1W(AGX_DVFS_F1_QUANTA), i, F1W(r) & 0xffff, F1W(r) >> 16, F1W(r + 4), F1W(r + 8));
    } else {
        LOG(s, "agxfw dvfs f1: GFX1 data not readable (role 1 not started)\n");
    }
#undef F1W
    tc1 = dvfs_tick(s, "after");
    LOG(s, "agxfw dvfs tick: clock %llx -> %llx in 20 ms (%s); the f1 index above is GFX1-cached and may be stale\n", (unsigned long long)tc0,
        (unsigned long long)tc1, tc0 != tc1 ? "TICKING" : "not moving");
    LOG(s, "agxfw dvfs hw: perf_state %x afr %x%s; kick verdict %s\n", s->g.fw.params.pwr_idle_off ? 0u : (unsigned)agx_rd32(&s->os.os, s->g.dev.gfx_base + 0xd4c004),
        s->g.fw.params.pwr_idle_off ? 0u : (unsigned)agx_rd32(&s->os.os, s->g.dev.gfx_base + 0xd06160), s->g.fw.params.pwr_idle_off ? " (idle-off: not read)" : "",
        agx_dvfs_check3_name(agx_dvfs_kick_check5(q, agx_dvfs_min_cap(pb, c), agx_dvfs_get32(pb, AGX_DVFS_PB_MODE), agx_dvfs_get32(pb, AGX_DVFS_PB_TARGET),
                                                  agx_dvfs_tick_moved(tc0, tc1, q, 20000u * (agx_tick_hz(&s->os.os) / 1000000u)), s->dvfs_force, agx_dvfs_get32(c, AGX_DVFS_CFG_LIM1),
                                                  agx_dvfs_get32(c, AGX_DVFS_CFG_PWRMGT), agx_dvfs_get32(pb, AGX_DVFS_PB_CUR), agx_dvfs_get32(pb, AGX_DVFS_PB_DUTY))));
    return 0;
}

/* ---- Task E: `agxfw stop` ----
 * Order of the hardware steps (INVENTORY section E, changed in two places, both for C16 / C7): RX disarm, the optional RTKit messages, the two halts (role 1 first), and only
 * then fw_live is cleared and our tables come down in reverse of rows A/B: user context records, the ctx-0 record, render + replay buffers, RTKit endpoint buffers (BEFORE the
 * shared-L2 unlink, C7), the bring-up teardown (KSM, register window, firmware buffers, shared-L2 unlink-all, mm), and last the GPU power domains (full mode; nothing reads a
 * GPU-window register afterwards, C16: the leak check below reads DRAM only, the TTBAT address having been read before). Then the pool reset and the struct reset.
 * No register write in here that the tree does not already contain: the halt recipe is the comment of agx_regs.h:187-197, the
 * messages are rtkit.c:702-753's words, the power-off is agx_power_domains_off. */
#define STOP_IDLE_WAIT_US 20000u  /* bounded wait on IDLE_STATUS after the halt */
#define STOP_IDLE_STEP_US 100u
#ifndef STOP_ACK_WAIT_US
#define STOP_ACK_WAIT_US  50000u  /* per RTKit power-state ack */
#endif
#define STOP_ACK_WORDS    16u     /* words skipped while waiting for an ack */
#define STOP_SETTLE_US    10000u  /* Q10: after the halt, before the pool is cleaned and reset */
#define STOP_DRAIN_MAX    64u
#define STOP_NUCTX        AGX_FWBOOT_UCTX_N /* the user contexts 1..3 of `agxfw nop` (1..8 with AGX_MULTI; agx_fwboot_ctxcfg refuses more); iBoot owns the other records */

struct stop_ctx {
    uint64_t ttbat_pa;    /* iBoot's TTBAT page, read once before the power-off (C16) */
    unsigned warns;
    char what[200];       /* the FAILED text: what was read */
};

/* text through the EL2 host's own formatter (this file has no libc printf) */
static void fmt_to(struct agx_fwboot *s, char *dst, size_t cap, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void fmt_to(struct agx_fwboot *s, char *dst, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (dst == NULL || cap == 0)
        return;
    va_start(ap, fmt);
    if (s->os.io->vfmt(dst, cap, fmt, ap) < 0)
        dst[0] = 0;
    va_end(ap);
    dst[cap - 1] = 0;
}

#define STOP_FAIL(s, c, ...) (fmt_to((s), (c)->what, sizeof (c)->what, __VA_ARGS__), 1)

static _Bool stop_rings_busy(struct agx_fwboot *s)
{
    if (!s->g.ready)
        return 0;
    for (unsigned i = 0; i < AGX_CHAN_RINGS; i++) {
        const struct agx_chan_ring *r = &s->g.chans.ring[i];

        if (r->hdr == NULL)
            continue;
        agx_dcache_clean(&s->os.os, r->hdr, sizeof *r->hdr);
        if (r->hdr->read != r->hdr->write)
            return 1;
    }
    return 0;
}

static _Bool stop_parked(struct agx_fwboot *s)
{
    const uint8_t *pb;

    if (!s->g.ready || !s->g.fw.params.pwr_idle_off || s->g.fw.res[AGX_FWRES_T1].va == NULL)
        return 0;
    pb = (const uint8_t *)s->g.fw.res[AGX_FWRES_T1].va + s->g.fw.t1_off[AGX_FWINIT_T1_HW];
    agx_dcache_clean(&s->os.os, pb, 0x40);
    return agx_dvfs_get32(pb, AGX_DVFS_PB_CUR) == 0;
}

static _Bool stop_crash(struct agx_fwboot *s)
{
    const struct agx_rtkit_offer *o = &s->g.rtkit.crashlog_offer;
    struct agx_dvfs_crash cr;

    if (o->seen) {
        const uint8_t *p = agx_os_el2_map_phys(&s->os.os, o->addr, CL_BYTES);

        if (p != NULL && agx_crash_word(p, CL_BYTES, 0) == AGX_CRASH_CLHE)
            return 1;
    }
    return gfx1_crash(s, &cr) == 1;
}

#if AGX_STOP_ASC_HALT
/* the outbox of a halted ASC, read empty (C11: no stale firmware word reaches the next RTKit handshake) */
static unsigned stop_drain(agx_dev *d)
{
    uint64_t m0, m1;
    unsigned n = 0;

    while (n < STOP_DRAIN_MAX && agx_mbox_rx_ready(d) && agx_mbox_recv(d, &m0, &m1, 0) == AGX_OK)
        n++;
    return n;
}
#endif

/* Q1/Q12 candidate: the halt of one ASC, the recipe quoted in agx_regs.h:187-197 :
 * clear CPU_CONTROL bit 4, re-read, clear bit 5, then IDLE_STATUS bits 1:0 nonzero = idle (INFERRED). The verdict is the read-back: RUN clear and still clear after the wait. */
#if !AGX_STOP_ASC_HALT
static int stop_halt(struct agx_fwboot *s, struct stop_ctx *c, agx_dev *d, const char *who, _Bool forced)
{
    (void)d;
    (void)forced;
    return STOP_FAIL(s, c, "%s: AGX_STOP_ASC_HALT is 0 (the plan should have refused)", who);
}
#else
static int stop_halt(struct agx_fwboot *s, struct stop_ctx *c, agx_dev *d, const char *who, _Bool forced)
{
    agx_os *os = &s->os.os;
    const uint64_t base = d->asc_base;
    uint32_t cc, idle = 0;
    unsigned drained;
    _Bool already;

    cc = agx_rd32(os, base + AGX_ASC_CPU_CONTROL);
    if (s->os.fault)
        return STOP_FAIL(s, c, "%s: access fault latched reading CPU_CONTROL 0x%llx", who, (unsigned long long)s->os.fault_pa);
    already = !(cc & AGX_ASC_CPU_CONTROL_RUN);
    if (!already) {
        agx_wr32(os, base + AGX_ASC_CPU_CONTROL, cc & ~AGX_ASC_CPU_CONTROL_RUN); /* halt: clear bit 4 */
        cc = agx_rd32(os, base + AGX_ASC_CPU_CONTROL);                            /* re-read */
        agx_wr32(os, base + AGX_ASC_CPU_CONTROL, cc & ~AGX_ASC_CPU_CONTROL_BIT5); /* clear bit 5 (meaning UNRESOLVED) */
        cc = agx_rd32(os, base + AGX_ASC_CPU_CONTROL);
    }
    if (cc & AGX_ASC_CPU_CONTROL_RUN)
        return STOP_FAIL(s, c, "%s: CPU_CONTROL read 0x%x, RUN (bit 4) still set after the halt", who, (unsigned)cc);
    for (uint32_t waited = 0;; waited += STOP_IDLE_STEP_US) {
        idle = agx_rd32(os, base + AGX_ASC_IDLE_STATUS);
        if ((idle & AGX_ASC_IDLE_STATUS_IDLE_MASK) != 0 || waited >= STOP_IDLE_WAIT_US || s->os.fault)
            break;
        agx_udelay(os, STOP_IDLE_STEP_US);
    }
    cc = agx_rd32(os, base + AGX_ASC_CPU_CONTROL);
    if (s->os.fault)
        return STOP_FAIL(s, c, "%s: access fault latched at 0x%llx during the wait", who, (unsigned long long)s->os.fault_pa);
    if (cc & AGX_ASC_CPU_CONTROL_RUN)
        return STOP_FAIL(s, c, "%s: CPU_CONTROL read 0x%x after the wait, RUN is set again (the ASC does not stay halted)", who, (unsigned)cc);
    if ((idle & AGX_ASC_IDLE_STATUS_IDLE_MASK) == 0) {
        if (!forced)
            return STOP_FAIL(s, c, "%s: CPU_CONTROL 0x%x, IDLE_STATUS read 0x%x, not idle after %u us", who, (unsigned)cc, (unsigned)idle, STOP_IDLE_WAIT_US);
        c->warns++;
        LOG(s, "agxfw stop note: %s: forced: IDLE_STATUS read 0x%x, not idle after %u us; CPU_CONTROL 0x%x (RUN clear) taken as halted\n", who, (unsigned)idle, STOP_IDLE_WAIT_US,
            (unsigned)cc);
    }
    LOG(s, "agxfw stop note: %s: %s, CPU_CONTROL 0x%x CPU_STATUS 0x%x IDLE_STATUS 0x%x\n", who, already ? "already halted" : "halted", (unsigned)cc,
        (unsigned)agx_rd32(os, base + AGX_ASC_CPU_STATUS), (unsigned)idle);
    drained = stop_drain(d);
    if (drained)
        LOG(s, "agxfw stop note: %s: %u stale outbox word(s) drained (C11)\n", who, drained);
    d->asc_started = 0;
    return 0;
}
#endif

#if AGX_STOP_RTKIT_PWR
/* Q3 candidate: AP_PWR_STATE QUIESCED (type 0xb, state 0x10, ep 0), ack of the same type and state; then IOP_PWR_STATE quiesced (type 6, state 0x10), ack type 7 with the same
 * state. Words and order as openboot/src/rtkit.c:702-753 (rtkit_switch_power_state), builders rtkit_pwr.h; the AGX mailbox primitives of the bring-up send and receive them. */
#define STOP_PWR_QUIESCED 0x10u
static int stop_pwr_wait(struct agx_fwboot *s, struct stop_ctx *c, agx_dev *d, const char *who, const char *what, uint32_t type, uint32_t state)
{
    for (unsigned i = 0; i < STOP_ACK_WORDS; i++) {
        uint64_t m0 = 0, m1 = 0;
        agx_status st = agx_mbox_recv(d, &m0, &m1, STOP_ACK_WAIT_US);

        if (st != AGX_OK)
            return STOP_FAIL(s, c, "%s: no %s ack within %u us (status %d, %u other word(s) skipped)", who, what, STOP_ACK_WAIT_US, (int)st, i);
        if ((m1 & AGX_RTKIT_EP_MASK) == AGX_RTKIT_EP_MGMT && agx_rtkit_msg_type(m0) == type && (m0 & 0xffff) == state)
            return 0;
    }
    return STOP_FAIL(s, c, "%s: %s ack not among the next %u words", who, what, STOP_ACK_WORDS);
}

static int stop_rtkit_pwr(struct agx_fwboot *s, struct stop_ctx *c, agx_dev *d, const char *who)
{
    agx_status st = agx_mbox_send(d, (uint64_t)AGX_RTKIT_MGMT_AP_PWR_STATE << 52 | STOP_PWR_QUIESCED, AGX_RTKIT_EP_MGMT, STOP_ACK_WAIT_US);

    if (st != AGX_OK)
        return STOP_FAIL(s, c, "%s: AP_PWR_STATE not sent (status %d)", who, (int)st);
    if (stop_pwr_wait(s, c, d, who, "AP_PWR_STATE", AGX_RTKIT_MGMT_AP_PWR_STATE, STOP_PWR_QUIESCED))
        return 1;
    st = agx_mbox_send(d, (uint64_t)AGX_RTKIT_MGMT_IOP_PWR_STATE << 52 | STOP_PWR_QUIESCED, AGX_RTKIT_EP_MGMT, STOP_ACK_WAIT_US);
    if (st != AGX_OK)
        return STOP_FAIL(s, c, "%s: IOP_PWR_STATE not sent (status %d)", who, (int)st);
    return stop_pwr_wait(s, c, d, who, "IOP_PWR_STATE", AGX_RTKIT_MGMT_POWER_ACK, STOP_PWR_QUIESCED);
}
#else
static int stop_rtkit_pwr(struct agx_fwboot *s, struct stop_ctx *c, agx_dev *d, const char *who)
{
    (void)d;
    return STOP_FAIL(s, c, "%s: AGX_STOP_RTKIT_PWR is 0 (the plan should have skipped it)", who);
}
#endif

/* the leak check of a stop: the shared collector over the remembered TTBAT address (the GPU window is not read here, C16) */
static void stop_leak(struct agx_fwboot *s, const struct stop_ctx *c, struct agx_stop_leak *l)
{
    leak_collect(s, l, c->ttbat_pa, STOP_NUCTX);
}

static void stop_reset_statics(void)
{
#if AGX_DIAG
    memset(rec_lognext, 0, sizeof rec_lognext); /* C14: the firmware's log sequence restarts with the firmware */
    rec_lognmax = 200;
    rec_lognwait = 0;
#endif
#if AGX_MULTI
    memset(agx_mu_slots, 0, sizeof agx_mu_slots); /* task F: the two test-a instances point into the pool, which this stop resets (a boot after a stop starts from clean slots) */
#endif
    agx_rp2_set_big(NULL); /* a static pointer into the KSM big buffer (agx_chan.c), a pool block that the next boot allocates again; not in the inventory's C14 list */
}

static int stop_run(struct agx_fwboot *s, struct stop_ctx *c, enum agx_rs_id id, _Bool forced, _Bool full, const struct agx_rs_in *in)
{
    agx_os *os = &s->os.os;
    agx_status st;

    switch (id) {
    case AGX_RS_JOBS:
        return 0; /* the plan already refused a busy ring, a pending recovery, a latch */
    case AGX_RS_PARKED:
        if (in->parked)
            LOG(s, "agxfw stop note: the GPU is idle-parked, stopping without waking it (AGX_STOP_PARKED, Q15)\n");
        return 0;
    case AGX_RS_DEVCTL:
        return 0; /* never enabled: the plan marks it SKIPPED */
    case AGX_RS_DISARM:
        st = agx_rtkit_rx_disarm(&s->g.dev);
        if (st == AGX_OK && s->g.bu.fw1 != NULL && s->g.fw1.stage)
            st = agx_rtkit_rx_disarm(&s->g.fw1.dev);
        return st == AGX_OK ? 0 : STOP_FAIL(s, c, "agx_rtkit_rx_disarm status %d (the interrupt lock was refused or a DPC kept draining)", (int)st);
    case AGX_RS_RTKIT1:
        if (stop_rtkit_pwr(s, c, &s->g.fw1.dev, "role 1"))
            return 1;
        s->rk.pwr_acked[1] = 1;
        return 0;
    case AGX_RS_RTKIT0:
        if (stop_rtkit_pwr(s, c, &s->g.dev, "role 0"))
            return 1;
        s->rk.pwr_acked[0] = 1;
        return 0;
    case AGX_RS_HALT1:
        if (stop_halt(s, c, &s->g.fw1.dev, "gfx1-asc", forced))
            return 1;
        s->stop_asc1 = 0;
        return 0;
    case AGX_RS_HALT0:
        if (stop_halt(s, c, &s->g.dev, "gfx-asc", forced))
            return 1;
        s->stop_asc0 = 0;
        return 0;
    case AGX_RS_LIVE_CLEAR: {
        const uint64_t *hp = s->in.handoff_pa ? agx_os_el2_map_phys(os, s->in.handoff_pa, 16) : NULL;

        if (hp != NULL) /* what the firmware left in the hand-off page (C8, Q9): DRAM, read only */
            LOG(s, "agxfw stop note: handoff pair read 0x%llx 0x%llx (builder value 0x%llx)\n", (unsigned long long)hp[0], (unsigned long long)hp[1], (unsigned long long)AGX_HANDOFF_MAGIC);
    }
        s->g.uat.fw_live = 0; /* only now: both ASCs read back halted (C3) */
        s->g.ready = 0;
        s->g.rings = 0;
        s->g.ksm_on = 0;
        s->g.dm_done = 0;
        return 0;
    case AGX_RS_UCTX: {
        unsigned n = 0;

        if (s->g.bu.reached < AGX_BS_UAT)
            return 0; /* the ladder never attached: no record of ours exists */
        c->ttbat_pa = (uint64_t)(agx_rd32(os, s->g.dev.gfx_base + AGX_MMU_UAT_TTBA_ROOT) & AGX_MMU_UAT_TTBA_ROOT_MASK) << AGX_MMU_UAT_TTBA_ROOT_SHIFT;
        for (unsigned ctx = 1; ctx <= STOP_NUCTX; ctx++) {
            if (!s->g.uctx[ctx - 1].ready && !(s->g.ctx_att >> ctx & 1))
                continue;
            st = agx_uat_ctx_remove(&s->g.dev, s->g.dev.uat, ctx, AGX_UAT_INV_CPU, 0, s->os.os.tlbi_asid); /* the SPTM remove + CPU TLBI by ASID (D8, #50) */
            if (st != AGX_OK)
                return STOP_FAIL(s, c, "ctx %u: record remove status %d", ctx, (int)st);
            s->g.uctx[ctx - 1].ready = 0;
            s->g.ctx_att &= ~(1ull << ctx);
            n++;
        }
        LOG(s, "agxfw stop note: %u user context record(s) removed\n", n);
        return s->os.fault ? STOP_FAIL(s, c, "access fault latched at 0x%llx", (unsigned long long)s->os.fault_pa) : 0;
    }
    case AGX_RS_CTX0:
        if (s->g.bu.reached < AGX_BS_UAT)
            return 0;
#if AGX_STOP_CTX0_CLEAR
        st = agx_uat_ctx_remove(&s->g.dev, s->g.dev.uat, 0, AGX_UAT_INV_CPU, 0, s->os.os.tlbi_asid); /* Q7 candidate B */
        if (st != AGX_OK)
            return STOP_FAIL(s, c, "ctx 0: record remove status %d", (int)st);
#else
        agx_tlbi_asid(os, agx_uat_tlbi_asid_operand(0)); /* Q7 candidate A: the record stays (the pool PAs repeat), only the CPU TLBI by ASID 0 */
        LOG(s, "agxfw stop note: ctx-0 record kept, CPU tlbi aside1os operand 0x%llx (Q7 candidate A)\n", (unsigned long long)agx_uat_tlbi_asid_operand(0));
#endif
        return s->os.fault ? STOP_FAIL(s, c, "access fault latched at 0x%llx", (unsigned long long)s->os.fault_pa) : 0;
    case AGX_RS_RENDER:
        agx_rnd_free(&s->g.dev, &s->g.mm, &s->g.rnd);
        if (s->g.rnd.allocated)
            return STOP_FAIL(s, c, "agx_rnd_free left the render buffers allocated (uat.fw_live %u)", (unsigned)s->g.uat.fw_live);
        memset(&s->g.rnd, 0, sizeof s->g.rnd);
        s->g.partial_latched = 0; /* device state since U1 (it lived in the instance, and the memset cleared it) */
        s->g.partial_rec_n = 0;
        return 0;
    case AGX_RS_RTBUF:
        st = agx_rtkit_release_buffers(&s->g.dev);
        if (st == AGX_OK && s->g.bu.fw1 != NULL && s->g.fw1.stage)
            st = agx_rtkit_release_buffers(&s->g.fw1.dev);
        return st == AGX_OK ? 0 : STOP_FAIL(s, c, "agx_rtkit_release_buffers status %d (a buffer kept with live leaves)", (int)st);
    case AGX_RS_BRINGUP:
        agx_bringup_teardown(&s->g.bu);
        return s->g.uat.shl2 == NULL || s->g.bu.reached < AGX_BS_HANDOFF ? 0 : STOP_FAIL(s, c, "the shared-L2 view is still mapped after the bring-up teardown");
    case AGX_RS_POWER:
        if (!full)
            return 0;
#if AGX_STOP_POWER
#if AGX_PWR_PARENTS
        agx_power_dump_words(&s->g.dev, "before the power-off", "stop"); /* Q25: the eight words as the GPU leaves them, to compare with the ones at the next power-up */
#endif
        s->g.dev.power_off_allowed = 1; /* D-6 for this call only */
        st = agx_power_off_stopped(&s->g.dev);
        s->g.dev.power_off_allowed = 0;
        {
            uint32_t ps = agx_rd32(os, s->g.dev.gfx_base + AGX_PMGR_PS_OFF_GFX); /* the PMGR island: readable with GFX off */

            if (st != AGX_OK)
                return STOP_FAIL(s, c, "agx_power_off_stopped status %d, ps_gfx read 0x%08x", (int)st, (unsigned)ps);
            if (((ps & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT) != 0)
                return STOP_FAIL(s, c, "ps_gfx read 0x%08x, actual level not 0 after the power-off", (unsigned)ps);
#if AGX_PWR_PARENTS
            agx_power_dump_words(&s->g.dev, "after the power-off", "stop");
#endif
            LOG(s, "agxfw stop note: ps_gfx 0x%08x ps_afr 0x%08x after the power-off (Q14)\n", (unsigned)ps, (unsigned)agx_rd32(os, s->g.dev.gfx_base + AGX_PMGR_PS_OFF_AFR));
        }
        return s->os.fault ? STOP_FAIL(s, c, "access fault latched at 0x%llx", (unsigned long long)s->os.fault_pa) : 0;
#else
        return STOP_FAIL(s, c, "AGX_STOP_POWER is 0 (the plan should have refused)");
#endif
    case AGX_RS_SNAPSHOT:
        LOG(s, "agxfw stop note: firmware image snapshot present, restored by the next boot\n");
        return 0;
    case AGX_RS_POOL:
        agx_udelay(os, STOP_SETTLE_US);                    /* Q10: the halted ASC's last writes land first */
        agx_dcache_clean(os, s->os.pool, s->os.pool_high); /* Q10: clean + invalidate the used part (dc civac per line on the target) */
        stop_leak(s, c, &s->rk.leak);
        agx_os_el2_pool_reset(&s->os);
        s->rk.leak.pool_used_after_reset = s->os.pool_used;
        return 0;
    case AGX_RS_GFXRESET:
#if AGX_STOP_GFX_RESET
    {
        /* Q27: the PMGR reset pulse of the task notes 5(c) on the GFX PS word, after the halts, the teardown and the leak check; the whole GPU block is reset. Reads before and after; the ASC words show
         * whether the pulse returned the cores to their reset state (CPU_STATUS), RVBAR whether it cleared the loaded bit (Q11). Nothing else is written here. */
        const uint64_t g = s->g.dev.gfx_base, a[2] = {s->g.dev.asc_base, g + AGX_OFF_ASC_GFX1}, rv[2] = {g + AGX_OFF_ASC_GFX_RVBAR, g + AGX_OFF_ASC_GFX1_REG1};
        static const char *const nm[2] = {"gfx-asc", "gfx1-asc"};
        uint32_t cc[2], st0[2], id[2], st1[2];
        uint64_t r0[2], r1[2];

        for (unsigned k = 0; k < 2; k++) {
            cc[k] = agx_rd32(os, a[k] + AGX_ASC_CPU_CONTROL);
            st0[k] = agx_rd32(os, a[k] + AGX_ASC_CPU_STATUS);
            id[k] = agx_rd32(os, a[k] + AGX_ASC_IDLE_STATUS);
            r0[k] = agx_rd64(os, rv[k]);
            LOG(s, "agxfw stop note: before the GFX reset pulse: %s CPU_CONTROL 0x%x CPU_STATUS 0x%x IDLE_STATUS 0x%x RVBAR 0x%llx\n", nm[k], (unsigned)cc[k], (unsigned)st0[k], (unsigned)id[k],
                (unsigned long long)r0[k]);
        }
        if (s->os.fault)
            return STOP_FAIL(s, c, "access fault latched at 0x%llx before the pulse", (unsigned long long)s->os.fault_pa);
        st = agx_power_gfx_reset_pulse(&s->g.dev, AGX_STOP_GFX_RESET);
        for (unsigned k = 0; k < 2; k++) {
            cc[k] = agx_rd32(os, a[k] + AGX_ASC_CPU_CONTROL);
            st1[k] = agx_rd32(os, a[k] + AGX_ASC_CPU_STATUS);
            id[k] = agx_rd32(os, a[k] + AGX_ASC_IDLE_STATUS);
            r1[k] = agx_rd64(os, rv[k]);
            LOG(s, "agxfw stop note: after the GFX reset pulse: %s CPU_CONTROL 0x%x CPU_STATUS 0x%x IDLE_STATUS 0x%x RVBAR 0x%llx\n", nm[k], (unsigned)cc[k], (unsigned)st1[k], (unsigned)id[k],
                (unsigned long long)r1[k]);
            LOG(s, "agxfw stop note: %s CPU_STATUS 0x%x -> 0x%x after the GFX reset pulse (%s); RVBAR 0x%llx -> 0x%llx (bit 0 %s)\n", nm[k], (unsigned)st0[k], (unsigned)st1[k],
                st0[k] != st1[k] ? "changed" : "unchanged", (unsigned long long)r0[k], (unsigned long long)r1[k], (r1[k] & 1) ? "still set" : "CLEARED");
        }
        (void)agx_fwboot_stat_ext(s); /* groups A, B, C (UAT enable / TTBA among them) and the second PMGR group once: what the pulse cleared */
        if (s->os.fault)
            return STOP_FAIL(s, c, "access fault latched at 0x%llx after the pulse", (unsigned long long)s->os.fault_pa);
        if (st != AGX_OK)
            return STOP_FAIL(s, c, "agx_power_gfx_reset_pulse status %d (ps_gfx read 0x%08x)", (int)st, (unsigned)agx_rd32(os, g + AGX_PMGR_PS_OFF_GFX));
        s->rk.pulsed = 1;
        return 0;
    }
#else
        return STOP_FAIL(s, c, "AGX_STOP_GFX_RESET is 0 (the plan hides this step)");
#endif
    case AGX_RS_RESET: {
        const struct agx_el2_io *io = s->os.io;
        void *pool = s->os.pool;
        uint64_t pool_pa = s->os.pool_pa;
        size_t pool_bytes = s->os.pool_bytes;
        char *log = s->os.log;
        size_t log_cap = s->os.log_cap, log_len = s->os.log_len;
        unsigned lines = s->os.log_lines, dropped = s->os.log_dropped;
        struct agx_gpu_in sin = s->in;
        struct agx_restart_keep rk = s->rk;

        memset(s, 0, sizeof *s); /* A3, C13: every counter, stamp, context and buffer pointer of the boot goes with it */
        if (agx_os_el2_init(&s->os, io, pool, pool_pa, pool_bytes, NULL, 0) != 0)
            return 1; /* cannot happen: the same arguments were accepted at the boot */
        s->os.log = log; /* the log text is kept: the stop's own lines are still to be printed */
        s->os.log_cap = log_cap;
        s->os.log_len = log_len;
        s->os.log_lines = lines;
        s->os.log_dropped = dropped;
        s->in = sin;
        s->rk = rk;
        s->g.dev.os = &s->os.os;
        s->g.dev.gfx_base = sin.gfx_base;
        s->g.dev.gfx_len = sin.gfx_len;
        s->g.dev.asc_base = sin.asc_base;
        stop_reset_statics(); /* C14 */
#if AGX_MULTI
        memset(&s->mu_h, 0, sizeof s->mu_h); /* the job history of the boot restarts with it */
#endif
        s->attempted = 0;     /* C1, C17: only now, at the very end of a clean stop */
        return 0;
    }
    default:
        return 0;
    }
}

int agx_fwboot_stop(struct agx_fwboot *s, uint32_t mode, _Bool forced, char *summary, size_t cap)
{
    struct agx_rs_in in;
    struct agx_rs_plan p;
    struct stop_ctx c;
    unsigned k = 0;
    const _Bool full = mode == 1;
    char leak_state[8];

    if (s == NULL || s->os.io == NULL)
        return -1;
    memset(&c, 0, sizeof c);
    if (mode > 1) {
        LOG(s, "agxfw stop: refused: mode %u (0 = soft, 1 = full), nothing touched\n", (unsigned)mode);
        fmt_to(s, summary, cap, "agxfw stop: refused: mode %u (0 = soft, 1 = full), nothing touched", (unsigned)mode);
        return 1;
    }
    if (!s->attempted) {
        LOG(s, "agxfw stop: nothing to stop: no `agxfw boot` ran in this boot (or a stop already finished), nothing touched\n");
        fmt_to(s, summary, cap, "agxfw stop: nothing to stop (no boot attempt), nothing touched");
        return -1;
    }
    memset(&in, 0, sizeof in);
    in.forced = forced;
    in.full = full;
    in.parked = stop_parked(s);
    if (!s->stop_init) {
        s->stop_init = 1;
        s->stop_asc0 = s->g.dev.asc_started;
        s->stop_asc1 = s->g.bu.fw1 != NULL && s->g.fw1.stage && s->g.fw1.dev.asc_started;
    }
    in.role1 = s->stop_asc1;
    in.asc0 = s->stop_asc0;
    in.fw_live = s->g.uat.fw_live;
    in.jobs = stop_rings_busy(s);
    in.sapt_fatal = s->g.dev.sapt_fatal;
    in.crash = stop_crash(s);
    in.fault_latched = s->os.fault;
    in.snap_taken = s->rk.snap_taken;
    if (s->g.ready && s->g.fw.res[AGX_FWRES_T2].va != NULL)
        in.e730 = rec_u32(s, REC_ST);
    in.cand_asc_halt = AGX_STOP_ASC_HALT;
    in.cand_rtkit_pwr = AGX_STOP_RTKIT_PWR;
    in.cand_devctl = AGX_STOP_DEVCTL;
    in.cand_power = AGX_STOP_POWER;
    in.cand_parked = AGX_STOP_PARKED;
    in.cand_ctx0_clear = AGX_STOP_CTX0_CLEAR;
    in.cand_snapshot = AGX_FW_SNAPSHOT;
    in.cand_gfx_reset = AGX_STOP_GFX_RESET != 0;
    if (in.cand_gfx_reset) /* the one PS read the plan makes, only for this candidate: a default plan reads no register */
        in.gfx_on = ((agx_rd32(&s->os.os, s->g.dev.gfx_base + AGX_PMGR_PS_OFF_GFX) & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT) == AGX_PMGR_PS_LEVEL_ON;
    agx_rs_plan_build(&p, &in);
    if (!p.refused)
        s->rk.pwr_acked[0] = s->rk.pwr_acked[1] = s->rk.pulsed = 0; /* what this stop sends is what the next boot may wake (AGX_STOP_RTKIT_WAKE) */
    LOG(s, "agxfw stop: plan: %s %s, %u steps, %u will run; roles %s, fw_live %u, parked %u, e730 state %u; flags ASC_HALT=%d RTKIT_PWR=%d DEVCTL=%d POWER=%d PARKED=%d CTX0_CLEAR=%d FW_SNAPSHOT=%d RTKIT_WAKE=%d PWR_ON_WAIT_MS=%d PWR_ON_ORDER=%d PWR_PARENTS=%d HANDOFF_KEEP=%d GFX_RESET=%d CLR11=%d DIS10=%d OFF_NORET=%d\n",
        forced ? "forced" : "orderly", full ? "full" : "soft", p.n, p.n_enabled, in.role1 ? "0 and 1" : "0", (unsigned)in.fw_live, (unsigned)in.parked, (unsigned)in.e730,
        AGX_STOP_ASC_HALT, AGX_STOP_RTKIT_PWR, AGX_STOP_DEVCTL, AGX_STOP_POWER, AGX_STOP_PARKED, AGX_STOP_CTX0_CLEAR, AGX_FW_SNAPSHOT, AGX_STOP_RTKIT_WAKE, AGX_PWR_ON_WAIT_MS, AGX_PWR_ON_ORDER, AGX_PWR_PARENTS, AGX_HANDOFF_KEEP, AGX_STOP_GFX_RESET, AGX_PWR_ON_CLR11, AGX_PWR_ON_DIS10, AGX_PWR_OFF_NORET);
    if (p.refused) {
        for (unsigned i = 0; i < AGX_RS_COUNT; i++)
            if (p.refused_mask >> i & 1)
                LOG(s, "agxfw stop: step %u %s: REFUSED (%s, %s)\n", p.num[i], p.step[i].name, p.step[i].row, p.step[i].q);
        LOG(s, "agxfw stop: NOT stopped at step %u: refused before anything was touched: %s\n", p.num[p.refuse_step], p.step[p.refuse_step].why);
        fmt_to(s, summary, cap, "agxfw stop: NOT stopped at step %u: refused before anything was touched (%s, %s)", p.num[p.refuse_step], p.step[p.refuse_step].row,
               p.step[p.refuse_step].q);
        return 1;
    }
    for (unsigned i = 0; i < AGX_RS_COUNT; i++) {
        const struct agx_rs_step *st = &p.step[i];

        if (st->hidden)
            continue;
        if (st->skip || !st->enabled) {
            LOG(s, "agxfw stop: step %u %s: SKIPPED (%s)\n", p.num[i], st->name, st->why);
            continue;
        }
        if (stop_run(s, &c, st->id, forced, full, &in) != 0) {
            LOG(s, "agxfw stop: step %u %s: FAILED (%s)\n", p.num[i], st->name, c.what);
            if (st->mandatory) {
                LOG(s, "agxfw stop: NOT stopped at step %u: %s failed: %s\n", p.num[i], st->name, c.what);
                fmt_to(s, summary, cap, "agxfw stop: NOT stopped at step %u: %s failed: %s", p.num[i], st->name, c.what);
                return 1;
            }
            c.warns++;
            continue;
        }
        if (st->id == AGX_RS_RESET) { /* the struct was rebuilt: the keep block is the only state left to update */
            s->rk.stopped_ok = 1;
            s->rk.stopped_full = full;
            s->rk.cycles++;
            s->rk.leak.valid = 1;
            s->rk.leak.cycle = s->rk.cycles;
        }
        LOG(s, "agxfw stop: step %u %s: OK\n", p.num[i], st->name);
        k++;
    }
    {
        const struct agx_stop_leak *l = &s->rk.leak;
        _Bool leak = !agx_leak_clean(l);

        fmt_to(s, leak_state, sizeof leak_state, "%s", leak ? "LEAK" : "clean");
        LOG(s, "agxfw stop: STOPPED (%s), %u of %u steps, %u warning(s)\n", full ? "full" : "soft", k, p.n, c.warns);
        {
            char lline[360];

            (void)agx_leak_line(lline, sizeof lline, s->os.io->vfmt, "agxfw stop: ", l);
            LOG(s, "%s\n", lline);
        }
        fmt_to(s, summary, cap, "agxfw stop: STOPPED (%s), %u of %u steps, %u warning(s); cycle %u, pool high-water 0x%llx, leak check %s", full ? "full" : "soft", k, p.n, c.warns,
               l->cycle, (unsigned long long)l->pool_high, leak_state);
    }
    return 0;
}
