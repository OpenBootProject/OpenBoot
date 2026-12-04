// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_hwprobe.c: the text of `monitor hwprobe` (HWPROBE=1 builds), a fixed table of read-only words: the three PSC words, the three cpm
 * words and eight PTD words. The reads go through dbg_mmio_read of fake_mem.c, the same call the monitor binding makes. The fake has no
 * unmap, so the two fault tests come last and the earlier tests map the words once. */
#include "dbg_test.h"
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hwprobe.h"
#include "ptd_decode.h"
#include "soc/t6050/tsens_t6050.h"
#include "fake_mem.h"
#include <stdio.h>
#include <string.h>

void *adt; /* adt_shim's blob; the agxmem tests pass their own ADT pointer, the global stays NULL */

static u64 psc[3], cpm[3];
static u32 ptd[8];
static bool mapped;

static void setup(void)
{
    if (mapped)
        return;
    mapped = true;
    psc[0] = 0x6;
    psc[1] = 0x2;
    psc[2] = 0x2;
    cpm[0] = cpm[1] = cpm[2] = 0x1;
    for (u32 i = 0; i < 8; i++)
        ptd[i] = 0x11110000u * (i + 1) + i;
    fake_mem_map(0x210e20020ULL, &psc[0], 8);
    fake_mem_map(0x211e20020ULL, &psc[1], 8);
    fake_mem_map(0x212e20020ULL, &psc[2], 8);
    fake_mem_map(0x210e440f8ULL, &cpm[0], 8);
    fake_mem_map(0x211e440f8ULL, &cpm[1], 8);
    fake_mem_map(0x212e440f8ULL, &cpm[2], 8);
    fake_mem_map(0x284240000ULL, ptd, sizeof ptd);
}

/* the same shape as the monitor binding: one guarded access of exactly width */
static int rd_mmio(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    (void)ctx;
    if (dbg_mmio_read(addr, width, val)) {
        *esr = dbg_guard_last_esr();
        return 1;
    }
    return 0;
}

static size_t run(char *buf, size_t cap)
{
    setup();
    return dbg_hwprobe_format(hwprobe_rows, hwprobe_nrows, rd_mmio, NULL, buf, cap);
}

TEST(hwprobe_table_fixed)
{
    static const struct {
        const char *name;
        u64 pa;
        u32 width, count;
    } want[7] = {
        {"PSC0", 0x210e20020ULL, 8, 1}, {"PSC1", 0x211e20020ULL, 8, 1}, {"PSC2", 0x212e20020ULL, 8, 1}, {"CPM0", 0x210e440f8ULL, 8, 1},
        {"CPM1", 0x211e440f8ULL, 8, 1}, {"CPM2", 0x212e440f8ULL, 8, 1}, {"PTD0", 0x284240000ULL, 4, 8},
    };

    CHECK_EQ(hwprobe_nrows, 7);
    for (u32 i = 0; i < 7 && i < hwprobe_nrows; i++) {
        CHECK_STR(hwprobe_rows[i].name, want[i].name);
        CHECK_EQ(hwprobe_rows[i].pa, want[i].pa);
        CHECK_EQ(hwprobe_rows[i].width, want[i].width);
        CHECK_EQ(hwprobe_rows[i].count, want[i].count);
    }
}

TEST(hwprobe_lines)
{
    char buf[1024];
    size_t n = run(buf, sizeof buf);

    CHECK_EQ(n, strlen(buf));
    CHECK_STR(buf,
              "hwprobe: rows 7 read-only\n"
              "hwprobe PSC0 0x210e20020 = 0x0000000000000006\n"
              "hwprobe PSC1 0x211e20020 = 0x0000000000000002\n"
              "hwprobe PSC2 0x212e20020 = 0x0000000000000002\n"
              "hwprobe CPM0 0x210e440f8 = 0x0000000000000001\n"
              "hwprobe CPM1 0x211e440f8 = 0x0000000000000001\n"
              "hwprobe CPM2 0x212e440f8 = 0x0000000000000001\n"
              "hwprobe PTD0 0x284240000 = 0x11110000 0x22220001 0x33330002 0x44440003 0x55550004 0x66660005 0x77770006 0x88880007\n");
}

/* every access is a guarded read of the row's width at the row's address, in table order, and nothing is written */
struct log {
    u32 n;
    u64 addr[32];
    u64 len[32];
};

static void log_read(u64 addr, u64 len, void *ctx)
{
    struct log *l = ctx;

    if (l->n < 32) {
        l->addr[l->n] = addr;
        l->len[l->n] = len;
    }
    l->n++;
}

TEST(hwprobe_reads_only)
{
    struct log l;
    char buf[1024];
    u64 w0 = fake_mem_writes;
    u64 psc_before[3], cpm_before[3];
    u32 ptd_before[8];

    memset(&l, 0, sizeof l);
    setup();
    memcpy(psc_before, psc, sizeof psc);
    memcpy(cpm_before, cpm, sizeof cpm);
    memcpy(ptd_before, ptd, sizeof ptd);
    fake_mem_read_hook(log_read, &l);
    run(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);

    CHECK_EQ(fake_mem_writes, w0);
    CHECK_MEM(psc, psc_before, sizeof psc);
    CHECK_MEM(cpm, cpm_before, sizeof cpm);
    CHECK_MEM(ptd, ptd_before, sizeof ptd);
    CHECK_EQ(l.n, 6 + 8); /* six 64-bit words and eight 32-bit words, no retry, no second pass */
    if (l.n == 14) {
        static const u64 a[6] = {0x210e20020ULL, 0x211e20020ULL, 0x212e20020ULL, 0x210e440f8ULL, 0x211e440f8ULL, 0x212e440f8ULL};

        for (u32 i = 0; i < 6; i++) {
            CHECK_EQ(l.addr[i], a[i]);
            CHECK_EQ(l.len[i], 8);
        }
        for (u32 i = 0; i < 8; i++) {
            CHECK_EQ(l.addr[6 + i], 0x284240000ULL + 4 * i);
            CHECK_EQ(l.len[6 + i], 4);
        }
    }
}

TEST(hwprobe_small_buffer)
{
    char buf[32];
    size_t n;

    memset(buf, 'x', sizeof buf);
    n = run(buf, sizeof buf);
    CHECK(n < sizeof buf);
    CHECK_EQ(n, strlen(buf));
    CHECK(buf[n] == 0);
    CHECK(n > 0 && buf[n - 1] == '\n'); /* a cut text still ends in a newline, like dbg_usbpt_format */
    CHECK_EQ(n, 31);
    CHECK(strncmp(buf, "hwprobe: rows 7 read-only\nhwpr", 30) == 0);

    memset(buf, 'x', sizeof buf);
    CHECK_EQ(run(buf, 0), 0);
    CHECK(buf[0] == 'x'); /* cap 0 touches nothing */
    CHECK_EQ(run(buf, 1), 0);
    CHECK(buf[0] == 0);
    n = run(buf, 2);
    CHECK(n < 2);
    CHECK_EQ(n, strlen(buf));
}

/* an invalid row table or callback prints no row and reads nothing */
TEST(hwprobe_bad_input)
{
    char buf[128];
    struct hwprobe_row bad[3] = {
        {"W3", 0x210e20020ULL, 3, 1},  /* width 3 */
        {"C0", 0x210e20020ULL, 8, 0},  /* count 0 */
        {NULL, 0x210e20020ULL, 8, 1},  /* no name */
    };
    u64 w0 = fake_mem_writes;
    struct log l;

    memset(&l, 0, sizeof l);
    setup();
    fake_mem_read_hook(log_read, &l);
    CHECK_EQ(dbg_hwprobe_format(bad, 3, rd_mmio, NULL, buf, sizeof buf), strlen(buf));
    CHECK_STR(buf, "hwprobe: rows 3 read-only\nhwprobe W3 0x210e20020 bad row\nhwprobe C0 0x210e20020 bad row\nhwprobe ? 0x210e20020 bad row\n");
    CHECK_EQ(dbg_hwprobe_format(hwprobe_rows, hwprobe_nrows, NULL, NULL, buf, sizeof buf), strlen(buf));
    CHECK_STR(buf, "hwprobe: rows 7 read-only\nhwprobe: no reader\n");
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 0);
    CHECK_EQ(fake_mem_writes, w0);
}

/* a reader that does the real read and then reports an SError pending at one address (the contract's 2), like the monitor binding */
static int rd_serror_at(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    int rc = rd_mmio(NULL, addr, width, val, esr);

    return !rc && addr == *(u64 *)ctx ? 2 : rc;
}

TEST(hwprobe_serror_stops)
{
    char buf[1024];
    u64 at = 0x211e20020ULL;
    struct log l;

    memset(&l, 0, sizeof l);
    setup();
    fake_mem_read_hook(log_read, &l);
    dbg_hwprobe_format(hwprobe_rows, hwprobe_nrows, rd_serror_at, &at, buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_STR(buf,
              "hwprobe: rows 7 read-only\n"
              "hwprobe PSC0 0x210e20020 = 0x0000000000000006\n"
              "hwprobe PSC1 0x211e20020 serror\n");
    CHECK_EQ(l.n, 2); /* PSC0, then PSC1 once; no retry, no PSC2 */
}

TEST(hwprobe_serror_in_row_keeps_prefix)
{
    char buf[1024];
    u64 at = 0x284240008ULL; /* PTD word 2 */

    setup();
    dbg_hwprobe_format(hwprobe_rows, hwprobe_nrows, rd_serror_at, &at, buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe PTD0 0x284240000 = 0x11110000 0x22220001\n") != NULL);
    CHECK(strstr(buf, "hwprobe PTD0 0x284240008 serror\n") != NULL);
    CHECK(strstr(buf, "0x33330002") == NULL);
    CHECK(strstr(buf, "fault") == NULL);
    CHECK(strlen(buf) > 0 && buf[strlen(buf) - 1] == '\n');
    CHECK(strstr(buf + strlen(buf) - 31, "PTD0 0x284240008 serror\n") != NULL); /* the walk ends there */
}

/* a fault in the middle of a multi-word row keeps the words already read on a line of their own, then ends the walk */
TEST(hwprobe_fault_in_row_keeps_prefix)
{
    char buf[1024];
    struct log l;
    u32 hits = 0;

    memset(&l, 0, sizeof l);
    setup();
    fake_mem_fault(0x28424000cULL, 4); /* PTD word 3 */
    fake_mem_read_hook(log_read, &l);
    run(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 10); /* six 64-bit words, PTD words 0..2, the faulting word 3 once */
    for (u32 i = 0; i < l.n && i < 32; i++)
        hits += l.addr[i] == 0x28424000cULL;
    CHECK_EQ(hits, 1);
    CHECK(strstr(buf, "hwprobe PTD0 0x284240000 = 0x11110000 0x22220001 0x33330002\n") != NULL);
    CHECK(strstr(buf, "hwprobe PTD0 0x28424000c fault esr=0x96000005\n") != NULL);
    CHECK(strstr(buf, "0x44440003") == NULL);
    CHECK(strstr(buf, "hwprobe PSC2 ") != NULL && strstr(buf, "hwprobe CPM2 ") != NULL);
    CHECK(strlen(buf) > 0 && buf[strlen(buf) - 1] == '\n');
}

TEST(hwprobe_fault_stops)
{
    char buf[1024];
    static const char tail[] = "hwprobe PSC1 0x211e20020 fault esr=0x96000005\n";
    size_t n;
    struct log l;

    memset(&l, 0, sizeof l);
    setup();
    fake_mem_fault(0x211e20020ULL, 8);
    fake_mem_read_hook(log_read, &l);
    n = run(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(l.n, 2); /* PSC0, then the faulting PSC1 once: no retry, nothing after */
    if (l.n == 2) {
        CHECK_EQ(l.addr[0], 0x210e20020ULL);
        CHECK_EQ(l.addr[1], 0x211e20020ULL);
    }
    CHECK_EQ(n, strlen(buf));
    CHECK_STR(buf,
              "hwprobe: rows 7 read-only\n"
              "hwprobe PSC0 0x210e20020 = 0x0000000000000006\n"
              "hwprobe PSC1 0x211e20020 fault esr=0x96000005\n");
    CHECK(n >= sizeof tail - 1 && strcmp(buf + n - (sizeof tail - 1), tail) == 0);
    CHECK(strstr(buf, "PSC2") == NULL);
}

/* ---- plan task BU2-2: `hwprobe ptd`, the second table (PTD range 27 and the AON PTD peek slots), plus decoded lines ----
 * The six rows are mapped onto host buffers planted with a known pattern; the decode entries are planted at their slots. The fault
 * test is last because the fake has no unmap. */
#define PTD_PA_(base, slot) ((base) + 16ULL * (slot))

static u64 pb_ptd16[4], pb_ptd27[18], pb_aonp[86], pb_aonm1[28], pb_aonsm[6], pb_aonrc[28];
static bool ptd_mapped;

static void plant_ptd(void)
{
    u64 *rows[6] = {pb_ptd16, pb_ptd27, pb_aonp, pb_aonm1, pb_aonsm, pb_aonrc};
    static const u32 n[6] = {4, 18, 86, 28, 6, 28};

    if (ptd_mapped)
        return;
    ptd_mapped = true;
    for (u32 r = 0; r < 6; r++)
        for (u32 i = 0; i < n[r]; i++)
            rows[r][i] = 0x5a00000000000000ULL + ((u64)r << 32) + i * 0x11;
    /* decode entries: value at the slot, meta in the next word */
    pb_aonp[(0x1a - 0x16) * 2] = 0x0000800000000000ULL; /* p0TR */
    pb_aonp[(0x1a - 0x16) * 2 + 1] = 0xc02;
    pb_aonp[(0x2b - 0x16) * 2] = 0x0200400000000000ULL; /* m0TR */
    pb_aonp[(0x2b - 0x16) * 2 + 1] = 0x402;
    pb_aonp[(0x38 - 0x16) * 2] = 0; /* p0Tr */
    pb_aonp[(0x38 - 0x16) * 2 + 1] = 0;
    pb_aonm1[(0x66 - 0x62) * 2] = 0x0001000100000000ULL; /* m1TR */
    pb_aonm1[(0x66 - 0x62) * 2 + 1] = 0x1;
    pb_aonrc[(0x100 - 0xfc) * 2] = 0x3c00; /* RCP2 */
    pb_aonrc[(0x100 - 0xfc) * 2 + 1] = 0x802;
    pb_aonrc[(0x101 - 0xfc) * 2] = 0x3e00; /* RCP3 */
    pb_aonrc[(0x101 - 0xfc) * 2 + 1] = 0x402;
    pb_aonrc[(0x102 - 0xfc) * 2] = 0x7bff; /* RCP4 */
    pb_aonrc[(0x102 - 0xfc) * 2 + 1] = 0x3;
    pb_aonrc[(0x104 - 0xfc) * 2] = 0x7c00; /* RCD0 */
    pb_aonrc[(0x104 - 0xfc) * 2 + 1] = 0;
    pb_aonrc[(0x106 - 0xfc) * 2] = 0; /* RCD2 */
    pb_aonrc[(0x106 - 0xfc) * 2 + 1] = 0;
    fake_mem_map(0x284242580ULL, pb_ptd16, sizeof pb_ptd16);
    fake_mem_map(0x2842429a0ULL, pb_ptd27, sizeof pb_ptd27);
    fake_mem_map(0x28cde0160ULL, pb_aonp, sizeof pb_aonp);
    fake_mem_map(0x28cde0620ULL, pb_aonm1, sizeof pb_aonm1);
    fake_mem_map(0x28cde0e40ULL, pb_aonsm, sizeof pb_aonsm);
    fake_mem_map(0x28cde0fc0ULL, pb_aonrc, sizeof pb_aonrc);
}

static u64 pscratch[HWPROBE_PTD_WORDS];

static size_t run_ptd(char *buf, size_t cap)
{
    plant_ptd();
    return dbg_hwprobe_format_ptd(rd_mmio, NULL, pscratch, HWPROBE_PTD_WORDS, buf, cap);
}

TEST(hwprobe_ptd_table_fixed)
{
    static const struct {
        const char *name;
        u64 pa;
        u32 width, count;
    } want[6] = {
        {"PTD16", 0x284242580ULL, 8, 4},  {"PTD27", 0x2842429a0ULL, 8, 18}, {"AONP", 0x28cde0160ULL, 8, 86},
        {"AONM1", 0x28cde0620ULL, 8, 28}, {"AONSM", 0x28cde0e40ULL, 8, 6},  {"AONRC", 0x28cde0fc0ULL, 8, 28},
    };
    u32 sum = 0;

    CHECK_EQ(hwprobe_ptd_nrows, 6);
    CHECK_EQ(HWPROBE_PTD_WORDS, 170);
    for (u32 i = 0; i < 6 && i < hwprobe_ptd_nrows; i++) {
        const struct hwprobe_row *r = &hwprobe_ptd_rows[i];
        u64 end = r->pa + 8ULL * r->count;
        bool in_pmgr = r->pa >= PTD_PMGR_DB_BASE && end <= PTD_PMGR_DB_BASE + PTD_PMGR_DB_SIZE;
        bool in_peek = r->pa >= PTD_AON_PEEK_BASE && end <= PTD_AON_PEEK_BASE + PTD_AON_WIN_SIZE;

        CHECK_STR(r->name, want[i].name);
        CHECK_EQ(r->pa, want[i].pa);
        CHECK_EQ(r->width, want[i].width);
        CHECK_EQ(r->count, want[i].count);
        CHECK(in_pmgr || in_peek);
        sum += r->count;
    }
    CHECK_EQ(sum, HWPROBE_PTD_WORDS);
    /* each row address is ptd_slot_pa(base, 0x4000, ADT start slot) */
    {
        u64 pa;

        CHECK(ptd_slot_pa(PTD_PMGR_DB_BASE, PTD_PMGR_DB_SIZE, 0x258, &pa));
        CHECK_EQ(pa, hwprobe_ptd_rows[0].pa);
        CHECK(ptd_slot_pa(PTD_PMGR_DB_BASE, PTD_PMGR_DB_SIZE, 0x29a, &pa));
        CHECK_EQ(pa, hwprobe_ptd_rows[1].pa);
        CHECK(ptd_slot_pa(PTD_AON_PEEK_BASE, PTD_AON_WIN_SIZE, 0x16, &pa));
        CHECK_EQ(pa, hwprobe_ptd_rows[2].pa);
        CHECK(ptd_slot_pa(PTD_AON_PEEK_BASE, PTD_AON_WIN_SIZE, 0x62, &pa));
        CHECK_EQ(pa, hwprobe_ptd_rows[3].pa);
        CHECK(ptd_slot_pa(PTD_AON_PEEK_BASE, PTD_AON_WIN_SIZE, 0xe4, &pa));
        CHECK_EQ(pa, hwprobe_ptd_rows[4].pa);
        CHECK(ptd_slot_pa(PTD_AON_PEEK_BASE, PTD_AON_WIN_SIZE, 0xfc, &pa));
        CHECK_EQ(pa, hwprobe_ptd_rows[5].pa);
    }
    /* the H0 table is untouched */
    CHECK_EQ(hwprobe_nrows, 7);
    CHECK_STR(hwprobe_rows[6].name, "PTD0");
    CHECK_EQ(hwprobe_rows[6].pa, 0x284240000ULL);
}

TEST(hwprobe_ptd_lines)
{
    static char buf[16384];
    char want[512];
    size_t n = run_ptd(buf, sizeof buf);
    int k;

    CHECK_EQ(n, strlen(buf));
    CHECK(strncmp(buf, "hwprobe: rows 6 read-only\n", 26) == 0);
    k = snprintf(want, sizeof want, "hwprobe PTD27 0x2842429a0 =");
    for (u32 i = 0; i < 18; i++)
        k += snprintf(want + k, sizeof want - k, " 0x%016llx", (unsigned long long)pb_ptd27[i]);
    snprintf(want + k, sizeof want - k, "\n");
    CHECK(strstr(buf, want) != NULL);
    CHECK(strstr(buf, "hwprobe PTD16 0x284242580 = 0x5a00000000000000 0x5a00000000000011 ") != NULL);
    CHECK(strstr(buf, "hwprobe AONRC 0x28cde0fc0 = ") != NULL);
    CHECK(strstr(buf, "hwprobe dec p0TR q24=0x00800000 alt=0 ts=0x3 fl=2\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec m0TR q24=0x00c00000 alt=1 ts=0x1 fl=2\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec p0Tr q24=0x01000000 alt=0 ts=0x0 fl=0\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec m1TR q24=0xffffff00 alt=0 ts=0x0 fl=1\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCP2 mw=1000 ts=0x2 fl=2\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCP3 mw=1500 ts=0x1 fl=2\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCP4 mw=65504000 ts=0x0 fl=3\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCD0 mw=4294967295 ts=0x0 fl=0\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCD2 mw=0 ts=0x0 fl=0\n") != NULL);
    CHECK(strstr(buf, "not read") == NULL);
    /* the decoded lines are the nine last lines, TR entries then budgets, in the plan's order */
    {
        const char *d = strstr(buf, "hwprobe dec ");
        u32 lines = 0;

        CHECK(d != NULL);
        for (const char *c = d ? d : ""; *c; c++)
            lines += *c == '\n';
        CHECK_EQ(lines, 9);
        CHECK(d && strncmp(d, "hwprobe dec p0TR ", 17) == 0);
        CHECK(strstr(buf, "dec RCD2 ") > strstr(buf, "dec RCP2 "));
        CHECK(strstr(buf, "dec m1TR ") < strstr(buf, "dec RCP2 "));
    }
}

/* nothing is written and every read is inside the two read windows; 170 reads, once each, in table order */
static struct {
    u32 n;
    u64 addr[400];
    u64 len[400];
} plog;

static void plog_read(u64 addr, u64 len, void *ctx)
{
    (void)ctx;
    if (plog.n < 400) {
        plog.addr[plog.n] = addr;
        plog.len[plog.n] = len;
    }
    plog.n++;
}

TEST(hwprobe_ptd_reads_only)
{
    static char buf[16384];
    u64 w0 = fake_mem_writes;

    plant_ptd();
    plog.n = 0;
    fake_mem_read_hook(plog_read, NULL);
    run_ptd(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(plog.n, HWPROBE_PTD_WORDS);
    for (u32 i = 0; i < plog.n && i < 400; i++) {
        u64 a = plog.addr[i];

        CHECK_EQ(plog.len[i], 8);
        CHECK((a >= 0x284240000ULL && a + 8 <= 0x284244000ULL) || (a >= 0x28cde0000ULL && a + 8 <= 0x28cde4000ULL));
        /* never the AON dashboard, the update windows or the config window */
        CHECK(!(a >= 0x28cdc0000ULL && a < 0x28cde0000ULL));
        CHECK(!(a >= 0x284250000ULL && a < 0x284254000ULL));
    }
    if (plog.n == HWPROBE_PTD_WORDS) {
        CHECK_EQ(plog.addr[0], 0x284242580ULL);
        CHECK_EQ(plog.addr[4], 0x2842429a0ULL);
        CHECK_EQ(plog.addr[HWPROBE_PTD_WORDS - 1], 0x28cde0fc0ULL + 27 * 8);
    }
}

TEST(hwprobe_ptd_scratch_small)
{
    static char buf[1024];
    u64 small[HWPROBE_PTD_WORDS];

    plant_ptd();
    plog.n = 0;
    fake_mem_read_hook(plog_read, NULL);
    dbg_hwprobe_format_ptd(rd_mmio, NULL, small, HWPROBE_PTD_WORDS - 1, buf, sizeof buf);
    CHECK_STR(buf, "hwprobe: ptd scratch too small\n");
    dbg_hwprobe_format_ptd(rd_mmio, NULL, NULL, HWPROBE_PTD_WORDS, buf, sizeof buf);
    CHECK_STR(buf, "hwprobe: ptd scratch too small\n");
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(plog.n, 0);
}

/* last: the fake has no unmap, so the fault stays */
TEST(zz_hwprobe_ptd_fault_stops)
{
    static char buf[16384];

    plant_ptd();
    fake_mem_fault(0x28cde0300ULL, 8); /* slot 0x30, inside AONP */
    run_ptd(buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe AONP 0x28cde0160 = 0x") != NULL);
    CHECK(strstr(buf, "hwprobe AONP 0x28cde0300 fault esr=0x96000005\n") != NULL);
    CHECK(strstr(buf, "hwprobe AONM1") == NULL);
    CHECK(strstr(buf, "hwprobe AONSM") == NULL);
    CHECK(strstr(buf, "hwprobe AONRC") == NULL);
    CHECK(strstr(buf, "hwprobe dec p0TR q24=0x00800000 alt=0 ts=0x3 fl=2\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec m0TR q24=0x00c00000 alt=1 ts=0x1 fl=2\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec p0Tr not read\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec m1TR not read\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCP2 not read\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCP3 not read\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCP4 not read\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCD0 not read\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec RCD2 not read\n") != NULL);
}

/* ---- plan task BU3-2: `hwprobe tsens`, the third table (nine cluster sensor samples and three alarm flag words) ----
 * Twelve 32-bit words mapped onto host buffers. Samples are at offset 0 of their 0x200 slot; alarm words at base + 0x1008. The fault
 * test is last because the fake has no unmap. */
#define TS_N 12
static const u64 ts_pa[TS_N] = {
    0x212ee4000ULL, 0x210ee4000ULL, 0x211ee4000ULL, 0x212eec600ULL, 0x212ef4000ULL, 0x210eec600ULL,
    0x210ef4000ULL, 0x211eec600ULL, 0x211ef4000ULL, 0x212ee1008ULL, 0x210ee1008ULL, 0x211ee1008ULL,
};
static const char *const ts_name[TS_N] = {"TSP0", "TSM0", "TSM1", "TSP1", "TSP2", "TSM0S1", "TSM0S2", "TSM1S1", "TSM1S2", "ALP0", "ALM0", "ALM1"};
static u32 ts_buf[TS_N];
static bool ts_mapped;

static void plant_ts(void)
{
    if (!ts_mapped) {
        ts_mapped = true;
        for (u32 i = 0; i < TS_N; i++)
            fake_mem_map(ts_pa[i], &ts_buf[i], 4);
    }
    for (u32 i = 0; i < TS_N; i++)
        ts_buf[i] = 0x80000100u + i; /* a valid sample, t64 = 256 + i */
    ts_buf[0] = 0x80000a00u;
    ts_buf[1] = 0x00001900u;
    ts_buf[9] = 0x03000000u;
    ts_buf[10] = 0x01000000u;
    ts_buf[11] = 0;
}

static u64 tscratch[HWPROBE_TSENS_WORDS];

static size_t run_ts(char *buf, size_t cap)
{
    plant_ts();
    return dbg_hwprobe_format_tsens(rd_mmio, NULL, tscratch, HWPROBE_TSENS_WORDS, buf, cap);
}

TEST(hwprobe_tsens_table_fixed)
{
    static const u8 cl[TS_N] = {2, 0, 1, 2, 2, 0, 0, 1, 1, 2, 0, 1};
    static const u8 sub[9] = {0, 0, 0, 1, 2, 1, 2, 1, 2};
    static const u8 idx[9] = {0, 0, 0, 3, 0, 3, 0, 3, 0};

    CHECK_EQ(HWPROBE_TSENS_WORDS, 12);
    CHECK_EQ(hwprobe_tsens_nrows, 12);
    for (u32 i = 0; i < TS_N && i < hwprobe_tsens_nrows; i++) {
        const struct hwprobe_row *r = &hwprobe_tsens_rows[i];
        u64 pa, off = (r->pa - tsens_cluster_base[cl[i]]) & 0x7fff;

        CHECK_STR(r->name, ts_name[i]);
        CHECK_EQ(r->pa, ts_pa[i]);
        CHECK_EQ(r->width, 4);
        CHECK_EQ(r->count, 1);
        CHECK(r->pa >= tsens_cluster_base[cl[i]] && r->pa < tsens_cluster_base[cl[i]] + 0x30000);
        CHECK(off == 0x4000 || off == 0x4600 || off == 0x1008);
        if (i < 9) {
            CHECK(tsens_sample_pa(cl[i], sub[i], idx[i], &pa));
            CHECK_EQ(pa, r->pa);
        } else {
            CHECK(tsens_alarm_pa(cl[i], 0, 0, &pa));
            CHECK_EQ(pa, r->pa);
        }
        /* never the set/clear and trip words (+0x1000, +0x1004, +0x1014, +0x1018) nor offset 0x000/0x004/0x014/0x018 of a sensor slot */
        {
            u64 inblk = (r->pa - tsens_cluster_base[cl[i]]) & 0x7fff;
            u64 slot = inblk >= 0x4000 ? (inblk - 0x4000) & 0x1ff : 0xffff;

            CHECK(inblk != 0x1000 && inblk != 0x1004 && inblk != 0x1014 && inblk != 0x1018);
            CHECK(slot == 0 || slot == 0xffff);
        }
    }
    /* the H0 and ptd tables are untouched */
    CHECK_EQ(hwprobe_nrows, 7);
    CHECK_EQ(hwprobe_ptd_nrows, 6);
    CHECK_STR(hwprobe_rows[6].name, "PTD0");
    CHECK_STR(hwprobe_ptd_rows[5].name, "AONRC");
}

TEST(hwprobe_tsens_lines)
{
    static char buf[4096];
    size_t n = run_ts(buf, sizeof buf);

    CHECK_EQ(n, strlen(buf));
    CHECK(strncmp(buf, "hwprobe: rows 12 read-only\n", 27) == 0);
    CHECK(strstr(buf, "hwprobe TSP0 0x212ee4000 = 0x80000a00\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSP0 id=7 valid=1 t64=2560 mC=40000 calmC=53625\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSM0 id=30 valid=0 t64=6400 mC=100000 calmC=113625\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSM1 id=50 valid=1 t64=258 ") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSP1 id=19 valid=1 t64=259 mC=4046 calmC=") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSP2 id=24 ") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSM0S1 id=39 ") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSM0S2 id=41 ") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSM1S1 id=59 ") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSM1S2 id=61 ") != NULL);
    CHECK(strstr(buf, "hwprobe dec ALP0 al0=1 al1=1\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec ALM0 al0=1 al1=0\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec ALM1 al0=0 al1=0\n") != NULL);
    CHECK(strstr(buf, "not read") == NULL);
    /* the twelve decoded lines come after the row lines, in table order */
    {
        const char *d = strstr(buf, "hwprobe dec ");
        u32 lines = 0;

        CHECK(d != NULL);
        for (const char *c = d ? d : ""; *c; c++)
            lines += *c == '\n';
        CHECK_EQ(lines, 12);
        CHECK(d && strncmp(d, "hwprobe dec TSP0 ", 17) == 0);
        CHECK(strstr(buf, "hwprobe ALM1 0x211ee1008 = ") < d);
        CHECK(strstr(buf, "dec ALM1 ") > strstr(buf, "dec ALP0 "));
    }
}

/* nothing is written; twelve 4-byte reads, once each, at the table addresses, in table order */
TEST(hwprobe_tsens_reads_only)
{
    static char buf[4096];
    u64 w0 = fake_mem_writes;

    plant_ts();
    plog.n = 0;
    fake_mem_read_hook(plog_read, NULL);
    run_ts(buf, sizeof buf);
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(fake_mem_writes, w0);
    CHECK_EQ(plog.n, 12);
    for (u32 i = 0; i < plog.n && i < 12; i++) {
        CHECK_EQ(plog.len[i], 4);
        CHECK_EQ(plog.addr[i], ts_pa[i]);
    }
}

TEST(hwprobe_tsens_scratch_small)
{
    static char buf[1024];
    u64 small[HWPROBE_TSENS_WORDS];

    plant_ts();
    plog.n = 0;
    fake_mem_read_hook(plog_read, NULL);
    dbg_hwprobe_format_tsens(rd_mmio, NULL, small, HWPROBE_TSENS_WORDS - 1, buf, sizeof buf);
    CHECK_STR(buf, "hwprobe: tsens scratch too small\n");
    dbg_hwprobe_format_tsens(rd_mmio, NULL, NULL, HWPROBE_TSENS_WORDS, buf, sizeof buf);
    CHECK_STR(buf, "hwprobe: tsens scratch too small\n");
    fake_mem_read_hook(NULL, NULL);
    CHECK_EQ(plog.n, 0);
}

/* a reader that reports an SError pending at one address: the word is not recorded, the walk ends, the later rows are not read */
TEST(hwprobe_tsens_serror_stops)
{
    static char buf[4096];
    u64 at = 0x212eec600ULL;

    plant_ts();
    dbg_hwprobe_format_tsens(rd_serror_at, &at, tscratch, HWPROBE_TSENS_WORDS, buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe TSP1 0x212eec600 serror\n") != NULL);
    CHECK(strstr(buf, "hwprobe TSP2 ") == NULL);
    CHECK(strstr(buf, "hwprobe dec TSM1 id=50 valid=1") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSP1 not read\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec ALM1 not read\n") != NULL);
}

/* last: the fake has no unmap, so the fault stays */
TEST(zz_hwprobe_tsens_fault_stops)
{
    static char buf[4096];

    plant_ts();
    fake_mem_fault(0x212eec600ULL, 4);
    run_ts(buf, sizeof buf);
    CHECK(strstr(buf, "hwprobe TSP0 0x212ee4000 = 0x80000a00\n") != NULL);
    CHECK(strstr(buf, "hwprobe TSM0 0x210ee4000 = ") != NULL);
    CHECK(strstr(buf, "hwprobe TSM1 0x211ee4000 = ") != NULL);
    CHECK(strstr(buf, "hwprobe TSP1 0x212eec600 fault esr=0x96000005\n") != NULL);
    CHECK(strstr(buf, "hwprobe TSP2 ") == NULL);
    CHECK(strstr(buf, "hwprobe ALP0 ") == NULL);
    CHECK(strstr(buf, "hwprobe dec TSP0 id=7 valid=1 t64=2560 mC=40000 calmC=53625\n") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSM0 id=30 valid=0 ") != NULL);
    CHECK(strstr(buf, "hwprobe dec TSM1 id=50 valid=1 ") != NULL);
    for (u32 i = 3; i < TS_N; i++) {
        char want[48];

        snprintf(want, sizeof want, "hwprobe dec %s not read\n", ts_name[i]);
        CHECK(strstr(buf, want) != NULL);
    }
}
