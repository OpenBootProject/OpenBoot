// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_gpudiag.h"
#include "agx_gpudiag_job.h"
#include "../../win/gpu/agxumd/agx_submit_abi.h"
#include "agx_churn.h"
#include "agx_crash.h"
#include "agx_regs.h"

/* Firmware-side hang diagnostics (core/agx_gpudiag.c): the text sink, the crash log, the ring tail (wrapping, consumed / unconsumed marks, garbage indexes), the ring set counters,
 * the queue state and the whole report over a scripted device. Everything read only: the tests check that no register write and no ring-index store happens. */

static fake_os f;
static struct agx_gpu g;
static uint8_t crashbuf[AGX_CRASH_BYTES] __attribute__((aligned(16)));
static uint8_t t1[0x12728 + 64] __attribute__((aligned(16)));
static uint8_t t2[0x5000] __attribute__((aligned(16)));
static uint8_t evdata[2][0x100 * AGX_FWRING_ENTRY] __attribute__((aligned(16)));
static uint32_t evhdr[2][16] __attribute__((aligned(64)));
static char out[AGX_DIAG_BYTES];
static unsigned mapped, unmapped;

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static void *map_crash(agx_os *os, uint64_t pa, size_t bytes)
{
    (void)os;
    (void)bytes;
    mapped++;
    return pa == 0x100025e0000ull ? crashbuf : NULL;
}

static void unmap_crash(agx_os *os, void *va, size_t bytes)
{
    (void)os;
    (void)va;
    (void)bytes;
    unmapped++;
}

static void crash_present(void)
{
    uint8_t *cl = crashbuf;

    memset(cl, 0, sizeof crashbuf);
    put32(cl, 0x434c4845); put32(cl + 4, 0x303); put32(cl + 8, 0x9c0); put32(cl + 12, 0x804);
    put32(cl + 0x20, 0x43766572); put32(cl + 0x28, 0x300); put32(cl + 0x2c, 0x80);
    memcpy(cl + 0x40, "RTKit_OS-3514.60.8", 18);
    put32(cl + 0xc0, 0x43726738); put32(cl + 0xc8, 0x401); put32(cl + 0xcc, 0x360);
    put32(cl + 0x1d8, 0x0001a9c8); put32(cl + 0x1dc, 0xfffffc00);
    put32(cl + 0x1c8, 0x0001ab40); put32(cl + 0x1cc, 0x63d03000);
    put32(cl + 0x400, 0x001030e8); put32(cl + 0x404, 0xfffffc04); put32(cl + 0x410, 0x96000006);
}

static void setup(void)
{
    fake_os_init(&f);
    f.os.map_phys = map_crash;
    f.os.unmap_phys = unmap_crash;
    mapped = unmapped = 0;
    memset(&g, 0, sizeof g);
    memset(t1, 0, sizeof t1);
    memset(t2, 0, sizeof t2);
    memset(evdata, 0, sizeof evdata);
    memset(evhdr, 0, sizeof evhdr);
    memset(crashbuf, 0xef, sizeof crashbuf);
    g.dev.os = &f.os;
    g.dev.asc_base = 0x2302600000ull;
    g.dev.gfx_base = 0x2300000000ull;
    g.fw.res[AGX_FWRES_T1].va = t1;
    g.fw.res[AGX_FWRES_T2].va = t2;
    g.fw.t2_off[AGX_FWINIT_T2_E730] = 0;
    g.fw.res[AGX_FWRES_T2].pa = 0x4000000;
    g.fw.t2_off[16] = 0x100000;
    g.fw.t2_off[20] = 0x200000;
    g.fwr.bound = 1;
    g.fwr.ring[AGX_FWR_EVENT] = (struct agx_fwring){.hdr = evhdr[0], .data = evdata[0], .slots = 0x100};
}

static void post(unsigned role, uint32_t type, uint32_t tag)
{
    struct agx_fwring *r = role ? &g.fwr1.ring[AGX_FWR_EVENT] : &g.fwr.ring[AGX_FWR_EVENT];
    uint32_t w = r->hdr[8];
    uint32_t e[AGX_FWRING_DWORDS] = {0};

    e[0] = type;
    e[1] = tag;
    e[17] = 0xe0000000u | tag;
    memcpy((uint8_t *)r->data + (size_t)w * AGX_FWRING_ENTRY, e, AGX_FWRING_ENTRY);
    r->hdr[8] = (w + 1) % r->slots;
}

static int has(const char *hay, const char *needle) { return strstr(hay, needle) != NULL; }

TEST(sink_formats_numbers_and_truncates_without_overrun) {
    char b[24];
    struct agx_dsink s;

    agx_dsink_init(&s, b, sizeof b);
    agx_dsink_dec(&s, 0);
    agx_dsink_ch(&s, ' ');
    agx_dsink_dec(&s, 18446744073709551615ull);
    CHECK(!s.trunc); /* 1 + 1 + 20 = 22 characters fit in the 23 a 24-byte buffer holds */
    agx_dsink_ch(&s, 'x');
    agx_dsink_ch(&s, 'y');
    CHECK(s.trunc);
    CHECK_EQ(strlen(b), 23);
    agx_dsink_init(&s, b, sizeof b);
    agx_dsink_hex(&s, 0, 0);
    agx_dsink_ch(&s, ' ');
    agx_dsink_hex(&s, 0xab, 4);
    agx_dsink_ch(&s, ' ');
    agx_dsink_hex(&s, 0x123456789ull, 0);
    CHECK_STR(b, "0x0 0x00ab 0x123456789");
    CHECK(!s.trunc);
    agx_dsink_str(&s, "xxxxxxxxxx");
    CHECK(s.trunc);
    CHECK(strlen(b) < sizeof b);
    agx_dsink_init(&s, NULL, 0);
    agx_dsink_str(&s, "x"); /* no buffer: nothing written, no crash */
    CHECK(s.trunc);
}

TEST(crash_log_cases) {
    struct agx_dsink s;

    /* no offer */
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_crash(&s, "fw0", 0, NULL, 0);
    CHECK(has(out, "GPUDIAG crash fw0: no crash buffer was offered"));
    /* offered but not mappable */
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_crash(&s, "fw0", 0x1234, NULL, 0);
    CHECK(has(out, "could not be read"));
    CHECK(has(out, "0x1234"));
    /* the fill: no header */
    memset(crashbuf, 0xef, sizeof crashbuf);
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_crash(&s, "fw1", 0x100025e0000ull, crashbuf, 0x40);
    CHECK(has(out, "fw1: no CLHE header"));
    CHECK(has(out, "0xefefefef 0xefefefef"));
    /* a crash with a register section */
    crash_present();
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_crash(&s, "fw0", 0x100025e0000ull, crashbuf, AGX_CRASH_BYTES);
    CHECK(has(out, "CLHE at 0x100025e0000 version=771 size=0x9c0 flags=0x804"));
    CHECK(has(out, "FIRMWARE CRASHED pc=0xfffffc000001a9c8"));
    CHECK(has(out, "esr=0x96000006"));
    CHECK(has(out, "text: RTKit_OS-3514.60.8"));
    CHECK(has(out, "crash fw0 +0x000: 0x434c4845 0x00000303"));
    /* a header without a register section is a header, not a crash */
    memset(crashbuf + 0xc0, 0, 0x400);
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_crash(&s, "fw0", 0x100025e0000ull, crashbuf, AGX_CRASH_BYTES);
    CHECK(has(out, "header present, no register section"));
    CHECK(!has(out, "FIRMWARE CRASHED"));
    /* garbage length: never a read past the buffer (the parser bounds every read; the dump stops at the limit) */
    crash_present();
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_crash(&s, "fw0", 0x100025e0000ull, crashbuf, 0x30);
    CHECK(has(out, "CLHE at"));
}

TEST(ring_tail_lists_newest_first_and_marks_unconsumed) {
    struct agx_fwring r = {.hdr = evhdr[0], .data = evdata[0], .slots = 0x100};
    struct agx_dsink s;

    setup();
    for (uint32_t i = 1; i <= 5; i++)
        post(0, 1, i);
    evhdr[0][0] = 3; /* the host acked three entries: two are unconsumed */
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_ring_tail(&s, "ev0", &r, 4);
    CHECK(has(out, "GPUDIAG ev0 ring: slots=256 read=3 write=5 consumed=0 proto_err=0 unconsumed=2"));
    CHECK(has(out, "GPUDIAG ev0[4]* t=1 0x00000005")); /* newest, unconsumed */
    CHECK(has(out, "GPUDIAG ev0[3]* t=1 0x00000004"));
    CHECK(has(out, "GPUDIAG ev0[2]  t=1 0x00000003")); /* consumed (the memory stays) */
    CHECK(has(out, "GPUDIAG ev0[1]  t=1 0x00000002"));
    CHECK(!has(out, "ev0[0]"));                          /* only 4 asked */
    CHECK(has(out, "0xe0000005"));                       /* all 18 dwords are printed */
    /* a young ring: the slots before slot 0 wrap to the end and are empty */
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_ring_tail(&s, "ev0", &r, 8);
    CHECK(has(out, "ev0[255]  (empty)"));
}

TEST(ring_tail_wraps_the_write_index_and_refuses_garbage_indexes) {
    struct agx_fwring r = {.hdr = evhdr[0], .data = evdata[0], .slots = 0x100};
    struct agx_dsink s;

    setup();
    evhdr[0][8] = 1; /* write just wrapped: the newest entry is slot 0, then 255, 254 */
    memset(evdata[0], 0, sizeof evdata[0]);
    put32(evdata[0], 7);
    put32(evdata[0] + 255 * AGX_FWRING_ENTRY, 4);
    put32(evdata[0] + 254 * AGX_FWRING_ENTRY, 6);
    evhdr[0][0] = 255;
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_ring_tail(&s, "ev0", &r, 3);
    CHECK(has(out, "unconsumed=2"));
    CHECK(has(out, "ev0[0]* t=7"));
    CHECK(has(out, "ev0[255]* t=4"));
    CHECK(has(out, "ev0[254]  t=6"));
    /* an index outside the ring: the header line says so and no entry is read */
    evhdr[0][8] = 0x1234;
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_ring_tail(&s, "ev0", &r, 3);
    CHECK(has(out, "an index is outside the ring: not walked"));
    CHECK(!has(out, "ev0[0]"));
    /* unbound */
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_ring_tail(&s, "ev1", NULL, 3);
    CHECK(has(out, "GPUDIAG ev1 ring: not bound"));
    /* the entry count is capped */
    agx_dsink_init(&s, out, sizeof out);
    evhdr[0][8] = 100;
    agx_diag_ring_tail(&s, "ev0", &r, 1000);
    CHECK(has(out, "ev0[69]"));
    CHECK(!has(out, "ev0[67]"));
}

TEST(ring_stats_print_the_counters_and_the_newest_fault_records) {
    struct agx_fwring_set set;
    struct agx_dsink s;

    memset(&set, 0, sizeof set);
    set.faults = 2;
    set.chan_errors = 1;
    set.restart_latched = 1;
    set.ev_type_n[1] = 40;
    set.ev_type_n[4] = 2;
    set.last_fault[0] = 4;
    set.last_fault[3] = 0xffffffffu;
    set.last_chan_err = (struct agx_fwr_chan_err){.kind = 3, .arg2 = 1, .stamp_idx = 0x20, .stamp_val = 0x5a5a1002};
    set.last_restart = (struct agx_fwr_restart){.fw_qword = 0x1122334455667788ull, .stamp_idx = 0xffffffffu};
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_ring_stats(&s, "ev0", &set);
    CHECK(has(out, "faults=2 chan_errors=1"));
    CHECK(has(out, "restart_latched=1"));
    CHECK(has(out, "types: 1x40 4x2"));
    CHECK(has(out, "last type-4: 0x00000004"));
    CHECK(has(out, "fw_qword0x1122334455667788"));
    CHECK(has(out, "last type-7: kind=3 arg2=1 stamp_idx=0x00000020 stamp_val=0x5a5a1002"));
    set.faults = set.chan_errors = 0;
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_ring_stats(&s, "ev0", &set);
    CHECK(!has(out, "last type-4"));
    CHECK(!has(out, "last type-7"));
}

TEST(queue_state_prints_the_channel_pages_and_the_pm_indicators) {
    static struct agx_rnd r;
    static uint8_t chta[0x1000], ch3d[0x1000], ta[0x2000], d3[0x3000], pms[0x1000];
    struct agx_dsink s;

    memset(&r, 0, sizeof r);
    r.allocated = 1;
    r.queues = 1;
    r.hw[0] = r.hw[1] = 1;
    r.job_n = 9;
    r.count[0] = 4;
    r.ts[1] = 3;
    r.val_ta = 0x5a5a1010;
    r.b[AGX_RB_CH_TA] = (struct agx_ksm_buf){.va = chta, .bytes = sizeof chta};
    r.b[AGX_RB_CH_3D] = (struct agx_ksm_buf){.va = ch3d, .bytes = sizeof ch3d};
    r.b[AGX_RB_TA] = (struct agx_ksm_buf){.va = ta, .bytes = sizeof ta};
    r.b[AGX_RB_3D] = (struct agx_ksm_buf){.va = d3, .bytes = sizeof d3};
    r.b[AGX_RB_PMS] = (struct agx_ksm_buf){.va = pms, .bytes = sizeof pms};
    memset(chta, 0, sizeof chta);
    put32(chta, 0xaaaa0001);
    put32(chta + 0x80, 0xbbbb0002);
    put32(ch3d + 0x84, 0xcccc0003);
    put32(ta + AGX_RND_TA_THR, 0x5a5a1010);
    put32(pms + AGX_RND_PM_S1 + 0x70, 0x11);
    put32(pms + AGX_RND_PM_S2 + 0x54, 0x22);
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_queue(&s, "slot 2 ctx 3", &r);
    CHECK(has(out, "GPUDIAG queue slot 2 ctx 3: allocated=1 queues=1 hw_ta=1 hw_3d=1 job_n=9 count_ta=4 count_3d=0"));
    CHECK(has(out, "val_ta=0x5a5a1010"));
    CHECK(has(out, "TA chan P +0x0: 0xaaaa0001"));
    CHECK(has(out, "TA chan H +0x80: 0xbbbb0002"));
    CHECK(has(out, "3D chan H +0x80: 0x00000000 0xcccc0003"));
    CHECK(has(out, "TA thr/tsq +0x1200: 0x5a5a1010"));
    CHECK(has(out, " S1+0x70=0x00000011 S2+0x54=0x00000022"));
    CHECK(has(out, "PM: S1+0x00=0x")); /* FWREC2.md Q1: the PB counters and the pending-reset flag */
    CHECK(has(out, " S1+0x14=0x") && has(out, " S1+0x1c=0x"));
    CHECK(has(out, "TA kick ts=0x0 (buffer not allocated)")); /* FWREC.md: no kick queue buffer: named, not read */
    {
        static uint8_t kq[0x200 * 256];

        memset(kq, 0, sizeof kq);
        r.last_ta_ts = 7;
        r.b[AGX_RB_KQ_TA] = (struct agx_ksm_buf){.va = kq, .bytes = sizeof kq};
        put32(kq + 6 * 0x200, 0x1a); /* word0: TS 6, bits 1:0 = 2 */
        put32(kq + 6 * 0x200 + 0x10, 0x8600000);
        put32(kq + 6 * 0x200 + 0x14, 0xfffffc21);
        put32(kq + 7 * 0x200, 0x1e);
        put32(kq + 7 * 0x200 + 0x10, 0x8601000);
        agx_dsink_init(&s, out, sizeof out);
        agx_diag_queue(&s, "slot 0 ctx 1", &r);
        CHECK(has(out, "GPUDIAG queue slot 0 ctx 1 TA kick ts=0x6 w0=0x000000000000001a cmd=0xfffffc2108600000 ts=0x7 w0=0x000000000000001e cmd=0x0000000008601000 "
                       "ts=0x8 w0=0x0000000000000000 cmd=0x0000000000000000\n")); /* the entry after the last kick: never written, the walk's crash at F:0xf9b8 */
        r.b[AGX_RB_KQ_TA] = (struct agx_ksm_buf){0};
        r.last_ta_ts = 0;
    }
    /* a buffer that is too small or missing is named, never read */
    r.b[AGX_RB_CH_3D].bytes = 0x20;
    r.b[AGX_RB_PMS].va = NULL;
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_queue(&s, "g->rnd", &r);
    CHECK(has(out, "3D chan P +0x0: (buffer not allocated)"));
    CHECK(has(out, "PM: (buffer not allocated)"));
    /* a context without buffers: one line */
    memset(&r, 0, sizeof r);
    agx_dsink_init(&s, out, sizeof out);
    agx_diag_queue(&s, "g->rnd", &r);
    CHECK(has(out, "allocated=0"));
    CHECK(!has(out, "chan P"));
}

TEST(report_over_a_scripted_hung_device) {
    static struct agx_gpu_rctx_pool pool;
    static uint8_t pms[0x1000];
    struct agx_diag_opts o = {.reason = "hang", .fence = 6, .hung_slot = 1, .ring_n = 3};
    size_t n;

    setup();
    crash_present();
    g.rtkit.crashlog_offer = (struct agx_rtkit_offer){.addr = 0x100025e0000ull, .unit = 1, .count = 8, .seen = 1};
    g.ready = 1;
    g.rings = 1;
    g.ksm_on = 1;
    g.partial_latched = 1;
    g.latch_hung = 1;
    g.fwr.faults = 1;
    g.fwr.ev_type_n[1] = 2;
    for (uint32_t i = 1; i <= 4; i++)
        post(0, 1, i);
    put32(t2 + AGX_GPU_REC_CNT, 5);
    put32(t2 + AGX_GPU_REC_ST, 2);
    put32(t2 + AGX_GPU_REC_HOST, 1);
    fake_os_set32(&f, g.dev.asc_base + AGX_ASC_CPU_CONTROL, 0x10);
    fake_os_set32(&f, g.dev.asc_base + AGX_ASC_CPU_STATUS, 0x2);
    fake_os_set64(&f, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT, 0x11);
    memset(&pool, 0, sizeof pool);
    pool.state[1] = AGX_RSLOT_LIVE;
    pool.rc[1].slot = 1;
    pool.rc[1].ctx = 3;
    pool.rc[1].rnd.allocated = 1;
    pool.rc[1].rnd.job_n = 7;
    pool.rc[1].rnd.b[AGX_RB_PMS] = (struct agx_ksm_buf){.va = pms, .bytes = sizeof pms};
    put32(pms + 0x70, 0x1);
    pool.state[0] = AGX_RSLOT_LIVE;
    pool.rc[0].ctx = 1;
    pool.rc[0].rnd.allocated = 1;
    pool.state[2] = AGX_RSLOT_FREE;

    n = agx_gpudiag_report(&g, &pool, &o, out, sizeof out);
    CHECK_EQ(n, strlen(out));
    CHECK(has(out, "GPUDIAG begin: reason hang fence=6 hung_slot 1\n"));
    CHECK(has(out, "latched=1 latch_hung=1"));
    CHECK(has(out, "recovery handshake (e730): count=0x5 state=0x2 host=0x1"));
    CHECK(!has(out, "fw self-stopped (REC_ST 1) without host ack")); /* KMDLATCH K3: only state 1 */
    CHECK(has(out, "GPUDIAG last submitted TS (state+0x274): no table\n")); /* FWREC.md: the scripted device has no table 1 */
    CHECK(has(out, "GPUDIAG recovery info (e730+0x4298): n=0\n"));
    CHECK(has(out, "asc: cpu_control=0x00000010 cpu_status=0x00000002"));
    CHECK(has(out, "mmu fault (read only, no select written): status=0x0000000000000011"));
    CHECK(has(out, "FIRMWARE CRASHED pc=0xfffffc000001a9c8"));
    CHECK(has(out, "GPUDIAG ev0[3]* t=1 0x00000004"));
    CHECK(has(out, "GPUDIAG ev1 ring: not bound"));
    CHECK(has(out, "GPUDIAG monitor: hwprobe gpu crash 0x100025e0000"));
    CHECK(has(out, " ring 0x4100000 0x4200000 256 rec 0x4000000\n")); /* t2 pa + the table-2 offsets of the event ring header (16) and records (20) */
    CHECK(has(out, "faults=1"));
    /* the hung slot comes first, then the other live one, never the free one */
    CHECK(strstr(out, "queue slot 1 ctx 3") != NULL);
    CHECK(strstr(out, "queue slot 0 ctx 1") != NULL);
    CHECK(strstr(out, "queue slot 1 ctx 3") < strstr(out, "queue slot 0 ctx 1"));
    CHECK(!has(out, "queue slot 2"));
    CHECK(has(out, "GPUDIAG end\n"));
    /* read only: not one register write, no ring index changed, the crash buffer mapped and unmapped once */
    {
        size_t nw;

        (void)fake_os_writes(&f, &nw);
        CHECK_EQ(nw, 0);
    }
    CHECK_EQ(evhdr[0][0], 0);
    CHECK_EQ(evhdr[0][8], 4);
    CHECK_EQ(mapped, 1);
    CHECK_EQ(unmapped, 1);
    put32(t2 + AGX_GPU_REC_ST, 1); /* KMDLATCH K3: the firmware parked itself and nobody acks it */
    n = agx_gpudiag_report(&g, &pool, &o, out, sizeof out);
    CHECK_EQ(n, strlen(out));
    CHECK(has(out, "fw self-stopped (REC_ST 1) without host ack latched=0x1 k1=0x0 k2=0x0"));
}

TEST(report_names_what_it_could_not_read) {
    struct agx_diag_opts o = {.reason = "agxlog -g", .hung_slot = -1};

    setup();
    /* GPU off with the idle power-off mode: the register windows are not read */
    g.fw.params.pwr_idle_off = 1;
    g.fw.t1_off[AGX_FWINIT_T1_HW] = 0;
    memset(t1, 0, 0x100);
    g.rtkit.crashlog_offer = (struct agx_rtkit_offer){.addr = 0xdead0000ull, .unit = 1, .count = 8, .seen = 1}; /* not mappable */
    g.fwr.bound = 0;
    (void)agx_gpudiag_report(&g, NULL, &o, out, sizeof out);
    CHECK(has(out, "reason agxlog -g fence=0 hung_slot unknown"));
    CHECK(has(out, "GPU reported off"));
    CHECK(!has(out, "asc:"));
    CHECK(has(out, "buffer at 0xdead0000 could not be read"));
    CHECK(has(out, "GPUDIAG ev0 ring: not bound"));
    {
        size_t nw;

        (void)fake_os_writes(&f, &nw);
        CHECK_EQ(nw, 0);
    }
    /* no device at all */
    (void)agx_gpudiag_report(NULL, NULL, NULL, out, sizeof out);
    CHECK(has(out, "GPUDIAG end: no device"));
    /* a zero-size or tiny buffer never overruns */
    {
        char tiny[64];

        memset(tiny, 'x', sizeof tiny);
        (void)agx_gpudiag_report(&g, NULL, &o, tiny, 8);
        CHECK(strlen(tiny) < 8);
        CHECK_EQ(tiny[8], 'x');
    }
}

TEST(report_marks_truncation) {
    struct agx_diag_opts o = {.reason = "hang", .hung_slot = -1, .ring_n = 8};
    size_t n;

    setup();
    crash_present();
    g.rtkit.crashlog_offer = (struct agx_rtkit_offer){.addr = 0x100025e0000ull, .unit = 1, .count = 8, .seen = 1};
    n = agx_gpudiag_report(&g, NULL, &o, out, 600);
    CHECK(n < 600);
    CHECK(has(out, "GPUDIAG end: TRUNCATED"));
}

TEST(second_firmware_ring_and_crash_are_reported_when_booted) {
    struct agx_diag_opts o = {.reason = "hang", .hung_slot = -1, .ring_n = 2};

    setup();
    crash_present();
    g.bu.fw1 = (void *)&g.fw1; /* only tested against NULL */
    g.fw1.stage = 1;
    g.fw1.rtkit.crashlog_offer = (struct agx_rtkit_offer){.addr = 0x100025e0000ull, .unit = 1, .count = 8, .seen = 1};
    g.fwr1.bound = 1;
    g.fwr1.ring[AGX_FWR_EVENT] = (struct agx_fwring){.hdr = evhdr[1], .data = evdata[1], .slots = 0x100};
    post(1, 4, 9);
    (void)agx_gpudiag_report(&g, NULL, &o, out, sizeof out);
    CHECK(has(out, "GPUDIAG crash fw1: CLHE"));
    CHECK(has(out, "GPUDIAG crash fw0: no crash buffer was offered"));
    CHECK(has(out, "GPUDIAG ev1[0]* t=4 0x00000009"));
}

/* ---- DWMHANG.md Q4: the hung job and the kind-3 MMU fault (core/agx_gpudiag_job.c) ---- */

/* a GPU with banked MMU fault records: d800 selects the bank whose status / address words d8c0 / d8c8 show (bank 0 holds fence 6's fault, bank 5 another one) */
static void banked_read(struct fake_os *fo, uint64_t addr)
{
    const uint64_t sel = fake_os_get64(fo, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL);

    if (addr != g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT && addr != g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR)
        return;
    /* status: valid, reason 0 (Page Invalid), read (bit 4), requestor 0x0d (bits 16:9, firmware pipe flags 4), ctx 1 (bits 22:17); address word = va >> 6 */
    fake_os_set64(fo, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT, sel == 0 ? (1u | 1u << 4 | 0x0du << 9 | 1u << 17) : sel == 5 ? 0x1u : 0);
    fake_os_set64(fo, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR, sel == 0 ? 0x10009040100ull >> 6 : sel == 5 ? 0x40 : 0);
}

static void snap_job(void)
{
    agx_cmd_render h;

    memset(&h, 0, sizeof h);
    h.vdm_stream = (agx_va_range){.va = 0x10000010000ull, .size = 0x8000};
    h.state = (agx_va_range){.va = 0x10000020000ull, .size = 0x4000};
    h.shaders = (agx_va_range){.va = 0x10000030000ull, .size = 0x1000};
    h.color = (agx_target_desc){.va = 0x1000c000000ull, .size_bytes = 31490048, .width = 3456, .height = 2234, .pitch_bytes = 13824, .format = AGX_FMT_BGRA8_UNORM, .samples = 1, .layers = 1,
                                .layout = AGX_LAYOUT_LINEAR};
    h.load_action = AGX_LOAD_LOAD;
    memcpy(g.jsnap.head, &h, sizeof h);
    g.jsnap.valid = 1;
    g.jsnap.job_n = 6;
    g.jsnap.pass_count = 1;
    g.jsnap.addr_off[0] = 0;
    g.jsnap.addr[0] = 0x10000010000ull;
    g.jsnap.addr_off[3] = 0x40;
    g.jsnap.addr[3] = 0x10000020100ull;
    g.jsnap.next = 3;
    g.jsnap.ext_va[0] = 0x10000010000ull; g.jsnap.ext_bytes[0] = 0x30000;
    g.jsnap.ext_va[1] = 0x10009000000ull; g.jsnap.ext_bytes[1] = 0x40000;   /* the fault VA 0x10009040100 lies 0x100 past its end: NOT_MAPPED */
    g.jsnap.ext_va[2] = 0x1000c000000ull; g.jsnap.ext_bytes[2] = 0x1e10000;
}

TEST(hung_job_report_reads_the_selected_fault_bank_and_names_the_extent) {
    struct agx_diag_opts o = {.reason = "hang", .fence = 6, .hung_slot = 0};
    size_t nw;
    const struct fake_os_write *w;

    setup();
    g.latch_hung = 1;
    snap_job();
    put32(t2 + AGX_E730_RCV_KIND, 3);  /* 112 report #1: kind 3 (MMU fault), select source 0 */
    fake_os_set64(&f, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL, 0x100);   /* what the firmware's job setup leaves there */
    f.on_read = banked_read;
    (void)agx_gpudiag_report(&g, NULL, &o, out, sizeof out);
    f.on_read = NULL;
    CHECK(has(out, "GPUDIAG mmu fault (read only, no select written): status=0x0000000000000000")); /* bank 0x100: the old line shows nothing, as on hardware */
    CHECK(has(out, "GPUDIAG mmu fault (kind 3, select written): d800=0x0 status=0x0000000000021a11"));
    CHECK(has(out, " fault Page Invalid read va=0x10009040100 requestor=13 fw_pipes=0x4 ctx=1 level=0\n"));
    CHECK(has(out, "GPUDIAG mmu fault bank scan: d800=0x5 status=0x0000000000000001"));
    CHECK(has(out, "other_banks_with_a_fault=1 d800_restored=0x100\n"));
    CHECK(has(out, "GPUDIAG job (last kicked pass): job_n=6 pass=0 of=1 stream 0x10000010000+0x8000 state 0x10000020000+0x4000 shaders 0x10000030000+0x1000 load=0\n"));
    CHECK(has(out, "GPUDIAG job target: va=0x1000c000000 size=0x1e08000 w=3456 h=2234 pitch=13824 fmt=2 layout=0 flags=0x0\n"));
    CHECK(has(out, "GPUDIAG job user addr: +0x0=0x10000010000 +0x40=0x10000020100\n"));
    CHECK(has(out, "GPUDIAG job extents (process): n=3 0x10000010000+0x30000 0x10009000000+0x40000 0x1000c000000+0x1e10000\n"));
    CHECK(has(out, "GPUDIAG job fault va: va=0x10009040100 NOT_MAPPED below=0x10009000000 below_end=0x10009040000 above=0x1000c000000"));
    /* the only writes: the selector, last one puts the old value back */
    w = fake_os_writes(&f, &nw);
    CHECK(nw >= 2);
    for (size_t i = 0; i < nw; i++)
        CHECK_EQ(w[i].addr, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL);
    CHECK_EQ(fake_os_last_write(&f)->value, 0x100);
    {
        unsigned k = 9;

        CHECK(agx_diag_job_find(&g.jsnap, 0x1000c000010ull, &k) && k == 2);
        CHECK(!agx_diag_job_find(&g.jsnap, 0x10009040000ull, &k));
    }
    CHECK_EQ(agx_diag_req_pipes(0x0d), 4);
    CHECK_EQ(agx_diag_req_pipes(0x05), 2);
    CHECK_EQ(agx_diag_req_pipes(0xa2), 8);
}

TEST(hung_job_report_prints_the_fault_snapshot_taken_before_the_ack) {
    struct agx_diag_opts o = {.reason = "hang", .fence = 6, .hung_slot = 1};

    setup();
    g.latch_hung = 1;
    snap_job();
    put32(t2 + AGX_E730_RCV_KIND, 3);  /* agx-int-113 p113a report #1: kind 3, the live bank reads 0 after the ack */
    put32(t2 + AGX_E730_RCV_SELECT, 0x14);
    g.fsnap.valid = 1;
    g.fsnap.taken = 1;
    g.fsnap.rec_cnt = 1;
    g.fsnap.job_n = 6;
    g.fsnap.ctx = 2;
    g.fsnap.src = 0x14;
    g.fsnap.sel = 5;
    g.fsnap.st = 1u | 1u << 4 | 0x2bu << 9 | 2u << 17;
    g.fsnap.aw = 0x10009040100ull >> 6;
    g.fsnap.blk_ok = 1;
    g.fsnap.blk[8] = 1;
    g.fsnap.blk[18] = 3;
    (void)agx_gpudiag_report(&g, NULL, &o, out, sizeof out);
    CHECK(has(out, "GPUDIAG mmu fault (kind 3, select written): d800=0x5 status=0x0000000000000000"));
    CHECK(has(out, "GPUDIAG mmu fault snapshot (firmware stop, before the ack): valid=1 taken=1 rec_cnt=1 rec_cnt_now=0 job_n=6 ctx=2 src=0x14\n"));
    CHECK(has(out, "GPUDIAG mmu fault snapshot: d800=0x5 status=0x0000000000045611 addr_word=0x0000000400241004 fault Page Invalid read va=0x10009040100 requestor=43"));
    CHECK(has(out, "GPUDIAG mmu fault snapshot fw block (t1[5]): 0x00000000 0x00000000"));
    CHECK(has(out, "GPUDIAG job fault va: va=0x10009040100 NOT_MAPPED below=0x10009000000 below_end=0x10009040000"));
}

TEST(hung_job_report_writes_nothing_without_a_kind_3_hang) {
    struct agx_diag_opts o = {.reason = "agxlog -g", .hung_slot = -1};
    size_t nw;

    setup();
    snap_job();
    put32(t2 + AGX_E730_RCV_KIND, 3);  /* kind 3 but no hang latch: a running GPU, d800 is the firmware's */
    (void)agx_gpudiag_report(&g, NULL, &o, out, sizeof out);
    (void)fake_os_writes(&f, &nw);
    CHECK_EQ(nw, 0);
    CHECK(!has(out, "kind 3, select written"));
    CHECK(has(out, "GPUDIAG job target: va=0x1000c000000"));
    CHECK(!has(out, "job fault va"));
    setup();   /* no kick since boot */
    g.latch_hung = 1;
    (void)agx_gpudiag_report(&g, NULL, &o, out, sizeof out);
    (void)fake_os_writes(&f, &nw);
    CHECK_EQ(nw, 0);
    CHECK(has(out, "GPUDIAG job (last kicked pass): none since boot\n"));
}

/* ---- the context churn telemetry (core/agx_churn.c) ---- */

TEST(churn_counts_per_image_and_names_the_loop) {
    static struct agx_churn c;
    struct agx_dsink s;
    uint64_t t = 1000;

    agx_churn_init(&c);
    for (unsigned i = 0; i < 100; i++, t += 5) { /* ShellHost: a device made and destroyed at once, never a job */
        agx_churn_create(&c, "ShellHost.exe", t);
        agx_churn_destroy(&c, "ShellHost.exe", 1 + i % 3, 0);
    }
    for (unsigned i = 0; i < 4; i++, t += 20) { /* an app that ran: long life, jobs */
        agx_churn_create(&c, "d3d12scenes.exe", t);
        agx_churn_destroy(&c, "d3d12scenes.exe", 5000, 7);
    }
    agx_churn_refuse(&c, "explorer.exe");
    agx_dsink_init(&s, out, sizeof out);
    agx_churn_report(&c, &s, t);
    CHECK(has(out, "GPUDIAG churn: creates=104 destroys=104 refused=1 live=0"));
    CHECK(has(out, "GPUDIAG churn ShellHost.exe: creates=100 destroys=100 refused=0 never_submitted=100 submits=0 life_ms_min=1 avg=1 max=3"));
    CHECK(has(out, "GPUDIAG churn d3d12scenes.exe: creates=4 destroys=4 refused=0 never_submitted=0 submits=28 life_ms_min=5000 avg=5000 max=5000"));
    CHECK(has(out, "GPUDIAG churn explorer.exe: creates=0 destroys=0 refused=1"));
    CHECK(strstr(out, "ShellHost.exe") < strstr(out, "d3d12scenes.exe")); /* busiest first */
    CHECK(!s.trunc);
}

TEST(churn_rate_window_and_storm_announcement) {
    static struct agx_churn c;
    uint64_t t = 10000;

    agx_churn_init(&c);
    CHECK_EQ(agx_churn_rate(&c, t), 0);
    CHECK(!agx_churn_storm_due(&c, t));
    for (unsigned i = 0; i < AGX_CHURN_STORM - 1; i++, t += 10)
        agx_churn_create(&c, "a.exe", t);
    CHECK_EQ(agx_churn_rate(&c, t), AGX_CHURN_STORM - 1);
    CHECK(!agx_churn_storm_due(&c, t)); /* below the storm threshold */
    /* 090: the ring keeps AGX_CHURN_RATE stamps: the threshold must be reachable with it (64 > 32 never fired) */
    CHECK(AGX_CHURN_STORM <= AGX_CHURN_RATE);
    for (unsigned i = 0; i < 40; i++, t += 2)
        agx_churn_create(&c, "a.exe", t);
    CHECK_EQ(agx_churn_rate(&c, t), AGX_CHURN_RATE); /* all the kept stamps are inside the second */
    CHECK(agx_churn_storm_due(&c, t));
    CHECK(!agx_churn_storm_due(&c, t + 500));
    CHECK(!agx_churn_storm_due(&c, t + AGX_CHURN_STORM_EVERY_MS - 1)); /* announced at most every 30 s */
    for (unsigned i = 0; i < 40; i++)
        agx_churn_create(&c, "a.exe", t + AGX_CHURN_STORM_EVERY_MS - 20 + (i % 20));
    CHECK(agx_churn_storm_due(&c, t + AGX_CHURN_STORM_EVERY_MS));
    /* old stamps age out */
    CHECK_EQ(agx_churn_rate(&c, t + AGX_CHURN_STORM_EVERY_MS + 5000), 0);
}

TEST(churn_table_is_bounded_and_the_overflow_goes_to_other) {
    static struct agx_churn c;
    char name[16];

    agx_churn_init(&c);
    for (unsigned i = 0; i < 20; i++) {
        name[0] = 'p';
        name[1] = (char)('a' + i);
        name[2] = 0;
        agx_churn_create(&c, name, 100 + i);
        agx_churn_destroy(&c, name, 1, 1);
    }
    agx_churn_create(&c, NULL, 500);
    CHECK_EQ(c.nproc, AGX_CHURN_PROCS);
    CHECK_STR(c.p[AGX_CHURN_PROCS - 1].name, "(other)");
    CHECK_EQ(c.p[AGX_CHURN_PROCS - 1].creates, 14); /* 13 of the 20 names + the unnamed create: the table keeps 7 names and the "(other)" bucket */
    CHECK_EQ(c.creates, 21);
    /* a very long name is cut, never overrun */
    agx_churn_init(&c);
    agx_churn_create(&c, "an_absurdly_long_image_name_that_does_not_fit.exe", 1);
    CHECK_EQ(strlen(c.p[0].name), AGX_CHURN_NAME - 1);
    agx_churn_create(&c, "an_absurdly_long_image_name_that_does_not_fit.exe", 2);
    CHECK_EQ(c.nproc, 1); /* the same cut name is the same entry */
    agx_churn_init(&c);
    agx_churn_create(&c, "", 1);
    CHECK_STR(c.p[0].name, "(unknown)");
}
