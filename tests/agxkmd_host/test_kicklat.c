// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PERF.md section 9: the pure LAT4 helpers (core/agx_kicklat.c): the KSM completion record decode of F:0xbfd8, the CQ search, the split. */
#include <stdint.h>
#include <string.h>
#include "agx_test.h"
#include "agx_kicklat.h"

#define HZ 24000000ull
#define US(x) ((uint64_t)(x) * 24u)

static uint64_t cq[0x800 * 8];

static void put_rec(unsigned idx, unsigned q, uint64_t ts, uint64_t start, uint64_t end)
{
    uint64_t *r = cq + (size_t)idx * 8u;

    memset(r, 0, 64);
    r[0] = agx_kicklat_rec_encode(q, ts, 2) | 0x10u; /* DataMaster bits 5:4 = 1 */
    r[1] = 0x20;
    r[4] = start | 0xffc0000000000000ULL; /* the bits above the 54-bit stamp are masked off */
    r[5] = end;
}

TEST(kicklat_decode_follows_the_firmware_formula) {
    /* F:0xbfd8: queue = rec0 >> 9 & 0x7f, TS = (rec0 >> 8 & 0xffffffff00) | (rec0 >> 48 & 0xff), type = rec0 & 7 */
    const uint64_t rec0 = 0x00a5123456789a02ULL | (0x2bULL << 9);
    unsigned q, ty;
    uint64_t ts;

    agx_kicklat_rec_decode(rec0, &q, &ts, &ty);
    CHECK_EQ(q, (unsigned)((rec0 >> 9) & 0x7f));
    CHECK_EQ(ts, ((rec0 >> 8) & 0xffffffff00ULL) | ((rec0 >> 48) & 0xff));
    CHECK_EQ(ty, 2u);
    for (uint64_t t = 1; t < 0x40000; t += 0x1234) {
        agx_kicklat_rec_decode(agx_kicklat_rec_encode(17, t, 5), &q, &ts, &ty);
        CHECK_EQ(q, 17u);
        CHECK_EQ(ts, t);
        CHECK_EQ(ty, 5u);
    }
}

TEST(kicklat_cq_find_window_wrap_full_and_miss) {
    uint32_t cur = 0;
    uint64_t s = 0, e = 0, near = 0;

    memset(cq, 0, sizeof cq);
    put_rec(3, 9, 41, US(100), US(160));
    put_rec(4, 10, 41, US(170), US(230));
    CHECK_EQ(agx_kicklat_cq_find(cq, 0x800, &cur, 0, 10, 41, &s, &e, &near), 4);
    CHECK_EQ(s, US(170));
    CHECK_EQ(e, US(230));
    CHECK_EQ(cur, 5u);
    near = 0;
    CHECK_EQ(agx_kicklat_cq_find(cq, 0x800, &cur, 0, 9, 41, &s, &e, &near), -1); /* behind the cursor: the window does not look back */
    CHECK(near == 0);                                                       /* nothing non-empty in the window */
    CHECK_EQ(agx_kicklat_cq_find(cq, 0x800, &cur, 1, 9, 41, &s, &e, &near), 3); /* the full scan does */
    CHECK_EQ(s, US(100));
    CHECK_EQ(cur, 4u);
    /* wrap: the window runs past the last entry into entry 0 */
    memset(cq, 0, sizeof cq);
    put_rec(0x7ff, 9, 42, US(1), US(2));
    put_rec(1, 10, 42, US(3), US(4));
    cur = 0x7fe;
    CHECK_EQ(agx_kicklat_cq_find(cq, 0x800, &cur, 0, 10, 42, &s, &e, &near), 1);
    CHECK_EQ(cur, 2u);
    /* a miss in the window reports the newest non-empty record it saw (raw rec0) */
    cur = 0x7fe;
    near = 0;
    CHECK_EQ(agx_kicklat_cq_find(cq, 0x800, &cur, 0, 11, 42, &s, &e, &near), -1);
    CHECK(near == cq[1 * 8]);
    CHECK_EQ(cur, 0x7feu); /* a miss leaves the cursor */
    CHECK_EQ(agx_kicklat_cq_find(NULL, 0x800, &cur, 1, 10, 42, &s, &e, NULL), -1);
}

TEST(kicklat_split_one_domain_gives_every_part) {
    struct agx_kicklat k;
    struct agx_kicklat_us o;

    memset(&k, 0, sizeof k);
    agx_kicklat_arm(&k);
    /* QPC here = 24 MHz as well (US()); the stamps are 24 MHz by definition; gt0 = the generic timer at the kick */
    k.kick0 = US(1000);
    k.kick1 = US(1004);
    k.gt0 = US(1000);
    k.which = 2;
    k.found = 3;
    k.start[0] = US(1090);
    k.end[0] = US(1130);
    k.start[1] = US(1140);
    k.end[1] = US(1200);
    k.nisr = 3;
    k.isr[0] = US(1135);
    k.isr[1] = US(1230);
    k.isr[2] = US(1300);
    k.ndpc = 2;
    k.dpc[0] = US(1140);
    k.dpc[1] = US(1245);
    k.done = US(1290);
    agx_kicklat_split(&k, HZ, &o);
    CHECK(o.domain_ok);
    CHECK_EQ(o.kick, 4);
    CHECK_EQ(o.kick_ta, 90);
    CHECK_EQ(o.ta, 40);
    CHECK_EQ(o.ta_3d, 10);
    CHECK_EQ(o.d3, 60);
    CHECK_EQ(o.end_isr, 30); /* the first ISR at or after the 3D end */
    CHECK_EQ(o.isr_dpc, 15);
    CHECK_EQ(o.dpc_done, 45);
    CHECK_EQ(o.end_done, 90);
    CHECK_EQ(o.total, 290);
    CHECK_EQ(o.stamp_off, 90);
}

TEST(kicklat_split_other_domain_keeps_only_the_gpu_parts) {
    struct agx_kicklat k;
    struct agx_kicklat_us o;

    memset(&k, 0, sizeof k);
    agx_kicklat_arm(&k);
    k.kick0 = US(5000000);
    k.done = US(5000300);
    k.gt0 = US(9000000); /* the stamps lie before the timer value: another clock (an EL2 CNTVOFF) */
    k.which = 2;
    k.found = 3;
    k.start[0] = US(100);
    k.end[0] = US(140);
    k.start[1] = US(150);
    k.end[1] = US(210);
    agx_kicklat_split(&k, HZ, &o);
    CHECK(!o.domain_ok);
    CHECK_EQ(o.ta, 40);
    CHECK_EQ(o.d3, 60);
    CHECK_EQ(o.ta_3d, 10);
    CHECK_EQ(o.kick_ta, AGX_KICKLAT_NA);
    CHECK_EQ(o.end_done, AGX_KICKLAT_NA);
    CHECK_EQ(o.total, 300);
    /* not found: NA, no crash */
    k.found = 0;
    agx_kicklat_split(&k, HZ, &o);
    CHECK_EQ(o.ta, AGX_KICKLAT_NA);
    CHECK_EQ(o.ta_3d, AGX_KICKLAT_NA);
}

TEST(kicklat_split_stamps_are_24mhz_whatever_the_qpc_rate) {
    struct agx_kicklat k;
    struct agx_kicklat_us o;
    const uint64_t qhz = 10000000ull; /* a 10 MHz QPC: M2-PREP 85 printed 3979 stamp ticks as 3 us */

    memset(&k, 0, sizeof k);
    agx_kicklat_arm(&k);
    k.kick0 = 1000ull * 10u;      /* 1000 us in QPC ticks */
    k.kick1 = 1003ull * 10u;
    k.gt0 = US(50000);            /* the generic timer at the kick */
    k.which = 2;
    k.found = 3;
    k.start[0] = US(50100);       /* 100 us after the kick */
    k.end[0] = k.start[0] + 274;  /* 11.4 us */
    k.start[1] = k.end[0] + 3;
    k.end[1] = k.start[1] + 3979; /* 165 us */
    k.nisr = 1;
    k.isr[0] = (1000ull + 100 + 11 + 166 + 4) * 10u;
    k.ndpc = 1;
    k.dpc[0] = k.isr[0] + 80;
    k.done = k.dpc[0] + 80;
    agx_kicklat_split(&k, qhz, &o);
    CHECK(o.domain_ok);
    CHECK_EQ(o.d3, 165);
    CHECK_EQ(o.ta, 11);
    CHECK_EQ(o.kick_ta, 100);
    CHECK_EQ(o.kick, 3);
    CHECK(o.end_isr >= 3 && o.end_isr <= 5);
    CHECK_EQ(o.isr_dpc, 8);
    /* no timer hook: no domain, the stamp deltas still in us */
    k.gt0 = 0;
    agx_kicklat_split(&k, qhz, &o);
    CHECK(!o.domain_ok);
    CHECK_EQ(o.d3, 165);
    CHECK_EQ(o.stamp_off, AGX_KICKLAT_NA);
}

TEST(kicklat_isr_and_dpc_hooks_record_only_while_armed_and_cap) {
    struct agx_kicklat k;

    memset(&k, 0, sizeof k);
    agx_kicklat_arm(&k);
    agx_kicklat_isr(&k, 5);
    CHECK_EQ(k.nisr, 0u);
    k.armed = 1;
    for (unsigned i = 0; i < AGX_KICKLAT_IRQS + 3; i++) {
        agx_kicklat_isr(&k, 10 + i);
        agx_kicklat_dpc(&k, 20 + i);
    }
    CHECK_EQ(k.nisr, AGX_KICKLAT_IRQS);
    CHECK_EQ(k.ndpc, AGX_KICKLAT_IRQS);
    CHECK(k.isr[0] == 10 && k.isr[AGX_KICKLAT_IRQS - 1] == 10 + AGX_KICKLAT_IRQS - 1);
    k.cursor[2] = 7;
    k.full_scans = 2;
    k.jobs = 9;
    agx_kicklat_arm(&k); /* per job fields cleared, the CQ cursors and counters kept */
    CHECK_EQ(k.nisr, 0u);
    CHECK_EQ(k.armed, 0u);
    CHECK_EQ(k.cursor[2], 7u);
    CHECK_EQ(k.full_scans, 2u);
    CHECK_EQ(k.jobs, 9u);
}

TEST(kicklat_gap_and_busy_from_two_jobs_match_the_059_fillrate_1080p_stamps) {
    /* PERF.md section 12.1: agx-int-059-hw/lat/c7/l4-fillrate_1080p.txt fences 1 and 2 (raw stamps): busy = (TA start .. 3D end) / (TA start .. next TA start) */
    struct agx_kicklat k;
    struct agx_kicklat_us o;

    memset(&k, 0, sizeof k);
    agx_kicklat_arm(&k);
    k.which = 2;
    k.found = 3;
    k.start[0] = 0x439361e5fULL;
    k.end[0] = 0x43936257cULL;
    k.start[1] = 0x43936257fULL;
    k.end[1] = 0x439368a3bULL;
    agx_kicklat_split(&k, HZ, &o);
    CHECK_EQ(o.period, AGX_KICKLAT_NA); /* the first job has no predecessor */
    agx_kicklat_arm(&k);                /* rolls fence 1 into prev */
    CHECK_EQ(k.found, 0u);
    k.which = 2;
    k.found = 3;
    k.start[0] = 0x43936c2aaULL;
    k.end[0] = 0x43936c986ULL;
    k.start[1] = 0x43936c989ULL;
    k.end[1] = 0x439372e35ULL;
    agx_kicklat_split(&k, HZ, &o);
    CHECK_EQ(o.period, 1752);
    CHECK_EQ(o.gap, 601);
    CHECK_EQ(o.busy_pct, 65); /* the firmware's PB+0x121cc read 66-69 at P1-2 (PERF.md 10.10) */
    /* a job without stamps clears prev: the next one has no gap */
    agx_kicklat_arm(&k);
    agx_kicklat_arm(&k);
    k.found = 1;
    k.start[0] = 0x43937ff2fULL;
    k.end[0] = 0x43938060bULL;
    agx_kicklat_split(&k, HZ, &o);
    CHECK_EQ(o.busy_pct, AGX_KICKLAT_NA);
}

TEST(jobstamp_ring_keeps_the_newest_in_order_and_reads_from_a_seq) {
    /* PERF.md section 13 (JobStamps): the ring the 'AGXJ' escape reads */
    static struct agx_jobstamp_ring r;
    static struct agx_jobstamp out[AGX_JOBSTAMP_RING];
    struct agx_kicklat k;
    uint64_t total = 0;
    unsigned n;

    memset(&r, 0, sizeof r);
    memset(&k, 0, sizeof k);
    CHECK_EQ(agx_jobstamp_read(&r, 0, out, AGX_JOBSTAMP_RING, &total), 0u);
    CHECK(total == 0);
    for (unsigned j = 0; j < AGX_JOBSTAMP_RING + 10; j++) {
        agx_kicklat_arm(&k);
        k.which = 2;
        k.found = j == 3 ? 1u : 3u;               /* job 3: the 3D record was not found */
        k.start[0] = 1000u * j;
        k.end[0] = 1000u * j + 73;
        k.start[1] = 1000u * j + 75;
        k.end[1] = 1000u * j + 900;
        agx_jobstamp_push(&r, &k, 1u);
        if (j == 5) {
            n = agx_jobstamp_read(&r, 2, out, AGX_JOBSTAMP_RING, &total);
            CHECK_EQ(n, 4u);                      /* seq 2..5 */
            CHECK(total == 6 && out[0].seq == 2 && out[3].seq == 5);
            CHECK(out[1].found == 1 && out[1].d3_end == 0 && out[1].ta_end == 3073);
            CHECK(out[3].ta_start == 5000 && out[3].d3_end == 5900);
            n = agx_jobstamp_read(&r, 0, out, 2, &total);
            CHECK(n == 2 && out[0].seq == 4 && out[1].seq == 5);   /* cap: the newest two */
        }
    }
    n = agx_jobstamp_read(&r, 0, out, AGX_JOBSTAMP_RING, &total);
    CHECK(total == AGX_JOBSTAMP_RING + 10);
    CHECK_EQ(n, AGX_JOBSTAMP_RING - 1);           /* the oldest kept slot is the one a writer would overwrite next: dropped */
    CHECK(out[0].seq == 11 && out[n - 1].seq == AGX_JOBSTAMP_RING + 9);
    for (unsigned i = 1; i < n; i++)
        CHECK(out[i].seq == out[i - 1].seq + 1 && out[i].ta_start == 1000u * out[i].seq);
    CHECK_EQ(agx_jobstamp_read(&r, ~0ull, out, AGX_JOBSTAMP_RING, &total), 0u);   /* the count only */
}

/* NATIVE-PERF S0: the GPU busy union */
TEST(nps0_busy_union_counts_overlap_once_and_ignores_garbage) {
    struct agx_kl_busy b;
    struct agx_kicklat k;

    memset(&b, 0, sizeof b);
    memset(&k, 0, sizeof k);
    /* job 1: TA 1000..1100 us, 3D 1200..2000 us */
    k.found = 3;
    k.start[0] = US(1000); k.end[0] = US(1100); k.start[1] = US(1200); k.end[1] = US(2000);
    agx_kl_busy_add(&b, &k);
    CHECK_EQ(b.ticks, US(100 + 800));
    /* job 2: its TA runs over job 1's 3D (1500..1700), its 3D follows (2000..2500): only the part beyond the mark counts: 0 + 500 */
    k.start[0] = US(1500); k.end[0] = US(1700); k.start[1] = US(2000); k.end[1] = US(2500);
    agx_kl_busy_add(&b, &k);
    CHECK_EQ(b.ticks, US(100 + 800 + 500));
    CHECK_EQ(b.mark, US(2500));
    CHECK_EQ(b.jobs, 2);
    /* an interval that ends before it starts, an interval over a minute and a record with nothing found add nothing */
    k.start[0] = US(3000); k.end[0] = US(2900); k.start[1] = US(3000); k.end[1] = US(3000) + HZ * 61u;
    agx_kl_busy_add(&b, &k);
    CHECK_EQ(b.ticks, US(100 + 800 + 500));
    k.found = 0;
    agx_kl_busy_add(&b, &k);
    CHECK_EQ(b.jobs, 3);   /* the garbage record had found bits; the empty one is not counted */
    agx_kl_busy_add(NULL, &k);
    agx_kl_busy_add(&b, NULL);
    /* only the 3D found: its own interval */
    k.found = 2; k.start[1] = US(4000); k.end[1] = US(4250);
    agx_kl_busy_add(&b, &k);
    CHECK_EQ(b.ticks, US(100 + 800 + 500 + 250));
}
