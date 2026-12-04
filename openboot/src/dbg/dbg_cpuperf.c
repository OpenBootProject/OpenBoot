/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See dbg_cpuperf.h. Read-only by construction: the only access is dbg_mem_read of the page. Shim reason: Windows has no Apple DVFS or
 * SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver. */
#include "dbg/dbg_cpuperf.h"
#include "cpuperf_guard.h"
#include "el2_lat.h"
#include "cpuperf_policy.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_util.h"
#include <stdarg.h>

struct out {
    char *buf;
    size_t cap, len;
};

static void __attribute__((format(printf, 2, 3))) add(struct out *o, const char *fmt, ...)
{
    va_list ap;
    size_t left = o->cap - o->len;
    int n;

    if (left <= 1)
        return;
    va_start(ap, fmt);
    n = dbg_vsnprintf(o->buf + o->len, (u32)left, fmt, ap);
    va_end(ap);
    o->len += (size_t)n < left ? (size_t)n : left - 1;
}

static const char *owner_name(u32 v)
{
    return v == 0 ? "boot" : v == 1 ? "svc" : "?";
}

static const char *mode_name(u32 v)
{
    switch (v) {
    case GUARD_DISARMED:
        return "DISARMED";
    case GUARD_NORMAL:
        return "NORMAL";
    case GUARD_CTRL:
        return "CTRL";
    case GUARD_EMERG:
        return "EMERG";
    }
    return "?";
}

static const char *conv_name(u32 v)
{
    static const char *const n[] = {
        [CPUPERF_CONVST_NONE] = "none", [CPUPERF_CONVST_OK] = "ok",     [CPUPERF_CONVST_BUSY] = "busy",
        [CPUPERF_CONVST_INDEX] = "index", [CPUPERF_CONVST_FREQ] = "freq", [CPUPERF_CONVST_CLOCK] = "clock",
    };
    return v < sizeof n / sizeof n[0] ? n[v] : "?";
}

/* cpuperf_why_str's texts (cpuperf_policy.c), kept here so the debug core links no EL2 object */
static const char *why_name(u32 v)
{
    static const char *const n[] = {
        [CPF_OK] = "ok",           [CPF_NO_WRITE_BUILD] = "no-write-build", [CPF_CONVENTION] = "convention",
        [CPF_NOT_ARMED] = "not-armed", [CPF_NO_SVC] = "no-service-core",   [CPF_MCC_CTRL] = "mcc_ctrl",
        [CPF_STEP0] = "launch-0",
    };
    return v < sizeof n / sizeof n[0] && n[v] ? n[v] : "?";
}

/* the ten texts of smc_sess_why_str (smc_session.c why_names), in enum smc_sess_why order (SMC_SESS_OK .. SMC_SESS_WINDOW); the
 * debug core links no EL2 object, so the list is mirrored and check_smc_session.sh W7 compares both lists */
static const char *const step_names[] = {"ok", "taken", "afe-off", "afe-fail", "afe-busy",
                                         "region", "mbox", "send", "timeout", "window"};

static void smc_state(struct out *o, const struct cpuperf_status *s)
{
    switch (s->smc_state) {
    case CPUPERF_SMC_OFF:
        add(o, "off");
        return;
    case CPUPERF_SMC_INIT_OK:
        /* enum smc_sess_src: 1 adopted AFE session, 2 own recipe; anything else is not a known source */
        add(o, "init-ok:%s", s->smc_src == 1 ? "afe" : s->smc_src == 2 ? "own" : "?");
        return;
    case CPUPERF_SMC_DEAD:
        add(o, "dead");
        return;
    case CPUPERF_SMC_INIT_FAIL:
        if (s->smc_fail_step < sizeof step_names / sizeof step_names[0])
            add(o, "init-fail:%s", step_names[s->smc_fail_step]);
        else
            add(o, "init-fail:%u", s->smc_fail_step);
        return;
    }
    add(o, "?");
}

static void idx(struct out *o, const char *name, u8 v, const char *unknown)
{
    if (v == 0xff)
        add(o, " %s=%s", name, unknown);
    else
        add(o, " %s=%u", name, (u32)v);
}

const char *dbg_cpuperf_gts_host_name(u32 gts_host)
{
    return gts_host == DBG_GTS_HOST_SVC ? "svc" : gts_host == DBG_GTS_HOST_MAIN ? "main" : gts_host == DBG_GTS_HOST_TICK ? "tick" : "none-yet";
}

size_t dbg_cpuperf_format(const struct cpuperf_status *s, u32 gts_host, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    bool any = false;
    u8 pi;

    if (!cap)
        return 0;
    buf[0] = '\0';
    add(&o, "cpuperf: build flags=0x%02x owner=%s smc=", s->build_flags, owner_name(s->owner));
    smc_state(&o, s);
    add(&o, "\n");
    if (s->t_eff_mc == INT32_MAX)
        add(&o, "guard mode=%s t_eff=bad", mode_name(s->guard_mode));
    else
        add(&o, "guard mode=%s t_eff=%d", mode_name(s->guard_mode), s->t_eff_mc);
    add(&o, " bad=0x%x hard=%u latched=%u bias=%d", s->guard_bad_mask, s->guard_hard_entries, s->guard_latched,
        s->version >= 4 ? s->bias_mc : 0);
    if (s->version < 4 || s->trip_mode < GUARD_CTRL || s->trip_mode > GUARD_EMERG) /* mode 0 or 1: no trip (an entry into CTRL or EMERG only) */
        add(&o, " trip=none");
    else if (s->trip_t_mc == INT32_MAX)
        add(&o, " trip=%s round=%u t=bad", mode_name(s->trip_mode), s->trip_round);
    else
        add(&o, " trip=%s round=%u t=%d", mode_name(s->trip_mode), s->trip_round, s->trip_t_mc);
    if (s->version >= 12) /* the guard's reaction to the bias: the first round that saw it to the trip (T5), 0 when either is unset */
        add(&o, " reaction=%lu", (unsigned long)cpuperf_reaction_ms(s->bias_ms, s->trip_ms));
    if (s->version >= 13) /* the smooth controller: target, error and the per-cluster controller caps */
        add(&o, " target=%d err=%d ctrl=%u/%u/%u i=%d/%d/%d crit=%ums", s->guard_target_mc / 1000,
            s->guard_err_mc == CPUPERF_ST_MC_UNKNOWN ? -999 : s->guard_err_mc / 1000,
            s->guard_pcap[0] == GUARD_CAP_NONE ? 0xffu : s->guard_pcap[0], s->guard_pcap[1] == GUARD_CAP_NONE ? 0xffu : s->guard_pcap[1],
            s->guard_pcap[2] == GUARD_CAP_NONE ? 0xffu : s->guard_pcap[2], s->guard_i_midx[0] / 1000, s->guard_i_midx[1] / 1000,
            s->guard_i_midx[2] / 1000, s->guard_crit_ms);
    add(&o, "\n");
    if (s->guard_mode == GUARD_CTRL || s->guard_mode == GUARD_EMERG) { /* why the caps are where they are (NORMAL and DISARMED print nothing here) */
        if (s->guard_mode == GUARD_EMERG)
            add(&o, "guard why=EMERG t_eff>=%dC: one idx down per 200 ms below the floor, never a jump; t_eff>=%dC for 2 s -> idx 0; back to CTRL below %dC for 3 rounds\n",
                GUARD_EMERG_C, GUARD_CRIT_C, GUARD_EMERG_C - GUARD_HYST_C);
        else if (s->t_eff_mc == INT32_MAX)
            add(&o, "guard why=CTRL no valid t_eff: caps held\n");
        else
            add(&o, "guard why=CTRL smooth PI to %dC: down <=1 idx per %ums, up <=1 per %ums, floor idx %u/%u/%u (EMERG goes below it)\n",
                GUARD_CTRL_C, GUARD_CTRL_DOWN_MS, GUARD_CTRL_UP_MS,
                (u32)GUARD_CTRL_FLOOR_IDX_M, (u32)GUARD_CTRL_FLOOR_IDX_M, (u32)GUARD_CTRL_FLOOR_IDX_P);
    }
    for (u32 i = 0; i < CPUPERF_NCLUSTERS; i++) {
        add(&o, "c%u", i);
        idx(&o, "cap", s->cap[i], "none"); /* GUARD_CAP_NONE */
        idx(&o, "target", s->target[i], "?"); /* CPUPERF_IDX_UNKNOWN */
        add(&o, " psc=0x%016llx", (unsigned long long)s->psc_last[i]);
        pi = s->version >= 4 ? s->psc_idx[i] : 0xff; /* an older page has no such field */
        idx(&o, "idx", pi, "?");
        if (pi == 0xff)
            add(&o, " mhz=?");
        else
            add(&o, " mhz=%u", s->psc_mhz[i]);
        add(&o, " writes=%u busy=%u reassert=%u fault=%u\n", s->psc_writes[i], s->psc_busy[i], s->psc_reassert[i], s->psc_fault[i]);
        if (s->version >= 5 && (s->build_flags & CPUPERF_BF_CPPC)) {
            /* the CPPC applier: the guest's request, the idx the DVFS status shows (CUR), the wanted idx after the guard and the not-taken cap */
            add(&o, "c%u cppc", i);
            if (s->ca_req[i] == 0xff)
                add(&o, " req=-");
            else
                add(&o, " req=%u(%uMHz)", (u32)s->ca_req[i], s->ca_req_mhz[i]);
            idx(&o, "want", s->ca_want[i], "-");
            if (s->ca_cur[i] == 0xff)
                add(&o, " applied=?");
            else
                add(&o, " applied=%u(%uMHz)", (u32)s->ca_cur[i], s->ca_cur_mhz[i]);
            idx(&o, "cap", s->ca_cap[i], "-");
            add(&o, " taken=%u refused=%u hwlim=%u stores=%u(up %u down %u park %u noop %u) state=%s status=0x%llx\n", s->ca_taken[i], s->ca_refused[i],
                s->version >= 7 ? s->ca_hwlim[i] : 0, s->ca_stores[i], s->ca_raises[i], s->ca_lowers[i], s->ca_parks[i], s->ca_noop[i],
                (s->ca_state[i] & 4) ? "dead" : (s->ca_state[i] & 2) ? "resync" : (s->ca_state[i] & 1) ? "verify" : (s->ca_state[i] & 8) ? "hwlim" : "idle",
                (unsigned long long)s->ca_status[i]);
        }
    }
    add(&o, "would_write=%u convention=%s %u deadman=%u hb=%llu\n", s->would_write, conv_name(s->convention_ok), s->convention_mhz,
        s->deadman, (unsigned long long)s->svc_hb_ms);
    add(&o, "launch=%s shmem=0x%016llx\n", why_name(s->policy_why), (unsigned long long)s->smc_shmem);
    add(&o, "smc sent=%u done=%u err=%u timeouts=%u late=%u stray=%u notif=%u full=%u crashed=%u perm=%u other_ep=%u\n", s->smc.sent,
        s->smc.done, s->smc.err, s->smc.timeouts, s->smc.late, s->smc.stray, s->smc.notif, s->smc.full, s->smc.crashed, s->smc.perm,
        s->smc_other_ep);
    add(&o, "sensors");
    for (u32 i = 0; i < 8; i++) {
        if (s->sensor_mc[i] == CPUPERF_ST_MC_UNKNOWN)
            continue;
        any = true;
        add(&o, " s%u=%d/%ums", i, s->sensor_mc[i], s->sensor_age_ms[i]);
    }
    add(&o, any ? "\n" : " none\n");
    if (s->version >= 9 && (s->build_flags & CPUPERF_BF_FANS)) { /* the EL2 fan controller (fanctl.h): f<n>=<actual>/<target> RPM */
        static const char *const st[] = {"off", "idle", "init", "run", "fail"}, *const md[] = {"auto", "curve", "max", "hybrid"};
        const char *hw = s->fan_manual_mask == 0 ? "auto" : s->fan_manual_mask == s->fan_present_mask ? "manual" : "mixed";

        /* fans mode=<auto|emergency|curve|max|hybrid> f<n>=<actual>/<target> RPM md=<F0md>/<F1md> (the registers as read once a cycle) t=<t_eff C> ... */
        add(&o, "fans mode=%s", s->version >= 10 && s->fan_emg ? "early" : s->fan_mode < 4 ? md[s->fan_mode] : "?");
        for (u32 i = 0; i < 2; i++) {
            if (s->fan_ac_m[i] == CPUPERF_ST_MC_UNKNOWN)
                add(&o, " f%u=-/", i);
            else
                add(&o, " f%u=%d/", i, s->fan_ac_m[i] / 1000);
            if (s->fan_tg_m[i] == CPUPERF_ST_MC_UNKNOWN)
                add(&o, "-");
            else
                add(&o, "%d", s->fan_tg_m[i] / 1000);
        }
        add(&o, " md=");
        for (u32 i = 0; i < 2; i++) {
            if (s->version < 10 || s->fan_md[i] == CPUPERF_ST_MC_UNKNOWN)
                add(&o, i ? "/-" : "-");
            else
                add(&o, i ? "/%d" : "%d", s->fan_md[i]);
        }
        if (s->fan_t_mc == INT32_MAX)
            add(&o, " t=bad");
        else
            add(&o, " t=%d", s->fan_t_mc / 1000);
        add(&o, " state=%s", hw);
        static const char *const why[] = {"none", "no-engine", "engine-dead", "no-window", "busy", "failed"};

        add(&o, " st=%s why=%s polls=%u max=%u want=", s->fan_state < 5 ? st[s->fan_state] : "?", s->fan_why < 6 ? why[s->fan_why] : "?", s->fan_polls, s->fan_max_now);
        for (u32 i = 0; i < 2; i++)
            add(&o, i ? "/%d" : "%d", s->fan_want_m[i] == CPUPERF_ST_MC_UNKNOWN ? -1 : s->fan_want_m[i] / 1000);
        add(&o, " mn=");
        for (u32 i = 0; i < 2; i++)
            add(&o, i ? "/%d" : "%d", s->fan_mn_m[i] == CPUPERF_ST_MC_UNKNOWN ? -1 : s->fan_mn_m[i] / 1000);
        add(&o, " mx=");
        for (u32 i = 0; i < 2; i++)
            add(&o, i ? "/%d" : "%d", s->fan_mx_m[i] == CPUPERF_ST_MC_UNKNOWN ? -1 : s->fan_mx_m[i] / 1000);
        add(&o, " w=%u r=%u err=%u rb=%u\n", s->fan_writes, s->fan_reads, s->fan_errs, s->fan_rb_bad);
    } else {
    add(&o, "fans");
    for (u32 i = 0; i < 2; i++) {
        if (s->fan_rpm_m[i] == CPUPERF_ST_MC_UNKNOWN)
            add(&o, " f%u=-", i);
        else
            add(&o, " f%u=%d", i, s->fan_rpm_m[i]);
    }
    add(&o, "\n");
    }
    if (s->version >= 3 && (s->build_flags & CPUPERF_BF_TSENS)) {
        /* plan BU4-3: the G-TS source (tsens_gts.h enum gts_state / gts_why, mirrored: the debug core links no EL2 object) */
        static const char *const st[] = {"idle", "reading", "dead"};
        static const char *const why[] = {"none", "fault", "serror"};

        add(&o, "cpuperf gts state=%s rounds=%u fresh=0x%x mc=", s->gts_state < 3 ? st[s->gts_state] : "?", s->gts_rounds,
            s->gts_fresh_mask);
        for (u32 c = 0; c < 3; c++) {
            if (s->sensor_mc[c] == CPUPERF_ST_MC_UNKNOWN)
                add(&o, c ? ",?" : "?");
            else
                add(&o, c ? ",%d" : "%d", s->sensor_mc[c]);
        }
        /* host=: the core that ran the latest round (cpuperf_gts_host.h), from the mailbox word, never the debug core */
        add(&o, " why=%s dead_pa=0x%016llx host=%s\n", s->gts_why < 3 ? why[s->gts_why] : "?", (unsigned long long)s->gts_dead_pa, dbg_cpuperf_gts_host_name(gts_host));
    }
    return o.len;
}

/* `cpuperf cppc`: the guest's CPPC registers per CPU and the trap counters (version 5 pages of CPUPERF_CPPC builds). */
size_t dbg_cpuperf_format_cppc(const struct cpuperf_status *s, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};

    if (!cap)
        return 0;
    buf[0] = '\0';
    if (s->version < 5 || !(s->build_flags & CPUPERF_BF_CPPC) || !s->cppc_present) {
        add(&o, "cppc: not served (this build has no CPUPERF_CPPC, or the guest is not launched)\n");
        return o.len;
    }
    add(&o, "cppc: window live cpus=%u reads=%u writes=%u retry=%u bad_access=%u ro_writes=%u\n", s->cppc_ncpu, s->cppc_reads, s->cppc_writes,
        s->cppc_retry, s->cppc_bad_access, s->cppc_ro_writes);
    if (s->version >= 6) {
        /* v6: the \_SB._OSC trace words and the accepted accesses per register (cppc_model.h CPPC_ACCT_* order, mirrored: the debug core links no
         * EL2 object). Only registers that were touched are printed. */
        static const char *const reg[10] = {"des", "min", "max", "pl", "ref", "del", "guar", "en", "tmp", "mode"};

        add(&o, "cppc osc: n=%u w0=0x%08x w1=0x%08x w2=0x%08x w3=0x%08x\n", s->cppc_osc_n, s->cppc_osc_w[0], s->cppc_osc_w[1], s->cppc_osc_w[2],
            s->cppc_osc_w[3]);
        add(&o, "cppc regs:");
        for (u32 d = 0; d < 2; d++) {
            const u32 *n = d ? s->cppc_reg_wr : s->cppc_reg_rd;
            bool some = false;

            add(&o, d ? " wr[" : " rd[");
            for (u32 r = 0; r < 10; r++) {
                if (!n[r])
                    continue;
                add(&o, some ? " %s=%u" : "%s=%u", reg[r], n[r]);
                some = true;
            }
            add(&o, some ? "]" : "-]");
        }
        add(&o, "\n");
    }
    add(&o, "cppc guaranteed MHz c0=%u c1=%u c2=%u guard=%s\n", s->cppc_guaranteed[0], s->cppc_guaranteed[1], s->cppc_guaranteed[2],
        mode_name(s->guard_mode));
    for (u32 i = 0; i < CPUPERF_STATUS_CPUS && i < s->cppc_ncpu; i++) {
        u32 f = s->cppc_flags[i];

        add(&o, "cpu%u c%u en=%u desired=%u min=%u max=%u pl=%u\n", i, (u32)s->cppc_cluster[i], f & 1u, s->cppc_desired[i], s->cppc_min[i],
            s->cppc_max[i], (f >> 1) & 3u);
    }
    for (u32 c = 0; c < CPUPERF_NCLUSTERS; c++) {
        add(&o, "cluster c%u request", c);
        if (s->ca_req[c] == 0xff)
            add(&o, " -");
        else
            add(&o, " idx=%u %uMHz", (u32)s->ca_req[c], s->ca_req_mhz[c]);
        if (s->ca_cur[c] == 0xff)
            add(&o, " applied=?\n");
        else
            add(&o, " applied idx=%u %uMHz\n", (u32)s->ca_cur[c], s->ca_cur_mhz[c]);
    }
    return o.len;
}

int dbg_cpuperf_read(u64 addr, struct cpuperf_status *out)
{
    const u64 at_seq = addr + __builtin_offsetof(struct cpuperf_status, seq);

    for (u32 t = 0; t < DBG_CPUPERF_RETRY; t++) {
        u32 before = 0, after = 0;

        if (dbg_mem_read(at_seq, &before, sizeof before))
            return DBG_CPUPERF_UNREADABLE;
        dbg_dmb();
        if (dbg_mem_read(addr, out, sizeof *out))
            return DBG_CPUPERF_UNREADABLE;
        dbg_dmb();
        if (dbg_mem_read(at_seq, &after, sizeof after))
            return DBG_CPUPERF_UNREADABLE;
        if (before == after && !(before & 1) && out->seq == before)
            return DBG_CPUPERF_OK;
    }
    return DBG_CPUPERF_BUSY;
}

size_t dbg_cpuperf_show(u64 addr, struct cpuperf_status *scratch, u32 gts_host, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};

    if (!cap)
        return 0;
    buf[0] = '\0';
    if (!addr) {
        add(&o, "cpuperf: not resident\n");
        return o.len;
    }
    switch (dbg_cpuperf_read(addr, scratch)) {
    case DBG_CPUPERF_OK:
        return dbg_cpuperf_format(scratch, gts_host, buf, cap);
    case DBG_CPUPERF_BUSY:
        add(&o, "cpuperf: busy\n");
        return o.len;
    default:
        add(&o, "cpuperf: unreadable\n");
        return o.len;
    }
}

size_t dbg_cpuperf_show_cppc(u64 addr, struct cpuperf_status *scratch, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};

    if (!cap)
        return 0;
    buf[0] = '\0';
    if (!addr) {
        add(&o, "cpuperf: not resident\n");
        return o.len;
    }
    switch (dbg_cpuperf_read(addr, scratch)) {
    case DBG_CPUPERF_OK:
        return dbg_cpuperf_format_cppc(scratch, buf, cap);
    case DBG_CPUPERF_BUSY:
        add(&o, "cpuperf: busy\n");
        return o.len;
    default:
        add(&o, "cpuperf: unreadable\n");
        return o.len;
    }
}
