// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "uefi_fd_check.h"
#include "uefi_launch.h"

/* A staged FD as FinalizeFirmware.py leaves it: the first 16 bytes of the FD and the first 48 of the FV. */
struct staged {
    u8 fd[UEFI_FD_HEADER_BYTES];
    u8 fv[UEFI_FV_HEADER_BYTES];
};

static void put32(u8 *p, u32 v) { for (int i = 0; i < 4; i++) p[i] = (u8)(v >> (8 * i)); }

/* the SEC entry of the current build, FD+0x11800 (an older build had FD+0x11400) */
#define SEC_DISP 0x11800U

static void staged_default(struct staged *s)
{
    u32 disp = SEC_DISP;

    memset(s, 0, sizeof(*s));
    put32(s->fd, 0x10000001U);
    put32(s->fd + 4, 0x14000000U | (disp >> 2));
    memcpy(s->fd + 8, "OBUEFI01", 8);
    put32(s->fv + UEFI_FV_LENGTH_OFF, (u32)UEFI_FV_SIZE_DEFAULT);
    memcpy(s->fv + UEFI_FV_SIG_OFF, "_FVH", 4);
}

static u64 g_entry;

static const char *check(const struct staged *s)
{
    g_entry = 0;
    return uefi_fd_check(s->fd, s->fv, UEFI_FD_BASE_DEFAULT, UEFI_FD_SIZE_DEFAULT, UEFI_FV_BASE_DEFAULT,
                         UEFI_FV_SIZE_DEFAULT, &g_entry);
}

TEST(uefi_fd_accepts_the_staged_default) {
    struct staged s;
    staged_default(&s);
    CHECK(check(&s) == NULL);
    CHECK_EQ(g_entry, UEFI_FD_BASE_DEFAULT + SEC_DISP);
}

TEST(uefi_fd_rejects_zeroed_and_erased_memory) {
    struct staged s;
    memset(&s, 0, sizeof(s));
    CHECK_STR(check(&s), "no OBUEFI01 at FD+8");
    memset(&s, 0xff, sizeof(s));
    CHECK(check(&s) != NULL);
}

TEST(uefi_fd_needs_the_magic) {
    struct staged s;
    staged_default(&s);
    s.fd[15] = '2';
    CHECK_STR(check(&s), "no OBUEFI01 at FD+8");
}

TEST(uefi_fd_needs_the_fv_signature) {
    struct staged s;
    staged_default(&s);
    s.fv[UEFI_FV_SIG_OFF + 3] = 'X';
    CHECK_STR(check(&s), "no _FVH at the FV base");
}

/* the entry is whatever the FD names inside the SECFV page, so a rebuilt SEC needs no new default */
TEST(uefi_fd_entry_comes_from_the_fd) {
    struct staged s;
    staged_default(&s);
    put32(s.fd + 4, 0x14000000U | (0x11400U >> 2));
    CHECK(check(&s) == NULL);
    CHECK_EQ(g_entry, UEFI_FD_BASE_DEFAULT + 0x11400);
}

TEST(uefi_fd_entry_must_be_in_the_sec_fv) {
    struct staged s;
    staged_default(&s);
    put32(s.fd + 4, 0x14000000U | (0x20000U >> 2));
    CHECK_STR(check(&s), "FD+4 branches outside the SEC FV");
    put32(s.fd + 4, 0x14000000U | (0xfffcU >> 2));
    CHECK_STR(check(&s), "FD+4 branches outside the SEC FV");
    put32(s.fd + 4, 0xd503201fU);
    CHECK_STR(check(&s), "FD+4 is not a branch");
    CHECK_EQ(g_entry, 0);
}

static int g_reads;
static const struct staged *g_staged;

static void read_staged(u8 *fd, u8 *fv, void *ctx)
{
    g_reads++;
    memcpy(fd, g_staged->fd, UEFI_FD_HEADER_BYTES);
    memcpy(fv, g_staged->fv, UEFI_FV_HEADER_BYTES);
}

static const char *entry_for(u64 requested, bool ram_ok, u64 fd_size, u64 fv_base, u64 *entry)
{
    g_reads = 0;
    return uefi_launch_entry(requested, ram_ok, read_staged, NULL, UEFI_FD_BASE_DEFAULT, fd_size, fv_base,
                             UEFI_FV_SIZE_DEFAULT, entry);
}

/* entry 0 takes the staged FD's entry, a bad FD refuses, an explicit entry is used as given and reads nothing */
TEST(uefi_launch_entry_defaults_to_the_fd_and_keeps_an_explicit_one) {
    struct staged s;
    u64 entry = 0;
    staged_default(&s);
    g_staged = &s;
    CHECK(entry_for(0, true, UEFI_FD_SIZE_DEFAULT, UEFI_FV_BASE_DEFAULT, &entry) == NULL);
    CHECK_EQ(entry, UEFI_FD_BASE_DEFAULT + SEC_DISP);
    CHECK_EQ(g_reads, 1);
    entry = 0;
    put32(s.fd + 4, 0xd503201fU);
    CHECK_STR(entry_for(0, true, UEFI_FD_SIZE_DEFAULT, UEFI_FV_BASE_DEFAULT, &entry), "FD+4 is not a branch");
    CHECK_EQ(entry, 0);
    /* explicit: no reader at all, so nothing can be read, whatever the window */
    CHECK(uefi_launch_entry(0x1234, false, NULL, NULL, UEFI_FD_BASE_DEFAULT, 0, 0, 0, &entry) == NULL);
    CHECK_EQ(entry, 0x1234);
}

/* a base the launch would refuse is never read: the window shape, then the RAM policy, both before the reader */
TEST(uefi_launch_entry_refuses_before_it_reads) {
    struct staged s;
    u64 entry = 0;
    staged_default(&s);
    g_staged = &s;
    CHECK_STR(entry_for(0, false, UEFI_FD_SIZE_DEFAULT, UEFI_FV_BASE_DEFAULT, &entry),
              "the FD base is not in free RAM by the carveout map");
    CHECK_EQ(g_reads, 0);
    CHECK_STR(entry_for(0, true, UEFI_FD_SIZE_DEFAULT, UEFI_FD_BASE_DEFAULT - 0x1000, &entry),
              "the FD/FV window does not describe an FD");
    CHECK_STR(entry_for(0, false, 0x1000, UEFI_FV_BASE_DEFAULT, &entry), "the FD/FV window does not describe an FD");
    CHECK_EQ(g_reads, 0);
    CHECK_EQ(entry, 0);
}

TEST(uefi_fd_fv_length_must_fit) {
    struct staged s;
    staged_default(&s);
    put32(s.fv + UEFI_FV_LENGTH_OFF, 0);
    CHECK_STR(check(&s), "FV length does not fit the FV window");
    put32(s.fv + UEFI_FV_LENGTH_OFF, (u32)UEFI_FV_SIZE_DEFAULT + 1);
    CHECK_STR(check(&s), "FV length does not fit the FV window");
    put32(s.fv + UEFI_FV_LENGTH_OFF, (u32)UEFI_FV_SIZE_DEFAULT - 0x1000);
    CHECK(check(&s) == NULL);
}

TEST(uefi_fd_window_must_describe_an_fd) {
    struct staged s;
    u64 entry = 0;
    staged_default(&s);
    CHECK(uefi_fd_check(s.fd, s.fv, UEFI_FD_BASE_DEFAULT, 0x1000, UEFI_FV_BASE_DEFAULT, UEFI_FV_SIZE_DEFAULT,
                        &entry) != NULL);
    CHECK(uefi_fd_check(s.fd, s.fv, UEFI_FD_BASE_DEFAULT, UEFI_FD_SIZE_DEFAULT,
                        UEFI_FD_BASE_DEFAULT + UEFI_FD_SIZE_DEFAULT, UEFI_FV_SIZE_DEFAULT, &entry) != NULL);
    CHECK_EQ(entry, 0);
}

TEST(uefi_window_overlap_names_any_range_that_touches_the_window) {
    u64 w = UEFI_FD_BASE_LEGACY, n = UEFI_WINDOW_SIZE;
    CHECK(uefi_window_overlap(w, n, w + 0x1000, 0x1000) != NULL);
    CHECK(uefi_window_overlap(w, n, w - 0x1000, 0x2000) != NULL);
    CHECK(uefi_window_overlap(w, n, w + n - 0x1000, 0x2000) != NULL);
    CHECK(uefi_window_overlap(w, n, w - 0x1000, 0x1000) == NULL);
    CHECK(uefi_window_overlap(w, n, w + n, 0x1000) == NULL);
}

#include "j716s_carveouts.h"
#define M5_N (sizeof(m5_carveouts) / sizeof(m5_carveouts[0]))
#define M5_FREE_END 0x10b68a00000ULL /* region-id-218, the coprocessor cluster at the top of the pool */

TEST(uefi_window_size_over_the_captured_map_is_the_41_gib_range) {
    CHECK_EQ(M5_N, 204);
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_DEFAULT, m5_carveouts, M5_N, M5_RAM_TOP), M5_FREE_END - UEFI_FD_BASE_DEFAULT);
    /* the live top after el2_diag's top-of-memory allocation (edid3 console log) is still above region 218 */
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_DEFAULT, m5_carveouts, M5_N, 0x10bc89f8000ULL), M5_FREE_END - UEFI_FD_BASE_DEFAULT);
    /* the gap below region 23, between 186 and the 3 GiB carveouts */
    CHECK_EQ(uefi_window_size(0x10073000000ULL, m5_carveouts, M5_N, M5_RAM_TOP), 0x100b4000000ULL - 0x10073000000ULL);
}

TEST(uefi_window_size_is_zero_in_a_carveout_and_does_not_mistake_the_pool_for_one) {
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_LEGACY, m5_carveouts, M5_N, M5_RAM_TOP), 0); /* region 45 */
    CHECK_EQ(uefi_window_size(0x100c0000000ULL, m5_carveouts, M5_N, M5_RAM_TOP), 0);    /* regions 77..79 */
    CHECK_EQ(uefi_window_size(0x10b70000000ULL, m5_carveouts, M5_N, M5_RAM_TOP), 0);    /* region 218 */
    CHECK_EQ(uefi_window_size(0x10bd0000000ULL, m5_carveouts, M5_N, M5_RAM_TOP), 0);    /* past the top */
    CHECK_EQ(uefi_window_size(0x2a3040000ULL, m5_carveouts, M5_N, M5_RAM_TOP), 0);      /* SoC MMIO carveout */
    /* without any record nothing is a carveout */
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_DEFAULT, m5_carveouts, 0, M5_RAM_TOP), M5_RAM_TOP - UEFI_FD_BASE_DEFAULT);
}

TEST(uefi_window_size_does_not_depend_on_the_order) {
    struct uefi_range rev[M5_N], mix[M5_N];
    u64 want = M5_FREE_END - UEFI_FD_BASE_DEFAULT;

    for (u32 i = 0; i < M5_N; i++) {
        rev[i] = m5_carveouts[M5_N - 1 - i];
        mix[(i * 71) % M5_N] = m5_carveouts[i]; /* 71 is coprime with 204 */
    }
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_DEFAULT, rev, M5_N, M5_RAM_TOP), want);
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_DEFAULT, mix, M5_N, M5_RAM_TOP), want);
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_LEGACY, mix, M5_N, M5_RAM_TOP), 0);
}

TEST(uefi_window_size_a_nested_carveout_above_the_base_still_bounds_the_window) {
    /* a record inside region 218, and a carveout with a child of its own below it */
    struct uefi_range r[M5_N + 3];
    memcpy(r, m5_carveouts, sizeof(m5_carveouts));
    r[M5_N] = (struct uefi_range){0x10b70000000ULL, 0x1000000ULL};
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_DEFAULT, r, M5_N + 1, M5_RAM_TOP), M5_FREE_END - UEFI_FD_BASE_DEFAULT);
    r[M5_N] = (struct uefi_range){0x10400000000ULL, 0x10000000ULL};     /* a carveout above the base ... */
    r[M5_N + 1] = (struct uefi_range){0x10400200000ULL, 0x1000ULL};    /* ... that contains another record */
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_DEFAULT, r, M5_N + 2, M5_RAM_TOP), 0x10400000000ULL - UEFI_FD_BASE_DEFAULT);
    /* only the child is listed: it bounds the same way */
    r[M5_N] = r[M5_N + 1];
    CHECK_EQ(uefi_window_size(UEFI_FD_BASE_DEFAULT, r, M5_N + 1, M5_RAM_TOP), 0x10400200000ULL - UEFI_FD_BASE_DEFAULT);
}

TEST(uefi_window_size_edges_are_exact) {
    struct uefi_range one[] = {{0x10300000000ULL, 0x10000ULL}};
    /* a region starting exactly at the base contains it; one ending exactly at the base does not */
    CHECK_EQ(uefi_window_size(0x10300000000ULL, one, 1, M5_RAM_TOP), 0);
    CHECK_EQ(uefi_window_size(0x10300010000ULL, one, 1, M5_RAM_TOP), M5_RAM_TOP - 0x10300010000ULL);
    CHECK_EQ(uefi_window_size(0x1030000f000ULL, one, 1, M5_RAM_TOP), 0);
    /* the window ends on a 2 MiB block */
    one[0] = (struct uefi_range){0x10300123000ULL, 0x1000};
    CHECK_EQ(uefi_window_size(0x10200000000ULL, one, 1, M5_RAM_TOP), 0x10300000000ULL - 0x10200000000ULL);
    CHECK_EQ(uefi_window_size(0x10200000000ULL, NULL, 0, 0x10200003000ULL), 0);
    /* identical records are carveouts, not containers of each other; an empty one is ignored */
    struct uefi_range d[] = {{0x10300000000ULL, 0x1000}, {0x10300000000ULL, 0x1000}, {0x10280000000ULL, 0}};
    CHECK_EQ(uefi_window_size(0x10300000800ULL, d, 3, M5_RAM_TOP), 0);
    CHECK_EQ(uefi_window_size(0x10200000000ULL, d, 3, M5_RAM_TOP), 0x10300000000ULL - 0x10200000000ULL);
}

TEST(uefi_window_size_refuses_a_map_with_a_wrapping_record) {
    struct uefi_range r[] = {{0x10100000000ULL, ~0ULL}, {0x10300000000ULL, 0x1000}};
    CHECK_EQ(uefi_window_size(0x10110000000ULL, r, 2, M5_RAM_TOP), 0);
    struct uefi_range w[] = {{0xfffffffffffff000ULL, 0x2000}};
    CHECK_EQ(uefi_window_size(0x10200000000ULL, w, 1, M5_RAM_TOP), 0);
}

TEST(uefi_window_policy_keeps_the_legacy_window_only_at_the_old_base) {
    u64 big = M5_FREE_END - UEFI_FD_BASE_DEFAULT;
    CHECK_EQ(uefi_window_policy(UEFI_FD_BASE_DEFAULT, big), big);
    CHECK_EQ(uefi_window_policy(UEFI_FD_BASE_LEGACY, 0), UEFI_WINDOW_SIZE);
    CHECK_EQ(uefi_window_policy(UEFI_FD_BASE_LEGACY, 0x20000000ULL), 0x20000000ULL);
    /* a base in a carveout, an unusable or missing map, a window too small to hold the FD: refused */
    CHECK_EQ(uefi_window_policy(UEFI_FD_BASE_DEFAULT, 0), 0);
    CHECK_EQ(uefi_window_policy(0x100c0000000ULL, 0), 0);
    CHECK_EQ(uefi_window_policy(0x10300000000ULL, UEFI_WINDOW_MIN - 0x200000ULL), 0);
    CHECK_EQ(uefi_window_policy(UEFI_FD_BASE_LEGACY, UEFI_WINDOW_MIN - 0x200000ULL), 0);
    CHECK_EQ(uefi_window_policy(0x10300000000ULL, UEFI_WINDOW_MIN), UEFI_WINDOW_MIN);
    /* the two bases are what they were said to be */
    CHECK_EQ(UEFI_FD_BASE_DEFAULT, 0x10110000000ULL);
    CHECK_EQ(UEFI_FD_BASE_LEGACY, 0x10020000000ULL);
}
