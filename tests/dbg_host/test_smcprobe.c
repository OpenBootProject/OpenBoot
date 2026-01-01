// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* smc_probe.c: read-only SMC key walk (#KEY, by-index, key-info, read-key of T/F/P keys and mTPL) against the
 * scripted fake SMC; the fake fills a fake shmem from its on_send hook, as the SMC fills the real one. */
#include "dbg_test.h"
#include "fake_smc.h"
#include "smc_engine.h"
#include "smc_probe.h"
#include "smc_proto.h"
#include "smc_value.h"
#include <string.h>

#define MAXL 32
#define MAXREC 8

struct rec {
    u32 key;
    u8 info[6];
    u8 big[32]; /* read-key data over 4 bytes, copied into shmem when the read is sent */
};

struct world {
    struct fake_smc f;
    struct smc_engine e;
    struct smc_probe p;
    char l[MAXL][SMC_PROBE_LINE_MAX];
    u32 n;
    u8 shmem[32];
    struct rec recs[MAXREC];
    u32 nrec;
    s32 crash_at_index;   /* by-index request that crashes the transport (-1: none) */
    s32 advance_at_index; /* by-index request that moves the fake clock by advance_us (-1: none) */
    u64 advance_us;
    s32 crash_op;  /* test-only: opcode (-1: none) whose request with argument crash_arg crashes the transport */
    u32 crash_arg;
    u32 rd_calls;
    u32 names[64];
    u64 delay_us; /* reply delay of every scripted answer */
    s32 advance_at_info; /* key-info request of this key (0: none) moves the fake clock by advance_us */
};

static struct world W;

static void put(void *ctx, const char *line)
{
    struct world *w = ctx;
    CHECK(w->n < MAXL);
    CHECK(strlen(line) < SMC_PROBE_LINE_MAX);
    if (w->n < MAXL) {
        strncpy(w->l[w->n], line, SMC_PROBE_LINE_MAX - 1);
        w->l[w->n][SMC_PROBE_LINE_MAX - 1] = 0;
    }
    w->n++;
}

static struct rec *find_rec(struct world *w, u32 key)
{
    for (u32 i = 0; i < w->nrec; i++)
        if (w->recs[i].key == key)
            return &w->recs[i];
    return NULL;
}

static void on_send(struct fake_smc *f, u64 msg, void *ctx)
{
    struct world *w = ctx;
    u8 op = (u8)msg;
    u32 arg = (u32)(msg >> 32);
    struct rec *r;
    if (op == SMC_OP_GET_KEY_INFO && (r = find_rec(w, arg)))
        memcpy(w->shmem, r->info, sizeof(r->info));
    if (op == SMC_OP_READ_KEY && ((msg >> 16) & 0xff) > 4 && (r = find_rec(w, arg)))
        memcpy(w->shmem, r->big, (msg >> 16) & 0xff);
    if (op == SMC_OP_GET_KEY_BY_INDEX && w->crash_at_index >= 0 && arg == (u32)w->crash_at_index)
        f->crash = true;
    if (w->crash_op >= 0 && op == (u8)w->crash_op && arg == w->crash_arg)
        f->crash = true;
    if (op == SMC_OP_GET_KEY_INFO && w->advance_at_info && arg == (u32)w->advance_at_info)
        fake_smc_advance(f, w->advance_us);
    if (op == SMC_OP_GET_KEY_BY_INDEX && w->advance_at_index >= 0 && arg == (u32)w->advance_at_index)
        fake_smc_advance(f, w->advance_us);
}

static void setup(struct world *w, u64 step_us)
{
    memset(w, 0, sizeof(*w));
    w->crash_at_index = -1;
    w->advance_at_index = -1;
    w->crash_op = -1;
    w->advance_at_info = 0;
    for (u32 k = 0; k < sizeof(w->shmem); k++)
        w->shmem[k] = (u8)(0xc0 + k);
    fake_smc_init(&w->f, step_us);
    w->f.on_send = on_send;
    w->f.on_send_ctx = w;
    smc_eng_init(&w->e, fake_smc_xport(&w->f), SMC_REQ_TIMEOUT_US, 1);
}

/* the probe as cpuperf_boot.c builds it: names buffer of 64 */
static void probe_init(struct world *w)
{
    smc_probe_init(&w->p, &w->e, w->shmem, sizeof(w->shmem), put, w);
    smc_probe_set_names(&w->p, w->names, 64);
}

static u64 cmd_read(const char k[4], u8 size)
{
    u64 c = 0;
    smc_enc_read_key(smc_fourcc(k), size, &c);
    return c;
}

static u64 cmd_index(u32 i)
{
    u64 c = 0;
    smc_enc_get_key_by_index(i, &c);
    return c;
}

static u64 cmd_info(const char k[4])
{
    u64 c = 0;
    smc_enc_get_key_info(smc_fourcc(k), &c);
    return c;
}

static void script_count(struct world *w, u32 value)
{
    fake_smc_script(&w->f, cmd_read("#KEY", 4), 0, value, 4, w->delay_us, -1);
}

/* key `name` at index idx: by-index reply carries the name as its little-endian bytes; key-info record
 * {size, type[4], flags} at shmem offset 0; read-key reply `value` (sizes <= 4) or `big` (sizes > 4) */
static void script_key(struct world *w, u32 idx, const char name[4], u8 size, const char type[4], u8 flags,
                       u32 value, const u8 *big, bool readable)
{
    u32 namev = (u32)(u8)name[0] | (u32)(u8)name[1] << 8 | (u32)(u8)name[2] << 16 | (u32)(u8)name[3] << 24;
    fake_smc_script(&w->f, cmd_index(idx), 0, namev, 4, w->delay_us, -1);
    fake_smc_script(&w->f, cmd_info(name), 0, 0, 6, w->delay_us, -1);
    struct rec *r = &w->recs[w->nrec++];
    r->key = smc_fourcc(name);
    r->info[0] = size;
    memcpy(&r->info[1], type, 4);
    r->info[5] = flags;
    if (big)
        memcpy(r->big, big, size);
    if (readable)
        fake_smc_script(&w->f, cmd_read(name, size), 0, value, size, w->delay_us, -1);
}

/* the plan's four keys: TC0P flt 45.5, F0Ac flt 1200.0, mTPL sp78, ABCD ui8 (not read) */
static void script_four(struct world *w)
{
    script_count(w, 0x04000000); /* bytes 00 00 00 04: #KEY in reversed byte order */
    script_key(w, 0, "TC0P", 4, "flt ", 0x80, 0x42360000, NULL, true);
    script_key(w, 1, "F0Ac", 4, "flt ", 0x84, 0x44960000, NULL, true);
    script_key(w, 2, "mTPL", 2, "sp78", 0x80, 0x005f, NULL, true);
    script_key(w, 3, "ABCD", 1, "ui8 ", 0xd0, 0, NULL, false);
}

static u32 run(struct world *w)
{
    u32 steps = 0;
    while (smc_probe_step(&w->p) && steps < 100000)
        steps++;
    CHECK(steps < 100000);
    return steps;
}

static void check_lines(struct world *w, const char *const *want, u32 nwant)
{
    CHECK_EQ(w->n, nwant);
    for (u32 i = 0; i < nwant && i < w->n; i++)
        CHECK_STR(w->l[i], want[i]);
}

static const char *const FOUR_LINES[] = {
    "smc: #KEY raw=00000004 n=4",
    "smc: info0 shmem[00..1f]=04666c742080c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedf",
    "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 0us",
    "smc: key F0Ac len 4 type flt  flags 0x84 raw 00009644 rlen 4 val 1200000 0us",
    "smc: key mTPL len 2 type sp78 flags 0x80 raw 5f00 rlen 2 val 95000 0us",
    "smc: probe phase A done n=4 wanted=3 0us",
    "smc: key ABCD len 1 type ui8  flags 0xd0",
    "smc: probe done n=4",
};

TEST(probe_lines_exact)
{
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    probe_init(w);
    run(w);
    check_lines(w, FOUR_LINES, sizeof(FOUR_LINES) / sizeof(FOUR_LINES[0]));
    CHECK_EQ(w->p.state, SMC_PROBE_DONE);
    /* 1 count + 4 by-index + 4 key-info (ABCD's after phase A) + 3 reads (ABCD is not T/F/P/mTPL) */
    CHECK_EQ(w->f.nlog, 12);
    /* finished: further steps send nothing and print nothing */
    CHECK(!smc_probe_step(&w->p));
    CHECK_EQ(w->f.nlog, 12);
    CHECK_EQ(w->n, 8);
}

TEST(probe_sp78_decoded)
{
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0x01000000);
    script_key(w, 0, "mTPL", 2, "sp78", 0x80, 0x1234, NULL, true);
    probe_init(w);
    run(w);
    CHECK_EQ(w->n, 5);
    CHECK_STR(w->l[2], "smc: key mTPL len 2 type sp78 flags 0x80 raw 3412 rlen 2 val 52000 0us");
    CHECK_STR(w->l[3], "smc: probe phase A done n=1 wanted=1 0us");
    CHECK_STR(w->l[4], "smc: probe done n=1");
}

TEST(probe_no_shmem_info_na)
{
    static const char *const want[] = {
        "smc: #KEY raw=00000004 n=4", "smc: key TC0P info n/a", "smc: key F0Ac info n/a",
        "smc: key mTPL info n/a",     "smc: key ABCD info n/a", "smc: probe phase A done n=4 wanted=3 0us",
        "smc: probe phase B skip",    "smc: probe done n=4",
    };
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    smc_probe_init(&w->p, &w->e, NULL, 0, put, w);
    smc_probe_set_names(&w->p, w->names, 64);
    run(w);
    check_lines(w, want, sizeof(want) / sizeof(want[0]));
    CHECK_EQ(w->f.nlog, 5); /* count + 4 by-index; no key-info, no read */
    for (u32 i = 0; i < w->f.nlog; i++)
        CHECK((u8)w->f.log[i] != SMC_OP_GET_KEY_INFO);

    /* a shmem shorter than the 32 bytes the probe may touch counts as no shmem */
    setup(w, 0);
    script_four(w);
    smc_probe_init(&w->p, &w->e, w->shmem, SMC_PROBE_SHMEM_MIN - 1, put, w);
    smc_probe_set_names(&w->p, w->names, 64);
    run(w);
    check_lines(w, want, sizeof(want) / sizeof(want[0]));
    CHECK_EQ(w->f.nlog, 5);
}

TEST(probe_dead_stops)
{
    static const char *const want[] = {
        "smc: #KEY raw=00000004 n=4",
        "smc: info0 shmem[00..1f]=04666c742080c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedf",
        "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 0us",
        "smc: key F0Ac len 4 type flt  flags 0x84 raw 00009644 rlen 4 val 1200000 0us",
        "smc: probe stop dead i=2",
    };
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    w->crash_at_index = 2;
    probe_init(w);
    run(w);
    check_lines(w, want, sizeof(want) / sizeof(want[0]));
    CHECK_EQ(w->p.state, SMC_PROBE_STOPPED);
    CHECK(w->e.dead);
    u32 sent = w->f.nlog;
    CHECK(!smc_probe_step(&w->p));
    CHECK_EQ(w->f.nlog, sent);
    CHECK_EQ(w->n, 5);
}

/* crash the transport on one request; the walk must print only the stop line for the key in flight */
static void dead_case(u8 op, u32 arg, const char *const *want, u32 nwant)
{
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    w->crash_op = op;
    w->crash_arg = arg;
    probe_init(w);
    run(w);
    check_lines(w, want, nwant);
    CHECK_EQ(w->p.state, SMC_PROBE_STOPPED);
    CHECK(w->e.dead);
    u32 sent = w->f.nlog;
    CHECK(!smc_probe_step(&w->p));
    CHECK_EQ(w->f.nlog, sent);
    CHECK_EQ(w->n, nwant);
}

TEST(probe_dead_during_count)
{
    static const char *const want[] = {"smc: probe stop dead i=0"};
    dead_case(SMC_OP_READ_KEY, smc_fourcc("#KEY"), want, 1);
    CHECK_EQ(W.f.nlog, 1);
}

TEST(probe_dead_during_info)
{
    static const char *const want[] = {
        "smc: #KEY raw=00000004 n=4",
        "smc: info0 shmem[00..1f]=04666c742080c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedf",
        "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 0us",
        "smc: probe stop dead i=1",
    };
    dead_case(SMC_OP_GET_KEY_INFO, smc_fourcc("F0Ac"), want, 4);
    for (u32 i = 0; i < W.n; i++)
        CHECK(!strstr(W.l[i], "info err") && !strstr(W.l[i], "key F0Ac"));
}

TEST(probe_dead_during_read)
{
    static const char *const want[] = {
        "smc: #KEY raw=00000004 n=4",
        "smc: info0 shmem[00..1f]=04666c742080c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedf",
        "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 0us",
        "smc: key F0Ac len 4 type flt  flags 0x84 raw 00009644 rlen 4 val 1200000 0us",
        "smc: probe stop dead i=2",
    };
    /* mTPL is the last key that is read (ABCD is not) */
    dead_case(SMC_OP_READ_KEY, smc_fourcc("mTPL"), want, 5);
    for (u32 i = 0; i < W.n; i++)
        CHECK(!strstr(W.l[i], "read err") && !strstr(W.l[i], "probe done") && !strstr(W.l[i], "key mTPL"));
}

TEST(probe_dead_before_start)
{
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    w->e.dead = true;
    probe_init(w);
    CHECK(!smc_probe_step(&w->p));
    CHECK_EQ(w->n, 1);
    CHECK_STR(w->l[0], "smc: probe stop dead i=0");
    CHECK_EQ(w->f.nlog, 0);
}

TEST(probe_count_implausible)
{
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0xffffffff);
    probe_init(w);
    CHECK(!smc_probe_step(&w->p));
    CHECK_EQ(w->n, 1);
    CHECK_STR(w->l[0], "smc: #KEY raw=ffffffff n=bad");
    CHECK_EQ(w->f.nlog, 1); /* the #KEY read only */
    CHECK(!smc_probe_step(&w->p));
    CHECK_EQ(w->f.nlog, 1);

    /* 0 in both byte orders, and 4097 (above SMC_PROBE_MAX_KEYS) in both */
    setup(w, 0);
    script_count(w, 0);
    probe_init(w);
    CHECK(!smc_probe_step(&w->p));
    CHECK_STR(w->l[0], "smc: #KEY raw=00000000 n=bad");
    setup(w, 0);
    script_count(w, 0x01100000); /* bytes 00 00 10 01: BE 4097, LE 0x01100000 */
    probe_init(w);
    CHECK(!smc_probe_step(&w->p));
    CHECK_STR(w->l[0], "smc: #KEY raw=00001001 n=bad");
    CHECK_EQ(w->f.nlog, 1);
}

TEST(probe_count_le_fallback)
{
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0x00000001); /* bytes 01 00 00 00: BE 0x01000000 is out of range, LE 1 */
    script_key(w, 0, "ABCD", 1, "ui8 ", 0xd0, 0, NULL, false);
    probe_init(w);
    run(w);
    CHECK_STR(w->l[0], "smc: #KEY raw=01000000 n=1");
    CHECK_STR(w->l[w->n - 1], "smc: probe done n=1");

    /* SMC_PROBE_MAX_KEYS itself is accepted */
    setup(w, 0);
    script_count(w, 0x00100000); /* bytes 00 00 10 00: BE 4096 */
    probe_init(w);
    CHECK(smc_probe_step(&w->p));
    CHECK_STR(w->l[0], "smc: #KEY raw=00001000 n=4096");
}

TEST(probe_count_read_error)
{
    struct world *w = &W;
    setup(w, 0);
    fake_smc_script(&w->f, cmd_read("#KEY", 4), 0x84, 0, 4, 0, -1);
    probe_init(w);
    CHECK(!smc_probe_step(&w->p));
    CHECK_EQ(w->n, 1);
    CHECK_STR(w->l[0], "smc: #KEY err -5");
    CHECK_EQ(w->p.state, SMC_PROBE_STOPPED);
    CHECK_EQ(w->f.nlog, 1);
}

TEST(probe_only_read_opcodes)
{
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    probe_init(w);
    run(w);
    CHECK_EQ(w->f.nlog, 12);
    for (u32 i = 0; i < w->f.nlog; i++) {
        u8 op = (u8)w->f.log[i];
        CHECK(op == SMC_OP_READ_KEY || op == SMC_OP_GET_KEY_BY_INDEX || op == SMC_OP_GET_KEY_INFO);
    }
    /* the sequence: #KEY, then per key by-index, key-info, read (if read) */
    CHECK_EQ(w->f.log[0] & ~0xf000ULL, cmd_read("#KEY", 4));
    CHECK_EQ(w->f.log[1] & ~0xf000ULL, cmd_index(0));
    CHECK_EQ(w->f.log[2] & ~0xf000ULL, cmd_info("TC0P"));
    CHECK_EQ(w->f.log[3] & ~0xf000ULL, cmd_read("TC0P", 4));
    CHECK_EQ(w->f.log[7] & ~0xf000ULL, cmd_index(2));
    CHECK_EQ(w->f.log[9] & ~0xf000ULL, cmd_read("mTPL", 2));
    CHECK_EQ(w->f.log[10] & ~0xf000ULL, cmd_index(3));
    CHECK_EQ(w->f.log[11] & ~0xf000ULL, cmd_info("ABCD"));
}

TEST(probe_budget_stops)
{
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    w->advance_at_index = 1;
    w->advance_us = SMC_PROBE_BUDGET_US + 1;
    probe_init(w);
    run(w);
    CHECK_EQ(w->n, 4);
    CHECK_STR(w->l[2], "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 0us");
    CHECK_STR(w->l[3], "smc: probe stop budget i=1");
    CHECK_EQ(w->p.state, SMC_PROBE_STOPPED);
    CHECK_EQ(w->f.nlog, 5); /* nothing sent after the by-index of key 1 */

    /* exactly the budget is still inside it */
    setup(w, 0);
    script_four(w);
    w->advance_at_index = 1;
    w->advance_us = SMC_PROBE_BUDGET_US;
    probe_init(w);
    run(w);
    CHECK_EQ(w->n, sizeof(FOUR_LINES) / sizeof(FOUR_LINES[0]));
    for (u32 i = 0; i < w->n; i++)
        if (i != 5) /* phase A done carries the elapsed time, exactly the budget here */
            CHECK_STR(w->l[i], FOUR_LINES[i]);
    CHECK_STR(w->l[5], "smc: probe phase A done n=4 wanted=3 60000000us");
    CHECK_STR(w->l[7], "smc: probe done n=4");
}

static u8 counting_rd8(const u8 *a)
{
    W.rd_calls++;
    return *a;
}

TEST(probe_shmem_via_reader)
{
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    probe_init(w);
    smc_probe_set_rd8(&w->p, counting_rd8);
    run(w);
    check_lines(w, FOUR_LINES, sizeof(FOUR_LINES) / sizeof(FOUR_LINES[0]));
    /* every shmem byte the probe looks at goes through the reader: 4 key-info records of 6 bytes + one 32-byte dump */
    CHECK_EQ(w->rd_calls, 4 * 6 + 32);
}

TEST(probe_large_read_from_shmem)
{
    static const u8 big[8] = {0x00, 0x80, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00}; /* ioft 12.5 */
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0x01000000);
    script_key(w, 0, "PHPC", 8, "ioft", 0x80, 0, big, true);
    probe_init(w);
    run(w);
    CHECK_EQ(w->n, 5);
    CHECK_STR(w->l[2], "smc: key PHPC len 8 type ioft flags 0x80 raw 00800c0000000000 rlen 8 val 12500 0us");
}

TEST(probe_value_words)
{
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0x04000000);
    script_key(w, 0, "Tnan", 4, "flt ", 0x80, 0x7fc00000, NULL, true);  /* NaN */
    script_key(w, 1, "Tsat", 4, "flt ", 0x80, 0x7f000000, NULL, true);  /* 1.7e38 */
    script_key(w, 2, "Tbsz", 2, "flt ", 0x80, 0x1234, NULL, true);      /* flt of 2 bytes */
    script_key(w, 3, "Tbig", 40, "flt ", 0x80, 0, NULL, false);         /* size over 32: not read */
    probe_init(w);
    run(w);
    CHECK_EQ(w->n, 8);
    CHECK_STR(w->l[2], "smc: key Tnan len 4 type flt  flags 0x80 raw 0000c07f rlen 4 val nan 0us");
    CHECK_STR(w->l[3], "smc: key Tsat len 4 type flt  flags 0x80 raw 0000007f rlen 4 val sat 0us");
    CHECK_STR(w->l[4], "smc: key Tbsz len 2 type flt  flags 0x80 raw 3412 rlen 2 val badsize 0us");
    CHECK_STR(w->l[5], "smc: key Tbig len 40 type flt  flags 0x80 read skip size");
    CHECK_EQ(w->f.nlog, 1 + 4 + 4 + 3);
}

TEST(probe_errors_continue)
{
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0x03000000);
    /* index 0: SMC error on by-index */
    fake_smc_script(&w->f, cmd_index(0), 0x84, 0, 4, 0, -1);
    /* index 1: key-info error */
    fake_smc_script(&w->f, cmd_index(1), 0, 0x50433054 /* "T0CP" */, 4, 0, -1);
    fake_smc_script(&w->f, cmd_info("T0CP"), 0x84, 0, 6, 0, -1);
    /* index 2: read error */
    script_key(w, 2, "TC0P", 4, "flt ", 0x80, 0, NULL, false);
    fake_smc_script(&w->f, cmd_read("TC0P", 4), 0x85, 0, 4, 0, -1);
    probe_init(w);
    run(w);
    CHECK_EQ(w->n, 7);
    CHECK_STR(w->l[1], "smc: index 0 err -5");
    CHECK_STR(w->l[2], "smc: key T0CP info err -5");
    CHECK_STR(w->l[4], "smc: key TC0P len 4 type flt  flags 0x80 read err -5 0us");
    CHECK_STR(w->l[5], "smc: probe phase A done n=3 wanted=2 0us");
    CHECK_STR(w->l[6], "smc: probe done n=3");
    CHECK(!w->e.dead);
}

TEST(probe_latency_us)
{
    struct world *w = &W;
    setup(w, 10); /* every now_us() call moves the fake clock by 10 us */
    script_count(w, 0x01000000);
    script_key(w, 0, "TC0P", 4, "flt ", 0x80, 0x42360000, NULL, true);
    probe_init(w);
    run(w);
    CHECK_EQ(w->n, 5);
    /* clock reads between the two stamps of the read: run start, submit, one pump -> 4 steps of 10 us */
    CHECK_STR(w->l[2], "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 40us");
}

TEST(probe_null_args)
{
    struct world *w = &W;
    setup(w, 0);
    smc_probe_init(&w->p, NULL, w->shmem, sizeof(w->shmem), put, w);
    CHECK(!smc_probe_step(&w->p));
    CHECK_EQ(w->p.state, SMC_PROBE_STOPPED);
    CHECK(!smc_probe_step(NULL));
    /* no put: the walk runs, prints nothing */
    setup(w, 0);
    script_four(w);
    smc_probe_init(&w->p, &w->e, w->shmem, sizeof(w->shmem), NULL, NULL);
    run(w);
    CHECK_EQ(w->n, 0);
    CHECK_EQ(w->p.state, SMC_PROBE_DONE);
}


/* BU1-3: the reply length of the READ reply is printed; the decode still uses the key-info size. */
TEST(probe_rlen_printed)
{
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0x01000000);
    script_key(w, 0, "TC0P", 4, "flt ", 0x80, 0, NULL, false);
    fake_smc_script(&w->f, cmd_read("TC0P", 4), 0, 0x42360000, 2, 0, -1); /* size byte 2, not 4 */
    probe_init(w);
    run(w);
    CHECK_EQ(w->n, 5);
    CHECK_STR(w->l[2], "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 2 val 45500 0us");
}

/* every reply 50 ms late, engine at the probe timeout: the walk completes, no stop line, read lines end in 50000us;
 * with the default 20 ms timeout the first request is lost (the reason for the 3 s timeout) */
TEST(probe_slow_reply_3s)
{
    struct world *w = &W;
    setup(w, 0);
    w->f.idle_recv_advance_us = 10000; /* the clock moves 10 ms on every poll of an empty mailbox */
    w->delay_us = 50000;
    script_four(w);
    CHECK(smc_eng_set_timeout(&w->e, SMC_PROBE_REQ_TIMEOUT_US));
    probe_init(w);
    run(w);
    CHECK_EQ(w->p.state, SMC_PROBE_DONE);
    CHECK(!w->e.dead);
    CHECK_EQ(w->e.ctr.timeouts, 0);
    CHECK_EQ(w->n, 8);
    CHECK_STR(w->l[2], "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 50000us");
    CHECK_STR(w->l[3], "smc: key F0Ac len 4 type flt  flags 0x84 raw 00009644 rlen 4 val 1200000 50000us");
    CHECK_STR(w->l[4], "smc: key mTPL len 2 type sp78 flags 0x80 raw 5f00 rlen 2 val 95000 50000us");
    for (u32 i = 0; i < w->n; i++)
        CHECK(!strstr(w->l[i], "stop"));

    setup(w, 0);
    w->f.idle_recv_advance_us = 10000;
    w->delay_us = 50000;
    script_four(w);
    probe_init(w); /* default timeout */
    run(w);
    CHECK_EQ(w->p.state, SMC_PROBE_STOPPED);
    CHECK_STR(w->l[0], "smc: #KEY err -110");
}

/* the budget runs out while phase B walks the other keys: phase A and the key-infos before it stay printed */
TEST(probe_budget_in_phase_b)
{
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0x04000000);
    script_key(w, 0, "TC0P", 4, "flt ", 0x80, 0x42360000, NULL, true);
    script_key(w, 1, "ABCD", 1, "ui8 ", 0xd0, 0, NULL, false);
    script_key(w, 2, "EFGH", 1, "ui8 ", 0xd0, 0, NULL, false);
    script_key(w, 3, "IJKL", 1, "ui8 ", 0xd0, 0, NULL, false);
    w->advance_at_info = (s32)smc_fourcc("ABCD");
    w->advance_us = SMC_PROBE_BUDGET_US + 1;
    probe_init(w);
    run(w);
    static const char *const want[] = {
        "smc: #KEY raw=00000004 n=4",
        "smc: info0 shmem[00..1f]=04666c742080c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedf",
        "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 0us",
        "smc: probe phase A done n=4 wanted=1 0us",
        "smc: key ABCD len 1 type ui8  flags 0xd0",
        "smc: probe stop budget i=2",
    };
    check_lines(w, want, sizeof(want) / sizeof(want[0]));
    CHECK_EQ(w->p.state, SMC_PROBE_STOPPED);
    CHECK_EQ(w->f.nlog, 8); /* #KEY, 4 by-index, TC0P info and read, ABCD info; nothing after the stop */
}

/* no names buffer, or one smaller than the key count: phase B is skipped with its line */
TEST(probe_no_names_skips_phase_b)
{
    static const char *const want[] = {
        "smc: #KEY raw=00000004 n=4",
        "smc: info0 shmem[00..1f]=04666c742080c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedf",
        "smc: key TC0P len 4 type flt  flags 0x80 raw 00003642 rlen 4 val 45500 0us",
        "smc: key F0Ac len 4 type flt  flags 0x84 raw 00009644 rlen 4 val 1200000 0us",
        "smc: key mTPL len 2 type sp78 flags 0x80 raw 5f00 rlen 2 val 95000 0us",
        "smc: probe phase A done n=4 wanted=3 0us",
        "smc: probe phase B skip",
        "smc: probe done n=4",
    };
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    smc_probe_init(&w->p, &w->e, w->shmem, sizeof(w->shmem), put, w); /* no names */
    run(w);
    check_lines(w, want, sizeof(want) / sizeof(want[0]));
    CHECK_EQ(w->f.nlog, 11); /* no key-info for ABCD */
    CHECK_EQ(w->p.state, SMC_PROBE_DONE);

    setup(w, 0);
    script_four(w);
    smc_probe_init(&w->p, &w->e, w->shmem, sizeof(w->shmem), put, w);
    smc_probe_set_names(&w->p, w->names, 3); /* cap 3 < n 4 */
    run(w);
    check_lines(w, want, sizeof(want) / sizeof(want[0]));
    CHECK_EQ(w->f.nlog, 11);
    CHECK_EQ(w->names[0], smc_fourcc("TC0P"));
    CHECK_EQ(w->names[2], smc_fourcc("mTPL"));
}

/* phase A stores every name it gets (0 for a failed by-index); phase B reaches a key-info error and goes on */
TEST(probe_names_stored_and_phase_b_errors)
{
    struct world *w = &W;
    setup(w, 0);
    script_count(w, 0x03000000);
    fake_smc_script(&w->f, cmd_index(0), 0x84, 0, 4, 0, -1); /* by-index error: name 0 */
    fake_smc_script(&w->f, cmd_index(1), 0, 0x44434241 /* "ABCD" */, 4, 0, -1);
    fake_smc_script(&w->f, cmd_info("ABCD"), 0x84, 0, 6, 0, -1); /* phase B key-info error */
    script_key(w, 2, "EFGH", 1, "ui8 ", 0xd0, 0, NULL, false);
    probe_init(w);
    run(w);
    static const char *const want[] = {
        "smc: #KEY raw=00000003 n=3",
        "smc: index 0 err -5",
        "smc: probe phase A done n=3 wanted=0 0us",
        "smc: key ABCD info err -5",
        "smc: info0 shmem[00..1f]=0175693820d0c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedf",
        "smc: key EFGH len 1 type ui8  flags 0xd0",
        "smc: probe done n=3",
    };
    check_lines(w, want, sizeof(want) / sizeof(want[0]));
    CHECK_EQ(w->names[0], 0);
    CHECK_EQ(w->names[1], smc_fourcc("ABCD"));
    CHECK_EQ(w->names[2], smc_fourcc("EFGH"));
}

/* acceptance: the boot glue sets the probe timeout before the walk and 0 after it; the engine is then back at
 * SMC_REQ_TIMEOUT_US, also after a walk that stopped on a dead transport */
TEST(probe_timeout_restored_after_walk)
{
    struct world *w = &W;
    setup(w, 0);
    script_four(w);
    CHECK(smc_eng_set_timeout(&w->e, SMC_PROBE_REQ_TIMEOUT_US));
    CHECK_EQ(w->e.timeout_us, SMC_PROBE_REQ_TIMEOUT_US);
    probe_init(w);
    run(w);
    CHECK_EQ(w->p.state, SMC_PROBE_DONE);
    CHECK(smc_eng_set_timeout(&w->e, 0));
    CHECK_EQ(w->e.timeout_us, SMC_REQ_TIMEOUT_US);

    setup(w, 0);
    script_four(w);
    w->crash_at_index = 2;
    CHECK(smc_eng_set_timeout(&w->e, SMC_PROBE_REQ_TIMEOUT_US));
    probe_init(w);
    run(w);
    CHECK_EQ(w->p.state, SMC_PROBE_STOPPED);
    CHECK(smc_eng_set_timeout(&w->e, 0));
    CHECK_EQ(w->e.timeout_us, SMC_REQ_TIMEOUT_US);
}

TEST(probe_constants)
{
    CHECK_EQ(SMC_PROBE_REQ_TIMEOUT_US, 3000000u);
    CHECK_EQ(SMC_PROBE_BUDGET_US, 60000000u);
}
