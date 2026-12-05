// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_hwprobe.c: `hwprobe agxlog` (H2-INIT6 P-LOG), the read-only bounded reader of the KMD's guest-RAM log
 * mirror (win/gpu/agxkmd/core/agx_logbuf.h). The fixture is a memory-backed rd over a fake log page and a fake
 * gfx-handoff page, plus a minimal /arm-io/sgx ADT blob in the raw layout adt_shim.c walks. Every test counts
 * the reads so a stop's "no later reads" is proven, not just the text. */
#include "dbg_test.h"
#include "dbg/dbg_hwprobe.h"
#include "adt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern u32 adt_shim_size; /* adt_shim.c's blob size */
void *adt;                /* adt_shim's blob */

#define HOFF_PA 0x10bfff20000ULL /* the PROVEN gfx-handoff-base (S1-B inventory) */
#define LOG_PA  0x80000000ULL    /* a Windows-owned-RAM PA below the UAT 2^42 top */

#define AGXLOG_MAGIC 0x4147584c4f470001ULL

static u8 hoff_pg[0x4000], log_pg[0x4000];
static u8 adt_buf[1024];
static char out_buf[AGXLOG_MIN_CAP]; /* every answer fits the worst case */

static u64 reads;                /* rd calls */
static u64 gate_calls;           /* readable calls */
static u64 deny_base, deny_size; /* the readability span a test denies (empty when size 0) */
static u64 fault_lo, fault_hi;   /* the faulting span, empty when lo >= hi */
static int fault_is_serror;      /* the injected access answers 2 (SError) instead of 1 (fault) */
static u64 esr = 0x25;           /* the syndrome a fault reports */

static void setup_mem(void)
{
    memset(hoff_pg, 0, sizeof hoff_pg);
    memset(log_pg, 0, sizeof log_pg);
    reads = 0;
    gate_calls = 0;
    deny_base = deny_size = 0;
    fault_lo = 1;
    fault_hi = 0;
    fault_is_serror = 0;
}

/* the memory-backed reader: width-byte loads out of the two pages, a fault on the injected span */
static int rd_mem(void *ctx, u64 addr, u32 width, u64 *val, u64 *esrp)
{
    const u8 *p;

    reads++;
    if (addr >= fault_lo && addr < fault_hi) {
        *esrp = esr;
        return fault_is_serror ? 2 : 1;
    }
    if (addr >= HOFF_PA && addr + width <= HOFF_PA + sizeof hoff_pg)
        p = hoff_pg + (addr - HOFF_PA);
    else if (addr >= LOG_PA && addr + width <= LOG_PA + sizeof log_pg)
        p = log_pg + (addr - LOG_PA);
    else {
        *esrp = esr;
        return 1;
    }
    *val = 0;
    memcpy(val, p, width);
    return 0;
}

static int gated_readable(void *ctx, u64 base, u64 size)
{
    gate_calls++;
    (void)ctx;
    if (deny_size == 0)
        return 1;
    return !(base < deny_base + deny_size && base + size > deny_base);
}

static int all_readable(void *ctx, u64 base, u64 size)
{
    gate_calls++;
    (void)ctx;
    (void)base;
    (void)size;
    return 1;
}

static u32 al_prop(u32 off, const char *name, u64 val)
{
    u32 len = 8;

    memset(adt_buf + off, 0, 36 + 8);
    strncpy((char *)adt_buf + off, name, 32);
    memcpy(adt_buf + off + 32, &len, 4);
    memcpy(adt_buf + off + 36, &val, 8);
    return off + 36 + 8;
}

/* the /arm-io/sgx node with only the gfx-handoff pair (what agxlog resolves) */
static void build_adt(bool with_sgx, bool with_pair)
{
    u32 off = 0;

    memset(adt_buf, 0, sizeof adt_buf);
    *(u32 *)(adt_buf + 4) = 1; /* root: one child */
    off = 8;
    *(u32 *)(adt_buf + off) = 1;                 /* arm-io: the name property */
    *(u32 *)(adt_buf + off + 4) = with_sgx ? 1 : 0;
    off += 8;
    off = al_prop(off, "name", 0);
    memcpy(adt_buf + off - 8, "arm-io", 7);
    if (with_sgx) {
        *(u32 *)(adt_buf + off) = 1 + (with_pair ? 2 : 0);
        off += 8;
        off = al_prop(off, "name", 0);
        memcpy(adt_buf + off - 8, "sgx", 4);
        if (with_pair) {
            off = al_prop(off, "gfx-handoff-base", HOFF_PA);
            al_prop(off, "gfx-handoff-size", 0x4000ULL);
        }
    }
    adt = adt_buf;
    adt_shim_size = sizeof adt_buf;
}

static void put64(u64 pa, u64 v)
{
    u8 *p = pa >= HOFF_PA ? hoff_pg + (pa - HOFF_PA) : log_pg + (pa - LOG_PA);

    memcpy(p, &v, 8);
}

/* encode one record exactly as the KMD does: u32 seq, u16 len, u16 reserved, 184-byte NUL-terminated text */
static void encode_rec(u32 i, u32 seq, const char *text, size_t stored_len)
{
    u8 *r = log_pg + 24 + (size_t)i * 192;
    uint16_t len16 = (uint16_t)stored_len;

    memset(r, 0, 192);
    memcpy(r, &seq, 4);
    memcpy(r + 4, &len16, 2);
    memcpy(r + 8, text, stored_len);
}

/* a log with a header (magic/next_seq/count) and the handoff PA in place; setup_mem() ran before */
static void log_hdr(u64 next_seq, u32 count)
{
    u32 rsv = 0;
    u8 *p = log_pg + 0x10;

    put64(LOG_PA + 0x00, AGXLOG_MAGIC);
    put64(LOG_PA + 0x08, next_seq);
    memcpy(p, &count, 4);
    memcpy(p + 4, &rsv, 4);
    put64(HOFF_PA + 0x10, LOG_PA);
}

static size_t run_io(const struct agxlog_io *io, char *buf, size_t cap)
{
    return dbg_hwprobe_format_agxlog(adt, io, buf, cap);
}

static size_t run(char *buf, size_t cap)
{
    static const struct agxlog_io io = {NULL, all_readable, rd_mem};

    return run_io(&io, buf, cap);
}

TEST(min_cap_covers_a_full_log)
{
    /* the worst answer is the four header lines + 80 records of a 183-byte text + the done line:
     * 65 + 62 + 59 + 46 + 80 * 220 + 34 + 1 = 17867, rounded up to a 256-byte line */
    CHECK_EQ(AGXLOG_MIN_CAP, 17920u);
}

TEST(no_reader_no_gate_and_small_cap_read_nothing)
{
    static char *buf = out_buf;
    static const struct agxlog_io no_rd = {NULL, all_readable, NULL};
    static const struct agxlog_io no_gate = {NULL, NULL, rd_mem};
    char want[96];
    size_t n;

    build_adt(true, true);
    setup_mem();
    log_hdr(0, 0);
    n = run_io(&no_rd, buf, 512);
    CHECK_STR(buf, "hwprobe agxlog: no reader, nothing read\n");
    CHECK_EQ(n, strlen(buf));
    n = run_io(&no_gate, buf, 512);
    CHECK_STR(buf, "hwprobe agxlog: no EL2-readability gate, nothing read\n");
    CHECK_EQ(n, strlen(buf));
    n = run(buf, AGXLOG_MIN_CAP - 1);
    snprintf(want, sizeof want, "hwprobe agxlog: reply room %u < %u, nothing read\n", AGXLOG_MIN_CAP - 1, AGXLOG_MIN_CAP);
    CHECK_STR(buf, want);
    CHECK_EQ(n, strlen(buf));
    CHECK_EQ(reads, 0);
    CHECK_EQ(gate_calls, 0);
}

TEST(adt_and_region_resolutions_are_factual_stops_with_no_reads)
{
    static char *buf = out_buf;

    setup_mem();
    log_hdr(0, 0);
    build_adt(false, false);
    run(buf, sizeof out_buf);
    CHECK_STR(buf, "hwprobe agxlog: /arm-io/sgx not in the ADT, nothing read\n");
    build_adt(true, false);
    run(buf, sizeof out_buf);
    CHECK_STR(buf, "hwprobe agxlog: gfx-handoff base/size not in the ADT, nothing read\n");
    CHECK_EQ(reads, 0);
    adt = NULL;
    run(buf, sizeof out_buf);
    CHECK_STR(buf, "hwprobe agxlog: /arm-io/sgx not in the ADT, nothing read\n");
    CHECK_EQ(reads, 0);
}

TEST(a_small_region_and_a_denied_gate_stop_before_the_log_pa_read)
{
    static char *buf = out_buf;
    static const struct agxlog_io io = {NULL, gated_readable, rd_mem};

    setup_mem();
    log_hdr(0, 0);
    build_adt(true, true);
    {
        /* shrink the gfx-handoff-size property to one page */
        u8 *p = adt_buf;

        for (size_t i = 0; i + 52 < sizeof adt_buf; i++)
            if (!strncmp((char *)p + i, "gfx-handoff-size", 16)) {
                u32 v = 0x8; /* under +0x18: the +0x10 qword does not fit */

                memcpy(p + i + 36, &v, 4);
                break;
            }
    }
    run_io(&io, buf, sizeof out_buf);
    CHECK_STR(buf, "hwprobe agxlog: gfx-handoff size 0x8 cannot hold +0x10, nothing read\n");
    CHECK_EQ(reads, 0);
    /* rebuild the pair and deny the handoff page instead */
    build_adt(true, true);
    deny_base = HOFF_PA;
    deny_size = 0x1000;
    run_io(&io, buf, sizeof out_buf);
    CHECK_STR(buf, "hwprobe agxlog: gfx-handoff not EL2-readable at EL2, nothing read\n");
    CHECK_EQ(reads, 0);
    CHECK(gate_calls >= 1);
}

TEST(zero_log_pa_is_a_factual_stop_after_one_read)
{
    static char *buf = out_buf;

    setup_mem();
    log_hdr(0, 0);
    put64(HOFF_PA + 0x10, 0); /* the KMD never published: nothing at +0x10 */
    build_adt(true, true);
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000000000000\n"
              "hwprobe agxlog: handoff+0x10 = 0, trying the reserved-range crumb page 0x10b56c04000\n"
              "hwprobe agxlog log 0x10b56c04000 fault esr=0x25\n"
              "hwprobe agxlog: stop at log 0x10b56c04000, no later reads\n"); /* 30847176: the crumb-page fallback; the fixture has nothing there */
    CHECK(reads >= 1 && reads <= 3); /* +0x10, the tail slot +0x3ff8 when the fixture's region holds it, the faulting crumb-page magic */
}

TEST(misaligned_log_pa_stops_before_the_log_page)
{
    static char *buf = out_buf;

    setup_mem();
    log_hdr(0, 0);
    put64(HOFF_PA + 0x10, LOG_PA + 0xabc);
    build_adt(true, true);
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000abc\n"
              "hwprobe agxlog: stop, log PA 0x80000abc not 4 KiB aligned, nothing read\n");
    CHECK_EQ(reads, 1);
}

TEST(a_denied_log_page_stops_after_the_gate)
{
    static char *buf = out_buf;
    static const struct agxlog_io io = {NULL, gated_readable, rd_mem};

    setup_mem();
    log_hdr(0, 0);
    build_adt(true, true);
    deny_base = LOG_PA;
    deny_size = 0x4000;
    run_io(&io, buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog: log page 0x80000000 not EL2-readable at EL2, nothing read\n");
    CHECK_EQ(reads, 1);
}

TEST(two_records_answer_with_the_exact_lines_and_read_count)
{
    static char *buf = out_buf;

    setup_mem();
    log_hdr(2, 2);
    encode_rec(0, 0, "hello", 5);
    encode_rec(1, 1, "world!", 6);
    build_adt(true, true);
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470001\n"
              "hwprobe agxlog log 0x80000000 next_seq 2\n"
              "hwprobe agxlog log 0x80000000 count 2\n"
              "hwprobe agxlog rec0 seq=0 hello\n"
              "hwprobe agxlog rec1 seq=1 world!\n"
              "hwprobe agxlog: done, 2 records\n");
    /* +0x10, magic, next_seq, count + 2 record headers + 2 one-qword texts */
    CHECK_EQ(reads, 1 + 3 + 2 + 2);
}

TEST(an_empty_log_answers_the_header_and_done_only)
{
    static char *buf = out_buf;

    setup_mem();
    log_hdr(0, 0);
    build_adt(true, true);
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470001\n"
              "hwprobe agxlog log 0x80000000 next_seq 0\n"
              "hwprobe agxlog log 0x80000000 count 0\n"
              "hwprobe agxlog: done, 0 records\n");
    CHECK_EQ(reads, 4);
}

TEST(bad_magic_and_bad_count_stop_with_no_later_reads)
{
    static char *buf = out_buf;

    setup_mem();
    log_hdr(0, 0);
    put64(LOG_PA + 0x00, 0x4147584c4f470002ULL);
    encode_rec(0, 0, "hidden", 6);
    build_adt(true, true);
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470002\n"
              "hwprobe agxlog: stop, bad magic 0x4147584c4f470002, no later reads\n");
    CHECK_EQ(reads, 2);

    setup_mem();
    log_hdr(0, 81);
    build_adt(true, true);
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470001\n"
              "hwprobe agxlog log 0x80000000 next_seq 0\n"
              "hwprobe agxlog log 0x80000000 count 81\n"
              "hwprobe agxlog: stop, bad count 81, no later reads\n");
    CHECK_EQ(reads, 4);
}

TEST(a_bad_record_len_and_a_missing_nul_stop_at_that_record)
{
    static char *buf = out_buf;

    setup_mem();
    log_hdr(1, 1);
    encode_rec(0, 0, "toolong", 7);
    {
        uint16_t bad = 184;
        u8 *r = log_pg + 24;

        memcpy(r + 4, &bad, 2); /* len 184 leaves no room for the NUL */
    }
    build_adt(true, true);
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470001\n"
              "hwprobe agxlog log 0x80000000 next_seq 1\n"
              "hwprobe agxlog log 0x80000000 count 1\n"
              "hwprobe agxlog: stop, rec0 len 184 over 183, no later reads\n");
    CHECK_EQ(reads, 5);

    setup_mem();
    log_hdr(1, 1);
    encode_rec(0, 0, "abc", 3);
    log_pg[24 + 8 + 3] = 'x'; /* no NUL at text[len] */
    build_adt(true, true);
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470001\n"
              "hwprobe agxlog log 0x80000000 next_seq 1\n"
              "hwprobe agxlog log 0x80000000 count 1\n"
              "hwprobe agxlog: stop, rec0 not NUL-terminated, no later reads\n");
    CHECK_EQ(reads, 1 + 3 + 1 + 1);
}

TEST(faults_and_serror_stop_the_walk_with_no_later_reads)
{
    static char *buf = out_buf;

    /* a fault at handoff+0x10 */
    setup_mem();
    log_hdr(0, 0);
    build_adt(true, true);
    fault_lo = HOFF_PA + 0x10;
    fault_hi = fault_lo + 8;
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 fault esr=0x25\n"
              "hwprobe agxlog: stop at handoff+0x10 0x10bfff20010, no later reads\n");
    CHECK_EQ(reads, 1);

    /* an serror at the magic read */
    setup_mem();
    log_hdr(0, 0);
    build_adt(true, true);
    fault_lo = LOG_PA;
    fault_hi = LOG_PA + 8;
    fault_is_serror = 1;
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog log 0x80000000 serror\n"
              "hwprobe agxlog: stop at log 0x80000000, no later reads\n");
    CHECK_EQ(reads, 2);
}

TEST(a_fault_mid_log_keeps_the_records_already_read)
{
    static char *buf = out_buf;

    setup_mem();
    log_hdr(2, 2);
    encode_rec(0, 0, "first", 5);
    encode_rec(1, 1, "second", 6);
    build_adt(true, true);
    fault_lo = LOG_PA + 24 + 192; /* rec1's header qword */
    fault_hi = fault_lo + 8;
    run(buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
              "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470001\n"
              "hwprobe agxlog log 0x80000000 next_seq 2\n"
              "hwprobe agxlog log 0x80000000 count 2\n"
              "hwprobe agxlog rec0 seq=0 first\n"
              "hwprobe agxlog rec1 hdr 0x800000d8 fault esr=0x25\n"
              "hwprobe agxlog: stop at rec1 0x800000d8, no later reads\n");
    CHECK_EQ(reads, 1 + 3 + 1 + 1 + 1);
}

TEST(control_bytes_are_sanitized_and_long_text_is_read_in_qwords)
{
    static char *buf = out_buf;
    char text[183];
    char want[1200];
    size_t n, off = 0;

    setup_mem();
    log_hdr(1, 1);
    memset(text, 'a', sizeof text);
    text[3] = '\t';
    text[4] = 0x01;
    text[5] = 0x7f;
    encode_rec(0, 0, text, 183);
    build_adt(true, true);
    n = run(buf, sizeof out_buf);
    /* the text is 183 'a' bytes with bytes 3,4,5 replaced by '?'; read as 23 qwords */
    off = (size_t)snprintf(want, sizeof want,
                           "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000080000000\n"
                           "hwprobe agxlog log 0x80000000 magic 0x4147584c4f470001\n"
                           "hwprobe agxlog log 0x80000000 next_seq 1\n"
                           "hwprobe agxlog log 0x80000000 count 1\n"
                           "hwprobe agxlog rec0 seq=0 ");
    memset(want + off, 'a', 183);
    want[off + 3] = want[off + 4] = want[off + 5] = '?';
    want[off + 183] = '\n';
    strcpy(want + off + 184, "hwprobe agxlog: done, 1 records\n");
    CHECK_EQ(n, strlen(want));
    CHECK_STR(buf, want);
    CHECK_EQ(reads, 1 + 3 + 1 + 23);
}

TEST(a_full_log_of_80_records_fits_the_min_cap)
{
    char *buf = out_buf;
    char text[183];
    size_t n;

    setup_mem();
    log_hdr(80, 80);
    memset(text, 'z', sizeof text);
    for (u32 i = 0; i < 80; i++)
        encode_rec(i, i, text, 183);
    build_adt(true, true);
    n = run(buf, AGXLOG_MIN_CAP);
    CHECK(n > 0);
    CHECK_EQ(buf[n - 1], '\n');
    CHECK(strstr(buf, "hwprobe agxlog rec0 seq=0 ") != NULL);
    CHECK(strstr(buf, "hwprobe agxlog rec79 seq=79 ") != NULL);
    CHECK(strstr(buf, "hwprobe agxlog log 0x80000000 count 80\n") != NULL);
    CHECK(strstr(buf, "hwprobe agxlog: done, 80 records\n") != NULL);
}

TEST(the_output_is_always_nul_terminated_and_newline_bounded)
{
    char small[37]; /* far under every line: the walk must stop factually, not overrun */
    char buf[512];

    setup_mem();
    log_hdr(0, 0);
    build_adt(true, true);
    run(small, sizeof small);
    CHECK_EQ(small[sizeof small - 1], 0);
    CHECK_EQ(small[sizeof small - 2], '\n');
    run(buf, 1);
    CHECK_EQ(buf[0], 0);
    run(buf, 2);
    CHECK_EQ(buf[0], '\n');
    CHECK_EQ(buf[1], 0);
}

/* a ladder that starts the firmware publishes at the tail slot (+0x3ff8): the reader falls back to it when +0x10 is 0 */
TEST(a_log_pa_at_the_tail_slot_is_found_when_0x10_is_zero)
{
    static char *buf = out_buf;
    static const struct agxlog_io io = {NULL, gated_readable, rd_mem};

    setup_mem();
    log_hdr(0, 0);
    build_adt(true, true);
    put64(HOFF_PA + 0x10, 0);
    put64(HOFF_PA + 0x3ff8, LOG_PA);
    deny_base = LOG_PA; /* stop right after the lookup: the two lines below are the whole answer */
    deny_size = 0x4000;
    run_io(&io, buf, sizeof out_buf);
    CHECK_STR(buf,
              "hwprobe agxlog handoff+0x10 0x10bfff20010 = 0x0000000000000000\n"
              "hwprobe agxlog handoff+0x3ff8 0x10bfff23ff8 = 0x0000000080000000\n"
              "hwprobe agxlog: log page 0x80000000 not EL2-readable at EL2, nothing read\n");
}
