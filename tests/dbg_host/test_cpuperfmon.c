// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_cpuperf.c: the text of `monitor cpuperf` (CPUPERF_GUARD=1 builds) from the seqlocked cpuperf status page (cpuperf_status.h).
 * The page is read through dbg_mem_read of fake_mem.c, the same guarded copy the monitor binding makes. The fake has no unmap, so every
 * test maps its own page at its own address. */
#include "dbg_test.h"
#include "dbg/dbg_cpuperf.h"
#include "dbg/dbg_mbox.h"
#include "cpuperf_boot.h"
#include "cpuperf_guard.h"
#include "cppc_model.h"
#include "cpuperf_policy.h"
#include "fake_mem.h"
#include <string.h>
#include <stdio.h>

/* a page as the service core leaves it in a guarded, armed L1 boot (values chosen for the test, not hardware facts) */
static void fill(struct cpuperf_status *s)
{
    memset(s, 0, sizeof *s);
    s->seq = 42;
    s->version = CPUPERF_STATUS_VERSION;
    s->build_flags = CPUPERF_BF_GUARD | CPUPERF_BF_PSC_WRITE | CPUPERF_BF_SMC_INIT_PROBE;
    s->owner = 1;
    s->smc_state = CPUPERF_SMC_INIT_OK;
    s->smc_shmem = 0x1234560000ULL;
    s->smc = (struct smc_engine_ctr){.sent = 10, .done = 9, .err = 0, .timeouts = 1, .late = 0, .stray = 2, .notif = 3, .full = 4, .crashed = 0, .perm = 0};
    s->smc_other_ep = 5;
    s->smc_src = 1; /* SMC_SESS_SRC_AFE */
    s->guard_mode = GUARD_NORMAL;
    s->guard_bad_mask = 0;
    s->guard_hard_entries = 0;
    s->guard_latched = 0;
    s->t_eff_mc = 45500;
    for (u32 i = 0; i < 8; i++) {
        s->sensor_mc[i] = CPUPERF_ST_MC_UNKNOWN;
        s->sensor_age_ms[i] = CPUPERF_ST_AGE_UNKNOWN;
    }
    s->sensor_mc[0] = 45500;
    s->sensor_age_ms[0] = 12;
    s->sensor_mc[1] = 44000;
    s->sensor_age_ms[1] = 7;
    s->fan_rpm_m[0] = 1200000;
    s->fan_rpm_m[1] = CPUPERF_ST_MC_UNKNOWN;
    s->cap[0] = s->cap[1] = s->cap[2] = 4;
    s->cap[3] = GUARD_CAP_NONE;
    s->target[0] = 4;
    s->target[1] = 4;
    s->target[2] = 0;
    s->target[3] = CPUPERF_IDX_UNKNOWN;
    s->psc_last[0] = 0x6;
    s->psc_last[1] = 0x2000006ULL;
    s->psc_last[2] = 0x2;
    s->psc_idx[0] = 4;
    s->psc_idx[1] = 4;
    s->psc_idx[2] = 0;
    s->psc_idx[3] = CPUPERF_IDX_UNKNOWN;
    s->psc_mhz[0] = 2652;
    s->psc_mhz[1] = 2652;
    s->psc_mhz[2] = 1308;
    s->psc_writes[1] = 1;
    s->psc_busy[1] = 2;
    s->psc_reassert[1] = 3;
    s->psc_fault[2] = 1;
    s->would_write = 0;
    s->convention_ok = CPUPERF_CONVST_OK;
    s->convention_mhz = 2652;
    s->deadman = 0;
    s->svc_hb_ms = 123456;
    s->policy_why = CPF_OK;
    /* v13: the smooth controller */
    s->guard_target_mc = 106000;
    s->guard_err_mc = 3500;
    s->guard_pcap[0] = 12;
    s->guard_pcap[1] = 12;
    s->guard_pcap[2] = 8;
    s->guard_pbase[0] = s->guard_pbase[1] = 14;
    s->guard_pbase[2] = 18;
    s->guard_i_midx[0] = 2000;
    s->guard_i_midx[1] = 2000;
    s->guard_i_midx[2] = -500;
    s->guard_crit_ms = 1500;
}

static const char want_page[] =
    "cpuperf: build flags=0x07 owner=svc smc=init-ok:afe\n"
    "guard mode=NORMAL t_eff=45500 bad=0x0 hard=0 latched=0 bias=0 trip=none reaction=0"
    " target=106 err=3 ctrl=12/12/8 i=2/2/0 crit=1500ms\n"
    "c0 cap=4 target=4 psc=0x0000000000000006 idx=4 mhz=2652 writes=0 busy=0 reassert=0 fault=0\n"
    "c1 cap=4 target=4 psc=0x0000000002000006 idx=4 mhz=2652 writes=1 busy=2 reassert=3 fault=0\n"
    "c2 cap=4 target=0 psc=0x0000000000000002 idx=0 mhz=1308 writes=0 busy=0 reassert=0 fault=1\n"
    "would_write=0 convention=ok 2652 deadman=0 hb=123456\n"
    "launch=ok shmem=0x0000001234560000\n"
    "smc sent=10 done=9 err=0 timeouts=1 late=0 stray=2 notif=3 full=4 crashed=0 perm=0 other_ep=5\n"
    "sensors s0=45500/12ms s1=44000/7ms\n"
    "fans f0=1200000 f1=-\n";

TEST(cpuperfmon_format)
{
    static struct cpuperf_status s;
    char buf[2048];
    size_t n;

    fill(&s);
    n = dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK_EQ(n, strlen(buf));
    CHECK_STR(buf, want_page);
}

TEST(cpuperfmon_format_unknowns)
{
    static struct cpuperf_status s;
    char buf[2048];

    /* a page the boot owner left after `guard disarmed`: no service core, no round, no launch */
    fill(&s);
    s.build_flags = CPUPERF_BF_GUARD | CPUPERF_BF_SMC_INIT_PROBE | CPUPERF_BF_SMC_KEY_PROBE | CPUPERF_BF_HWPROBE;
    s.owner = 0;
    s.smc_state = CPUPERF_SMC_INIT_FAIL;
    s.smc_fail_step = 9; /* SMC_SESS_WINDOW */
    s.guard_mode = GUARD_DISARMED;
    s.t_eff_mc = INT32_MAX;
    s.guard_bad_mask = 0x3;
    for (u32 i = 0; i < 8; i++) {
        s.sensor_mc[i] = CPUPERF_ST_MC_UNKNOWN;
        s.sensor_age_ms[i] = CPUPERF_ST_AGE_UNKNOWN;
    }
    s.fan_rpm_m[0] = CPUPERF_ST_MC_UNKNOWN;
    for (u32 i = 0; i < 4; i++) {
        s.cap[i] = GUARD_CAP_NONE;
        s.target[i] = CPUPERF_IDX_UNKNOWN;
    }
    s.convention_ok = CPUPERF_CONVST_NONE;
    s.convention_mhz = 0;
    s.policy_why = CPF_NOT_ARMED;
    s.deadman = 1;
    for (u32 i = 0; i < 4; i++)
        s.psc_idx[i] = CPUPERF_IDX_UNKNOWN;
    s.guard_err_mc = CPUPERF_ST_MC_UNKNOWN; /* a bad round, as the publisher stores it */
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK_STR(buf, "cpuperf: build flags=0x1d owner=boot smc=init-fail:window\n"
                   "guard mode=DISARMED t_eff=bad bad=0x3 hard=0 latched=0 bias=0 trip=none reaction=0"
                   " target=106 err=-999 ctrl=12/12/8 i=2/2/0 crit=1500ms\n"
                   "c0 cap=none target=? psc=0x0000000000000006 idx=? mhz=? writes=0 busy=0 reassert=0 fault=0\n"
                   "c1 cap=none target=? psc=0x0000000002000006 idx=? mhz=? writes=1 busy=2 reassert=3 fault=0\n"
                   "c2 cap=none target=? psc=0x0000000000000002 idx=? mhz=? writes=0 busy=0 reassert=0 fault=1\n"
                   "would_write=0 convention=none 0 deadman=1 hb=123456\n"
                   "launch=not-armed shmem=0x0000001234560000\n"
                   "smc sent=10 done=9 err=0 timeouts=1 late=0 stray=2 notif=3 full=4 crashed=0 perm=0 other_ep=5\n"
                   "sensors none\n"
                   "fans f0=- f1=-\n");
    /* names of the other states and checks */
    s.smc_state = CPUPERF_SMC_DEAD;
    s.owner = 7;
    s.guard_mode = 9;
    s.convention_ok = CPUPERF_CONVST_FREQ;
    s.convention_mhz = 2733;
    s.policy_why = 99;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "owner=? smc=dead\n") != NULL);
    CHECK(strstr(buf, "guard mode=? ") != NULL);
    CHECK(strstr(buf, "convention=freq 2733 ") != NULL);
    CHECK(strstr(buf, "launch=? ") != NULL);
    s.smc_state = CPUPERF_SMC_INIT_FAIL;
    s.smc_fail_step = 42;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "smc=init-fail:42\n") != NULL);
    s.smc_state = CPUPERF_SMC_OFF;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "smc=off\n") != NULL);
}

/* status page v2 (plan BS-5): smc_src is the last field, the init-ok text names the session source, init-fail names the why of
 * smc_session.h (enum smc_sess_why, ten names; check_smc_session.sh W7 compares this list with smc_sess_why_str's table) */
TEST(cpuperfmon_status_v2_session)
{
    static struct cpuperf_status s;
    char buf[2048];
    static const char *const why[] = {"ok", "taken", "afe-off", "afe-fail", "afe-busy", "region", "mbox", "send", "timeout", "window"};
    char want[48];

    CHECK(CPUPERF_STATUS_VERSION >= 2); /* v3 (plan BU4-3) appends the G-TS fields after smc_src */
    CHECK(offsetof(struct cpuperf_status, smc_src) > offsetof(struct cpuperf_status, policy_why));
    fill(&s);
    CHECK_EQ(s.version, CPUPERF_STATUS_VERSION);
    s.smc_src = 2; /* SMC_SESS_SRC_OWN */
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "owner=svc smc=init-ok:own\n") != NULL);
    s.smc_src = 0; /* SMC_SESS_SRC_NONE */
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "smc=init-ok:?\n") != NULL);
    s.smc_src = 3;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "smc=init-ok:?\n") != NULL);
    s.smc_state = CPUPERF_SMC_INIT_FAIL;
    for (u32 i = 0; i < 10; i++) {
        s.smc_fail_step = i;
        dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
        snprintf(want, sizeof want, "smc=init-fail:%s\n", why[i]);
        CHECK(strstr(buf, want) != NULL);
    }
    s.smc_fail_step = 10; /* the first number past the table */
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "smc=init-fail:10\n") != NULL);
    /* the source is irrelevant on a failure */
    s.smc_src = 2;
    s.smc_fail_step = 9;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "smc=init-fail:window\n") != NULL);
}

TEST(cpuperfmon_small_buffer)
{
    static struct cpuperf_status s;
    char buf[40];
    size_t n;

    fill(&s);
    memset(buf, 'x', sizeof buf);
    n = dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(n < sizeof buf);
    CHECK_EQ(n, strlen(buf));
    CHECK(strncmp(buf, want_page, n) == 0);
    CHECK_EQ(dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, 0), 0);
}

#define PAGE_OK 0x7f0000000ULL
#define PAGE_ODD 0x7f0010000ULL
#define PAGE_FLIP 0x7f0020000ULL
#define PAGE_FAULT 0x7f0030000ULL

static struct cpuperf_status page_ok, page_odd, page_flip;
static bool mapped;

/* every page once: the fake has no unmap */
static void setup(void)
{
    if (mapped)
        return;
    mapped = true;
    fill(&page_ok);
    fill(&page_odd);
    page_odd.seq = 43; /* a writer that never finishes */
    fill(&page_flip);
    fake_mem_map(PAGE_OK, &page_ok, sizeof page_ok);
    fake_mem_map(PAGE_ODD, &page_odd, sizeof page_odd);
    fake_mem_map(PAGE_FLIP, &page_flip, sizeof page_flip);
    fake_mem_fault(PAGE_FAULT, sizeof(struct cpuperf_status));
}

TEST(cpuperfmon_show_reads_page)
{
    static struct cpuperf_status scratch;
    char buf[2048];
    u64 w;

    setup();
    w = fake_mem_writes;
    dbg_cpuperf_show(PAGE_OK, &scratch, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK_STR(buf, want_page);
    CHECK_EQ(fake_mem_writes, w); /* read-only */
}

TEST(cpuperfmon_not_resident)
{
    static struct cpuperf_status scratch;
    char buf[128];

    dbg_cpuperf_show(0, &scratch, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK_STR(buf, "cpuperf: not resident\n");
}

static u32 reads;
static void count_reads(u64 addr, u64 len, void *ctx)
{
    (void)addr;
    (void)len;
    (void)ctx;
    reads++;
}

TEST(cpuperfmon_busy)
{
    static struct cpuperf_status scratch;
    char buf[128];

    setup();
    reads = 0;
    fake_mem_read_hook(count_reads, NULL);
    dbg_cpuperf_show(PAGE_ODD, &scratch, DBG_GTS_HOST_SVC, buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_STR(buf, "cpuperf: busy\n");
    CHECK_EQ(reads, 3u * DBG_CPUPERF_RETRY); /* seq, copy, seq per attempt, then give up */
}

/* the writer moves seq under every copy: before == after never holds */
static void flip(u64 addr, u64 len, void *ctx)
{
    (void)ctx;
    if (addr == PAGE_FLIP && len == sizeof page_flip)
        page_flip.seq += 2;
}

TEST(cpuperfmon_busy_seq_moves)
{
    static struct cpuperf_status scratch;
    char buf[128];

    setup();
    fake_mem_read_hook(flip, NULL);
    dbg_cpuperf_show(PAGE_FLIP, &scratch, DBG_GTS_HOST_SVC, buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_STR(buf, "cpuperf: busy\n");
}

/* the writer starts a new update after the copy: the copy matches the first seq read, the second seq read differs */
#define PAGE_LATE 0x7f0040000ULL
static struct cpuperf_status page_late;
static u32 late_seq_reads;
static void late(u64 addr, u64 len, void *ctx)
{
    (void)ctx;
    if (addr == PAGE_LATE && len == sizeof(u32) && (late_seq_reads++ & 1))
        page_late.seq += 2; /* before every second seq read of an attempt */
}

TEST(cpuperfmon_busy_seq_after_copy)
{
    static struct cpuperf_status scratch;
    char buf[128];

    fill(&page_late);
    fake_mem_map(PAGE_LATE, &page_late, sizeof page_late);
    late_seq_reads = 0;
    fake_mem_read_hook(late, NULL);
    dbg_cpuperf_show(PAGE_LATE, &scratch, DBG_GTS_HOST_SVC, buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_STR(buf, "cpuperf: busy\n");
}

TEST(cpuperfmon_unreadable)
{
    static struct cpuperf_status scratch;
    char buf[128];

    setup();
    dbg_cpuperf_show(PAGE_FAULT, &scratch, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK_STR(buf, "cpuperf: unreadable\n");
}

TEST(cpuperfmon_read_result)
{
    static struct cpuperf_status scratch;

    setup();
    CHECK_EQ(dbg_cpuperf_read(PAGE_OK, &scratch), DBG_CPUPERF_OK);
    CHECK_EQ(scratch.convention_mhz, 2652);
    CHECK_EQ(dbg_cpuperf_read(PAGE_ODD, &scratch), DBG_CPUPERF_BUSY);
    CHECK_EQ(dbg_cpuperf_read(PAGE_FAULT, &scratch), DBG_CPUPERF_UNREADABLE);
}

/* the gts line names the host from the mailbox word, not a fixed text (the sweep runs on the main core in hold/menu/probe and on the service core after launch) */
TEST(mon_cpuperf_gts_host_name)
{
    static struct cpuperf_status s;
    char buf[2048];

    fill(&s);
    s.build_flags |= CPUPERF_BF_TSENS;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_MAIN, buf, sizeof buf);
    CHECK(strstr(buf, " host=main\n") != NULL);
    CHECK(strstr(buf, " host=svc") == NULL);
    dbg_cpuperf_format(&s, DBG_GTS_HOST_NONE, buf, sizeof buf);
    CHECK(strstr(buf, " host=none-yet\n") != NULL);
    dbg_cpuperf_format(&s, 77, buf, sizeof buf);
    CHECK(strstr(buf, " host=none-yet\n") != NULL);
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, " host=svc\n") != NULL);
    dbg_cpuperf_format(&s, DBG_GTS_HOST_TICK, buf, sizeof buf);
    CHECK(strstr(buf, " host=tick\n") != NULL);
}

/* T13 review M1: 'service core present' is an EL1 launch whose input_handover returned >= 0, not a picked core */
TEST(cpuperfboot_svc_running)
{
    CHECK_EQ(cpuperf_svc_running(true, 0), true);
    CHECK_EQ(cpuperf_svc_running(true, 3), true);
    CHECK_EQ(cpuperf_svc_running(true, -1), false);  /* handover failed: mtp not in RUN, core busy, timeout */
    CHECK_EQ(cpuperf_svc_running(false, 0), false);  /* legacy EL2 launch: no service core ever runs */
    CHECK_EQ(cpuperf_svc_running(false, -1), false);
}

/* status page v3 (plan BU4-3, task B8-GUARD): one G-TS line at the end, only with version >= 3 and CPUPERF_BF_TSENS (bit 6; the
 * plan's bit 5 is CPUPERF_BF_TICK_HOST); slots 0..2 of sensor_mc are the clusters MACC0, MACC1, PACC */
TEST(mon_cpuperf_gts_line)
{
    static struct cpuperf_status s;
    char buf[2048];
    const char *line = "cpuperf gts state=reading rounds=7 fresh=0x5 mc=58109,?,56625 why=none dead_pa=0x0000000000000000 host=svc\n";
    size_t n;

    CHECK_EQ(CPUPERF_STATUS_VERSION, 13);
    CHECK_EQ(CPUPERF_BF_TSENS, 1u << 6);
    CHECK(offsetof(struct cpuperf_status, gts_state) > offsetof(struct cpuperf_status, smc_src));
    CHECK(offsetof(struct cpuperf_status, ca_req) >= offsetof(struct cpuperf_status, psc_mhz) + sizeof(u32[4])); /* v5 appends after v4 */
    CHECK(offsetof(struct cpuperf_status, cppc_osc_n) >= offsetof(struct cpuperf_status, cppc_flags) + sizeof(u32[18])); /* v6 appends after v5 */
    CHECK(offsetof(struct cpuperf_status, fan_state) >= offsetof(struct cpuperf_status, ca_hwlim) + sizeof(u32[4])); /* v8 appends after v7 */
    CHECK(offsetof(struct cpuperf_status, fan_md) >= offsetof(struct cpuperf_status, fan_polls) + sizeof(u32)); /* v10 appends after v9 */
    CHECK(offsetof(struct cpuperf_status, bias_ms) >= offsetof(struct cpuperf_status, fan_emg) + sizeof(u32)); /* v12 appends after v10 */
    CHECK(offsetof(struct cpuperf_status, guard_target_mc) == offsetof(struct cpuperf_status, trip_ms) + sizeof(u64)); /* v13 appends right after v12 */
    CHECK(sizeof(struct cpuperf_status) - (offsetof(struct cpuperf_status, pad_v13) + sizeof(u32)) < 8); /* only tail padding behind the last field */
    CHECK(offsetof(struct cpuperf_status, bias_mc) >= offsetof(struct cpuperf_status, gts_dead_pa) + sizeof(u64));
    fill(&s);
    s.build_flags |= CPUPERF_BF_TSENS;
    s.gts_state = 1;
    s.gts_rounds = 7;
    s.gts_fresh_mask = 0x5;
    s.sensor_mc[0] = 58109;
    s.sensor_mc[1] = CPUPERF_ST_MC_UNKNOWN;
    s.sensor_mc[2] = 56625;
    n = dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK_EQ(n, strlen(buf));
    CHECK(n > strlen(line));
    CHECK_STR(buf + n - strlen(line), line); /* the last line */
    CHECK(strstr(buf, "fans f0=1200000 f1=-\ncpuperf gts ") != NULL);
    s.gts_state = 2;
    s.gts_why = 2;
    s.gts_dead_pa = 0x212ee4000ULL;
    s.gts_fresh_mask = 0;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "cpuperf gts state=dead rounds=7 fresh=0x0 mc=58109,?,56625 why=serror dead_pa=0x0000000212ee4000 host=svc\n") != NULL);
    s.gts_state = 0;
    s.gts_why = 1;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "cpuperf gts state=idle ") != NULL);
    CHECK(strstr(buf, " why=fault ") != NULL);
    s.gts_state = 9;
    s.gts_why = 9;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "cpuperf gts state=? ") != NULL);
    CHECK(strstr(buf, " why=? ") != NULL);
    /* page v2, or bit 6 clear: no gts line, the rest unchanged */
    s.version = 2;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "cpuperf gts") == NULL);
    s.version = 3;
    s.build_flags &= ~CPUPERF_BF_TSENS;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "cpuperf gts") == NULL);
}

/* CTRL and EMERG say why the caps are where they are; NORMAL prints no such line */
TEST(mon_cpuperf_ctrl_why)
{
    static struct cpuperf_status s;
    char buf[2048];

    fill(&s);
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "guard why=") == NULL);
    s.guard_mode = GUARD_CTRL;
    s.t_eff_mc = 106000;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "guard why=CTRL smooth PI to 106C: down <=1 idx per 500ms, up <=1 per 1000ms, floor idx 8/8/8") != NULL);
    s.guard_mode = GUARD_EMERG;
    s.t_eff_mc = 111000;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "guard why=EMERG t_eff>=110C: one idx down per 200 ms below the floor, never a jump; t_eff>=115C for 2 s -> idx 0") != NULL);
}

/* v4 (CPUPERF_RAISE): the guard line carries the test bias and the last trip, the cluster lines the index and speed of the PSC word */
TEST(mon_cpuperf_v4_bias_trip_idx)
{
    static struct cpuperf_status s;
    char buf[2048];

    fill(&s);
    s.bias_mc = -35000;
    s.trip_mode = GUARD_CTRL;
    s.trip_round = 12;
    s.trip_t_mc = 92500;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "latched=0 bias=-35000 trip=CTRL round=12 t=92500") != NULL);
    s.trip_mode = GUARD_EMERG;
    s.trip_t_mc = INT32_MAX;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, " trip=EMERG round=12 t=bad") != NULL);
    s.trip_mode = GUARD_NORMAL; /* an entry into NORMAL is no trip */
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, " trip=none") != NULL);
    s.trip_mode = GUARD_CTRL; /* T5: reaction = trip_ms - bias_ms, 0 when either is unset */
    s.bias_ms = 1000;
    s.trip_ms = 2300;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, " reaction=1300 ") != NULL);
    s.trip_ms = 0;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, " reaction=0 ") != NULL);
    s.bias_ms = s.trip_ms = 0;
    s.trip_mode = GUARD_NORMAL;
    /* a version-3 page has none of it: idx and mhz unknown, bias 0, no trip */
    s.version = 3;
    s.bias_mc = 5;
    s.trip_mode = GUARD_EMERG;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "bias=0 trip=none\n") != NULL);
    CHECK(strstr(buf, "idx=? mhz=? writes=0") != NULL);
    /* a busy word keeps its index (the word is printed with it) and an unknown one says so */
    s.version = CPUPERF_STATUS_VERSION;
    s.psc_idx[2] = CPUPERF_IDX_UNKNOWN;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "psc=0x0000000000000002 idx=? mhz=? ") != NULL);
}

/* version 5 (native CPU frequency control): the CPPC applier line after each cluster line, and `cpuperf cppc` */
static void fill_cppc(struct cpuperf_status *s)
{
    fill(s);
    s->build_flags |= CPUPERF_BF_CPPC;
    for (u32 c = 0; c < 4; c++)
        s->ca_req[c] = s->ca_want[c] = s->ca_cap[c] = s->ca_cur[c] = 0xff;
    s->ca_req[0] = 14;
    s->ca_req_mhz[0] = 4380;
    s->ca_want[0] = 14;
    s->ca_cur[0] = 12;
    s->ca_cur_mhz[0] = 4284;
    s->ca_state[0] = 1;
    s->ca_taken[0] = 3;
    s->ca_stores[0] = 4;
    s->ca_raises[0] = 3;
    s->ca_parks[0] = 1;
    s->ca_status[0] = 0x18c;
    s->ca_req[2] = 18;
    s->ca_req_mhz[2] = 4512;
    s->ca_want[2] = 8;
    s->ca_cap[2] = 8;
    s->ca_cur[2] = 8;
    s->ca_cur_mhz[2] = 3648;
    s->ca_refused[2] = 1;
    s->ca_noop[2] = 2;
    s->ca_status[2] = 0x14a;
    s->cppc_present = 1;
    s->cppc_ncpu = 2;
    s->cppc_reads = 11;
    s->cppc_writes = 7;
    s->cppc_retry = 1;
    s->cppc_guaranteed[0] = 3696;
    s->cppc_guaranteed[1] = 3696;
    s->cppc_guaranteed[2] = 3648;
    s->cppc_cluster[0] = 0;
    s->cppc_cluster[1] = 2;
    s->cppc_desired[0] = 4380;
    s->cppc_min[0] = 1344;
    s->cppc_max[0] = 4380;
    s->cppc_flags[0] = 1;
    s->cppc_desired[1] = 0;
    s->cppc_min[1] = 1308;
    s->cppc_max[1] = 4512;
    s->cppc_flags[1] = 1 | 2;
    s->cppc_osc_n = 5;
    s->cppc_osc_w[0] = 1; /* one evaluation */
    s->cppc_osc_w[1] = 0xffffffffu;
    s->cppc_osc_w[2] = 0x4060;
    s->cppc_osc_w[3] = 0x11;
    s->cppc_reg_rd[CPPC_ACCT_REF_CTR] = 9; /* indices of cppc_model.h CPPC_ACCT_*, mirrored by name in the formatter */
    s->cppc_reg_rd[CPPC_ACCT_DESIRED] = 2;
    s->cppc_reg_wr[CPPC_ACCT_ENABLE] = 1;
    s->cppc_reg_wr[CPPC_ACCT_GUARD_MODE] = 3;
}

TEST(cpuperfmon_v5_applier_lines)
{
    struct cpuperf_status s;
    char buf[4096];

    fill_cppc(&s);
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "c0 cppc req=14(4380MHz) want=14 applied=12(4284MHz) cap=- taken=3 refused=0 hwlim=0 stores=4(up 3 down 0 park 1 noop 0) state=verify status=0x18c\n") != NULL);
    CHECK(strstr(buf, "c1 cppc req=- want=- applied=? cap=- taken=0 refused=0 hwlim=0 stores=0(up 0 down 0 park 0 noop 0) state=idle status=0x0\n") != NULL);
    CHECK(strstr(buf, "c2 cppc req=18(4512MHz) want=8 applied=8(3648MHz) cap=8 taken=0 refused=1 hwlim=0 stores=0(up 0 down 0 park 0 noop 2) state=idle status=0x14a\n") != NULL);
    /* the old lines are intact and the CPPC line follows its cluster line */
    CHECK(strstr(buf, "fault=1\nc2 cppc") != NULL);
    /* a page of a build without the applier prints nothing of it */
    fill(&s);
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "cppc") == NULL);
}

/* the page holds 18 CPPC rows: cpu16 and cpu17 are printed, and nothing past the 18th */
TEST(cpuperfmon_cppc_dump_18_cpus)
{
    static struct cpuperf_status s;
    char buf[4096];

    fill_cppc(&s);
    s.cppc_ncpu = 18;
    for (u32 i = 2; i < 18; i++) {
        s.cppc_cluster[i] = i < 6 ? 0 : i < 12 ? 1 : 2;
        s.cppc_flags[i] = 1;
    }
    s.cppc_desired[17] = 4512;
    s.cppc_min[17] = 1308;
    s.cppc_max[17] = 4512;
    CHECK_EQ(sizeof(s.cppc_flags) / sizeof(s.cppc_flags[0]), 18);
    dbg_cpuperf_format_cppc(&s, buf, sizeof buf);
    CHECK(strstr(buf, "cpu16 c2 en=1 desired=0 min=0 max=0 pl=0\n") != NULL);
    CHECK(strstr(buf, "cpu17 c2 en=1 desired=4512 min=1308 max=4512 pl=0\n") != NULL);
    CHECK(strstr(buf, "cpu18") == NULL);
    s.cppc_ncpu = 40; /* a page that claims more than the arrays hold prints no row past them */
    dbg_cpuperf_format_cppc(&s, buf, sizeof buf);
    CHECK(strstr(buf, "cpu17 c2") != NULL && strstr(buf, "cpu18") == NULL);
}

TEST(cpuperfmon_v5_cppc_dump)
{
    struct cpuperf_status s;
    char buf[4096];

    fill_cppc(&s);
    dbg_cpuperf_format_cppc(&s, buf, sizeof buf);
    CHECK_STR(buf,
              "cppc: window live cpus=2 reads=11 writes=7 retry=1 bad_access=0 ro_writes=0\n"
              "cppc osc: n=5 w0=0x00000001 w1=0xffffffff w2=0x00004060 w3=0x00000011\n"
              "cppc regs: rd[des=2 ref=9] wr[en=1 mode=3]\n"
              "cppc guaranteed MHz c0=3696 c1=3696 c2=3648 guard=NORMAL\n"
              "cpu0 c0 en=1 desired=4380 min=1344 max=4380 pl=0\n"
              "cpu1 c2 en=1 desired=0 min=1308 max=4512 pl=1\n"
              "cluster c0 request idx=14 4380MHz applied idx=12 4284MHz\n"
              "cluster c1 request - applied=?\n"
              "cluster c2 request idx=18 4512MHz applied idx=8 3648MHz\n");
    fill(&s); /* no applier: says so */
    dbg_cpuperf_format_cppc(&s, buf, sizeof buf);
    CHECK(strstr(buf, "cppc: not served") != NULL);
    fill_cppc(&s);
    s.version = 4;
    dbg_cpuperf_format_cppc(&s, buf, sizeof buf);
    CHECK(strstr(buf, "cppc: not served") != NULL);
    /* a v5 page has no osc or register accounting: its lines are not printed, the rest is */
    fill_cppc(&s);
    s.version = 5;
    dbg_cpuperf_format_cppc(&s, buf, sizeof buf);
    CHECK(strstr(buf, "cppc: window live") != NULL && strstr(buf, "cppc osc") == NULL && strstr(buf, "cppc regs") == NULL);
    /* nothing touched: the osc line says n=0 and the register line shows empty brackets */
    fill_cppc(&s);
    memset(&s.cppc_osc_n, 0, sizeof s.cppc_osc_n + sizeof s.cppc_osc_w);
    memset(s.cppc_reg_rd, 0, sizeof s.cppc_reg_rd);
    memset(s.cppc_reg_wr, 0, sizeof s.cppc_reg_wr);
    dbg_cpuperf_format_cppc(&s, buf, sizeof buf);
    CHECK(strstr(buf, "cppc osc: n=0 w0=0x00000000 w1=0x00000000 w2=0x00000000 w3=0x00000000\ncppc regs: rd[-] wr[-]\n") != NULL);
}

TEST(cpuperfmon_v8_fans_line)
{
    static struct cpuperf_status s;
    char buf[4096];

    fill(&s);
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "fans f0=1200000 f1=-\n") != NULL); /* no fan controller: the old line */
    s.version = CPUPERF_STATUS_VERSION;
    CHECK(strstr(buf, "fans f0=1200000 f1=-\n") != NULL);
    s.build_flags |= CPUPERF_BF_FANS;
    s.fan_state = 1; /* idle: the line is there anyway, with the reason */
    s.fan_why = 1;
    s.fan_ac_m[0] = s.fan_ac_m[1] = s.fan_tg_m[0] = s.fan_tg_m[1] = s.fan_want_m[0] = s.fan_want_m[1] = s.fan_mn_m[0] = s.fan_mn_m[1] = s.fan_mx_m[0] = s.fan_mx_m[1] = CPUPERF_ST_MC_UNKNOWN;
    s.fan_t_mc = INT32_MAX;
    s.fan_md[0] = s.fan_md[1] = INT32_MIN; /* the registers were not read yet */
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "fans mode=auto f0=-/- f1=-/- md=-/- t=bad state=auto st=idle why=no-engine polls=0 max=0 want=-1/-1 mn=-1/-1 mx=-1/-1 w=0 r=0 err=0 rb=0\n") != NULL);
    s.fan_why = 0;
    s.fan_polls = 77;
    s.fan_state = 3; /* run */
    s.fan_mode = 1;
    s.fan_manual_mask = s.fan_present_mask = 3;
    s.fan_t_mc = 62300;
    s.fan_ac_m[0] = 2400000; s.fan_tg_m[0] = 2380000;
    s.fan_ac_m[1] = CPUPERF_ST_MC_UNKNOWN; s.fan_tg_m[1] = 2400000;
    s.fan_want_m[0] = 2380000; s.fan_want_m[1] = 2400000;
    s.fan_mn_m[0] = s.fan_mn_m[1] = 1350000;
    s.fan_mx_m[0] = 5349000; s.fan_mx_m[1] = 5777000;
    s.fan_writes = 3; s.fan_reads = 12;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    s.fan_md[0] = 1; s.fan_md[1] = 0;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "fans mode=curve f0=2400/2380 f1=-/2400 md=1/0 t=62 state=manual st=run why=none polls=77 max=0 want=2380/2400 mn=1350/1350 mx=5349/5777 w=3 r=12 err=0 rb=0\n") != NULL);
    s.fan_mode = 0; s.fan_emg = 1; /* the default mode with the early override engaged */
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "fans mode=early f0=2400/2380 f1=-/2400 md=1/0 t=62 state=manual") != NULL);
    s.fan_emg = 0;
    s.fan_mode = 2; s.fan_t_mc = INT32_MAX; s.fan_manual_mask = 1; s.fan_state = 4;
    dbg_cpuperf_format(&s, DBG_GTS_HOST_SVC, buf, sizeof buf);
    CHECK(strstr(buf, "fans mode=max ") != NULL && strstr(buf, "t=bad state=mixed st=fail why=none") != NULL);
}
