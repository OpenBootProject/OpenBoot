// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "dbg_test.h"
#include "dbg/dbg_util.h"

TEST(fmt_basic) {
    char b[32];
    CHECK_EQ(dbg_snprintf(b, 32, "%s=%lx", "a", 0x1fUL), 4);
    CHECK_STR(b, "a=1f");
}

TEST(fmt_pad) {
    char b[32];
    dbg_snprintf(b, 32, "%08x|%4d", 0xbeef, 7);
    CHECK_STR(b, "0000beef|   7");
}

TEST(fmt_trunc) {
    char b[4];
    CHECK_EQ(dbg_snprintf(b, 4, "abcdef"), 6);
    CHECK_STR(b, "abc");
}

TEST(fmt_llx_p) {
    char b[40];
    dbg_snprintf(b, 40, "%llx %p", 0x4f424c4c31445547ULL, (void *)0x10);
    CHECK_STR(b, "4f424c4c31445547 0x10");
}

TEST(trace_ring_wraps_cursor_reads_tail) { /* 7000 lines of 11 bytes = 77000 B > 64 KiB */
    for (int i = 0; i < 7000; i++)
        dbg_trace("line %05d", i);
    static char buf[70000];
    u64 cur = 0;
    u32 n = dbg_ring_read(dbg_trace_ring(), &cur, buf, sizeof buf);
    CHECK(n <= 65536 && n >= 65536 - 10); /* the last <= 64 KiB, cut at a line start */
    CHECK_MEM(buf, "line ", 5);
    CHECK_MEM(buf + n - 11, "line 06999\n", 11);
    CHECK_EQ(cur, dbg_trace_ring()->write_off);
}

TEST(ring_read_write_off_backwards_restarts_at_0) { /* the ring was reset under the reader */
    char data[64] = "ab\ncd\n";
    struct dbg_ring r = {.write_off = 6, .size = sizeof data, .data = data};
    char buf[64];
    u64 cur = 100;
    CHECK_EQ(dbg_ring_read(&r, &cur, buf, sizeof buf), 6);
    CHECK_MEM(buf, "ab\ncd\n", 6);
    CHECK_EQ(cur, 6);
}

TEST(util_memmove_overlap_both_directions) {
    char b[16] = "0123456789";
    dbg_memmove(b + 2, b, 8);
    CHECK_STR(b, "0101234567");
    char c[16] = "0123456789";
    dbg_memmove(c, c + 2, 8);
    CHECK_STR(c, "2345678989");
}

TEST(util_str_helpers) {
    CHECK_EQ(dbg_strlen("abc"), 3);
    CHECK(dbg_strcmp("a", "b") < 0);
    CHECK(dbg_strcmp("b", "a") > 0);
    CHECK_EQ(dbg_strcmp("x", "x"), 0);
    CHECK_EQ(dbg_strncmp("abcd", "abxx", 2), 0);
    CHECK(dbg_strncmp("abcd", "abxx", 3) < 0);
}

TEST(util_hex_helpers) {
    CHECK_EQ(dbg_hex_val('a'), 10);
    CHECK_EQ(dbg_hex_val('F'), 15);
    CHECK_EQ(dbg_hex_val('g'), -1);
    char o[2];
    dbg_hex_byte(o, 0xa5);
    CHECK_EQ(o[0], 'a');
    CHECK_EQ(o[1], '5');
}

TEST(crc32_check_value_and_chaining) {
    CHECK(dbg_crc32(0, "123456789", 9) == 0xcbf43926);
    CHECK(dbg_crc32(dbg_crc32(0, "1234", 4), "56789", 5) == 0xcbf43926);
}
