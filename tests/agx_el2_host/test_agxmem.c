// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of `hwprobe agxmem` (openboot/src/dbg/dbg_hwprobe.c, T-MEM, hw-queue.md:2305; hardware gate
 * HWQ-A25 with the Q-A3 addendum): the read-only walk of the four iBoot-owned GPU DRAM pages the live ADT
 * /arm-io/sgx publishes. Pure: the ADT is a blob built here (raw layout, read through tests/dbg_host/adt_shim.c),
 * memory is a fake window behind io.rd and io.readable. The ADT values are deliberately NOT the PROVEN M5
 * constants, so a test that every load address lies in the window proves the PAs come from the ADT pair and
 * never from a constant. No-write is structural (struct agxmem_io has no write callback). Every fake read
 * checks width == 8: a wider or narrower access fails the test, not silently. */
#include "agx_test.h"
#include "dbg/dbg_hwprobe.h"
#include "adt.h"
#include <stdio.h>
#include <string.h>

void *adt; /* adt_shim's blob */
extern u32 adt_shim_size;

/* the fake window: all four regions live inside it, at ADT-published bases */
#define W    0x10020000000ULL
#define WLEN 0x40000ULL
#define GPU  (W + 0x00000ULL)
#define SHL2 (W + 0x10000ULL)
#define FWRT (W + 0x20000ULL)
#define HOFF (W + 0x30000ULL)

static u8 backing[WLEN];

/* ---- the ADT blob: root -> arm-io -> sgx, the four {base,size} pairs as raw 8-byte integers ---- */

static u8 adt_blob[1024];

static u8 *adt_space(u32 off)
{
    return adt_blob + off;
}

static u32 prop_put(u32 off, const char *name, const void *val, u32 len)
{
    u32 plen = (len + 3) / 4 * 4;

    memset(adt_space(off), 0, 36 + plen);
    strncpy((char *)adt_space(off), name, 32);
    memcpy(adt_space(off) + 32, &len, 4);
    if (val)
        memcpy(adt_space(off) + 36, val, len);
    return off + 36 + plen;
}

/* pairs[i][0] NULL means the base property is absent (len 0), pairs[i][1] NULL means size is absent */
static const void *build_adt(const u64 *const pairs[4][2])
{
    static const char *const stems[4] = { "gpu-region", "gfx-shared-l2-region", "gfx-shared-region", "gfx-handoff" };
    char name[64];
    u32 off = 0;

    memset(adt_blob, 0, sizeof adt_blob);
    /* root: no properties, one child */
    *(u32 *)adt_space(off + 4) = 1;
    off += 8;
    /* arm-io: the name property, one child */
    *(u32 *)adt_space(off) = 1; /* nprops */
    *(u32 *)adt_space(off + 4) = 1;
    off += 8;
    off = prop_put(off, "name", "arm-io", 7);
    /* sgx: name + the 8 properties, no children */
    *(u32 *)adt_space(off) = 1 + 8;
    off += 8;
    off = prop_put(off, "name", "sgx", 4);
    for (u32 i = 0; i < 4; i++)
        for (u32 half = 0; half < 2; half++) {
            snprintf(name, sizeof name, "%s-%s", stems[i], half ? "size" : "base");
            off = prop_put(off, name, pairs[i][half], pairs[i][half] ? 8 : 0);
        }
    adt = adt_blob;
    adt_shim_size = sizeof adt_blob;
    return adt_blob;
}

/* the full fixture: every pair present, the values of the windows above */
static const void *full_adt(void)
{
    static const u64 gpu_b = GPU, gpu_s = 0x4000, shl2_b = SHL2, shl2_s = 0x4000;
    static const u64 fwrt_b = FWRT, fwrt_s = 0x80000, hoff_b = HOFF, hoff_s = 0x4000;
    static const u64 *const pairs[4][2] = {
        { &gpu_b, &gpu_s }, { &shl2_b, &shl2_s }, { &fwrt_b, &fwrt_s }, { &hoff_b, &hoff_s },
    };

    return build_adt(pairs);
}

/* ---- the fakes: io.rd serves backing[] and records every access; io.readable records and can refuse ---- */

static u64 rd_log[4096];
static u32 n_rd;
static u64 fault_at;  /* io.rd returns 1 at this address (a guarded fault) */
static u64 serror_at; /* io.rd returns 2 at this address (a sticky SError) */

static int fake_rd(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    UNUSED(ctx);
    CHECK(addr >= W && addr - W < WLEN);
    CHECK_EQ(width, 8);
    if (n_rd < sizeof rd_log / sizeof rd_log[0])
        rd_log[n_rd] = addr;
    n_rd++;
    if (addr == fault_at) {
        *esr = 0x96000005;
        return 1;
    }
    if (addr == serror_at)
        return 2;
    memcpy(val, backing + (addr - W), 8);
    return 0;
}

static u64 rl_log[8][2];
static u32 n_rl;
static u64 unreadable_at = ~0ULL;

static int fake_readable(void *ctx, u64 base, u64 size)
{
    UNUSED(ctx);
    CHECK(n_rl < 8);
    rl_log[n_rl][0] = base;
    rl_log[n_rl][1] = size;
    n_rl++;
    return unreadable_at - base < size ? 0 : 1;
}

static struct agxmem_io io = {NULL, fake_readable, fake_rd};

static char reply[16384];

static size_t run(const void *a, size_t cap)
{
    memset(backing, 0, sizeof backing);
    n_rd = 0;
    n_rl = 0;
    fault_at = ~0ULL;
    serror_at = ~0ULL;
    unreadable_at = ~0ULL;
    memset(reply, 0, sizeof reply);
    return dbg_hwprobe_format_agxmem(a, &io, reply, cap);
}

/* no write path exists: the io contract is exactly {ctx, readable, rd}, none of them a write */
_Static_assert(sizeof(struct { void *ctx; int (*readable)(void *, u64, u64); dbg_hwprobe_rd rd; }) == sizeof(struct agxmem_io),
               "agxmem_io must stay {ctx, readable, rd}: no write callback, ever");
_Static_assert(sizeof(((struct agxmem_io *)0)->rd) == sizeof(void *), "agxmem_io: rd is the last access hook");

static bool saw_read_in(u64 base, u64 size)
{
    for (u32 i = 0; i < n_rd; i++)
        if (rd_log[i] >= base && rd_log[i] - base < size)
            return true;
    return false;
}

TEST(full_walk_answers_every_row_from_the_adt_pas)
{
    u64 len;

    run(full_adt(), 0); /* reset the fakes; values are installed below, the run redone after */
    {
        static const u64 q0 = 0x1111111111111111ULL, q1 = 0x2222222222222222ULL;
        static const u64 a2 = 0xaaaaaaa00000000aULL, b3 = 0xbbbbbbb00000000bULL, c3 = 0xccccccc00000000cULL;
        static const u64 fw0 = 0x10bfff2c403ULL, fw2 = 0x0020010bfff244cbULL; /* the HWQ-A25 expected fwroot[0]/[2] */

        memcpy(backing + (GPU - W) + 0x00, &q0, 8);
        memcpy(backing + (GPU - W) + 0x08, &q1, 8);
        memcpy(backing + (GPU - W) + 0x20, &a2, 8);
        memcpy(backing + (GPU - W) + 0x30, &c3, 8);
        memcpy(backing + (GPU - W) + 0x38, &b3, 8);
        memcpy(backing + (FWRT - W) + 0x00, &fw0, 8);
        memcpy(backing + (FWRT - W) + 0x10, &fw2, 8);
        memcpy(backing + (HOFF - W) + 0x08, &(u64){0xdeadbeefULL}, 8);
        memcpy(backing + (HOFF - W) + 0x78, &(u64){0xfeedULL}, 8);
        memcpy(backing + (HOFF - W) + 0x600, &(u64){0x1234ULL}, 8);
        n_rd = 0;
        n_rl = 0;
        memset(reply, 0, sizeof reply);
        len = dbg_hwprobe_format_agxmem(full_adt(), &io, reply, sizeof reply);
    }
    CHECK(len > 0 && len < sizeof reply);
    CHECK(strstr(reply, "hwprobe agxmem gpu-region 0x") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem gfx-shared-l2-region 0x") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem gfx-shared-region 0x") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem gfx-handoff 0x") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem ttbat ctx0: 0x1111111111111111 0x2222222222222222\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem ttbat ctx2: 0xaaaaaaa00000000a 0x0000000000000000\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem ttbat ctx3: 0xccccccc00000000c 0xbbbbbbb00000000b\n") != NULL);
    /* the shared-L2 page read all-zero: the witness line, not per-qword lines */
    CHECK(strstr(reply, "hwprobe agxmem shl2: all zero\n") != NULL);
    CHECK(strstr(reply, "shl2[0x") == NULL);
    CHECK(strstr(reply, "hwprobe agxmem fwroot[0x0] = 0x0000010bfff2c403\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem fwroot[0x10] = 0x0020010bfff244cb\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem handoff[0x0] = 0x0000000000000000\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem handoff[0x8] = 0x00000000deadbeef\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem handoff[0x78] = 0x000000000000feed\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem handoff[0x600] = 0x0000000000001234\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: done\n") != NULL);

    /* live-ADT PA use: every load inside the window, exact count, and the readability gate saw the exact spans */
    CHECK_EQ(n_rd, 8 + 2048 + 64 + 24);
    CHECK_EQ(n_rl, 4);
    CHECK_EQ(rl_log[0][0], GPU);
    CHECK_EQ(rl_log[0][1], 64);
    CHECK_EQ(rl_log[1][0], SHL2);
    CHECK_EQ(rl_log[1][1], 0x4000);
    CHECK_EQ(rl_log[2][0], FWRT);
    CHECK_EQ(rl_log[2][1], 512);
    CHECK_EQ(rl_log[3][0], HOFF);
    CHECK_EQ(rl_log[3][1], 0x640);
}

TEST(read_ranges_are_exact)
{
    static u64 expect[8 + 2048 + 64 + 24];
    u32 n = 0;

    run(full_adt(), sizeof reply);
    for (u32 i = 0; i < 8; i++)
        expect[n++] = GPU + 8 * i;
    for (u32 i = 0; i < 2048; i++)
        expect[n++] = SHL2 + 8 * i;
    for (u32 i = 0; i < 64; i++)
        expect[n++] = FWRT + 8 * i;
    for (u64 off = 0x00; off < 0x80; off += 8)
        expect[n++] = HOFF + off;
    for (u64 off = 0x600; off < 0x640; off += 8)
        expect[n++] = HOFF + off;
    CHECK_EQ(n_rd, n);
    CHECK_MEM(rd_log, expect, sizeof expect);
}

TEST(shl2_nonzero_qwords_print_and_no_all_zero_claim)
{
    run(full_adt(), 0);
    for (u32 off = 0; off < 0x4000; off += 8) {
        u64 v = off == 0x00 || off == 0x60 || off == 0xc0 ? 0xabc000ULL + off : 0;

        memcpy(backing + (SHL2 - W) + off, &v, 8);
    }
    n_rd = 0;
    memset(reply, 0, sizeof reply);
    dbg_hwprobe_format_agxmem(full_adt(), &io, reply, sizeof reply);
    CHECK(strstr(reply, "hwprobe agxmem shl2[0x0] = 0x0000000000abc000\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem shl2[0x60] = 0x0000000000abc060\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem shl2[0xc0] = 0x0000000000abc0c0\n") != NULL);
    CHECK(strstr(reply, "shl2: all zero") == NULL);
}

TEST(unresolved_pairs_skip_only_their_own_walk)
{
    static const u64 gpu_b = GPU, gpu_s = 0x4000, shl2_b = SHL2, shl2_s = 0x4000;
    static const u64 fwrt_b = FWRT, fwrt_s = 0x80000, hoff_b = HOFF, hoff_s = 0x4000;
    static const u64 *const half[4][2] = {
        { &gpu_b, &gpu_s }, { &shl2_b, NULL }, { &fwrt_b, &fwrt_s }, { &hoff_b, &hoff_s },
    };
    static const u64 *const absent[4][2] = {
        { &gpu_b, &gpu_s }, { &shl2_b, &shl2_s }, { &fwrt_b, &fwrt_s }, { NULL, NULL },
    };

    run(build_adt(half), sizeof reply);
    CHECK(strstr(reply, "hwprobe agxmem: gfx-shared-l2-region has only half the base/size pair in the ADT, shl2 skipped\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem ttbat ctx0:") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: done\n") != NULL);
    CHECK(!saw_read_in(SHL2, 0x4000));

    run(build_adt(absent), sizeof reply);
    CHECK(strstr(reply, "hwprobe agxmem: gfx-handoff base/size not in the ADT, handoff skipped\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem handoff[0x0]") == NULL);
    CHECK(strstr(reply, "hwprobe agxmem: done\n") != NULL);
}

TEST(a_size_that_cannot_hold_the_span_skips_the_walk)
{
    static const u64 gpu_b = GPU, gpu_s = 0x20; /* smaller than the 64-byte TTBAT */
    static const u64 shl2_b = SHL2, shl2_s = 0x4000, fwrt_b = FWRT, fwrt_s = 0x80000, hoff_b = HOFF, hoff_s = 0x4000;
    static const u64 *const pairs[4][2] = {
        { &gpu_b, &gpu_s }, { &shl2_b, &shl2_s }, { &fwrt_b, &fwrt_s }, { &hoff_b, &hoff_s },
    };

    run(build_adt(pairs), sizeof reply);
    CHECK(strstr(reply, "hwprobe agxmem: gpu-region size 0x20 cannot hold the ttbat span 0x40, ttbat skipped\n") != NULL);
    CHECK(strstr(reply, "ttbat ctx0") == NULL);
    CHECK(strstr(reply, "hwprobe agxmem handoff[0x0]") != NULL);
}

TEST(the_readability_gate_refusal_loads_nothing_of_that_walk)
{
    run(full_adt(), sizeof reply);
    unreadable_at = SHL2 + 0x1000; /* the second page of the shared-L2 span */
    memcpy(backing + (FWRT - W), &(u64){0x55ULL}, 8); /* a fwroot witness line */
    n_rd = 0;
    n_rl = 0;
    memset(reply, 0, sizeof reply);
    dbg_hwprobe_format_agxmem(full_adt(), &io, reply, sizeof reply);
    CHECK(strstr(reply, "hwprobe agxmem: gfx-shared-l2-region not EL2-readable at EL2, shl2 skipped\n") != NULL);
    CHECK(!saw_read_in(SHL2, 0x4000));
    /* the other walks still ran: the gate refusal stops the affected walk only */
    CHECK(strstr(reply, "hwprobe agxmem ttbat ctx0:") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem fwroot[0x0]") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem handoff[0x0]") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: done\n") != NULL);
}

TEST(a_guarded_fault_stops_everything_with_no_retry)
{
    u32 n_fw = 0;

    run(full_adt(), 0);
    memcpy(backing + (FWRT - W), &(u64){0x77aaULL}, 8);
    fault_at = FWRT + 0x10; /* fwroot[2] */
    n_rd = 0;
    memset(reply, 0, sizeof reply);
    dbg_hwprobe_format_agxmem(full_adt(), &io, reply, sizeof reply);
    CHECK(strstr(reply, "hwprobe agxmem fwroot[0x0] = ") != NULL);
    CHECK(strstr(reply, " fault esr=0x96000005\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: stop at fwroot 0x") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: done") == NULL);
    /* fwroot[0x10] was not retried and nothing after it was read */
    for (u32 i = 0; i < n_rd; i++)
        if (rd_log[i] >= FWRT && rd_log[i] - FWRT < 0x200)
            n_fw++;
    CHECK_EQ(n_fw, 3); /* [0x0] printed, [0x8] read zero, [0x10] faulted: no retry */
    CHECK(!saw_read_in(HOFF, 0x640));
}

TEST(a_sticky_serror_stops_the_walk)
{
    run(full_adt(), sizeof reply);
    serror_at = SHL2 + 0x100;
    n_rd = 0;
    memset(reply, 0, sizeof reply);
    dbg_hwprobe_format_agxmem(full_adt(), &io, reply, sizeof reply);
    CHECK(strstr(reply, "hwprobe agxmem shl2 0x") != NULL);
    CHECK(strstr(reply, " serror\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: stop at shl2 0x") != NULL);
    CHECK(!saw_read_in(FWRT, 0x80000));
    CHECK(!saw_read_in(HOFF, 0x640));
}

TEST(reply_overflow_stops_factually_and_preserves_the_nonzero_witnesses)
{
    /* every shared-L2 qword non-zero: the reply must stop inside the shl2 walk, name the next row, keep the
     * witnesses printed so far, and never claim `all zero` for an incompletely read page */
    run(full_adt(), 0);
    for (u32 off = 0; off < 0x4000; off += 8) {
        u64 v = 0x500000ULL + off;

        memcpy(backing + (SHL2 - W) + off, &v, 8);
    }
    n_rd = 0;
    memset(reply, 0, sizeof reply);
    dbg_hwprobe_format_agxmem(full_adt(), &io, reply, AGXMEM_MIN_CAP);
    CHECK(strstr(reply, "hwprobe agxmem shl2[0x0] = ") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: stopped before shl2[0x") != NULL);
    CHECK(strstr(reply, "], reply full\n") != NULL);
    CHECK(strstr(reply, "shl2: all zero") == NULL);
    CHECK(strstr(reply, "hwprobe agxmem fwroot[0x0]") == NULL);
    CHECK(strstr(reply, "hwprobe agxmem: done") == NULL);
    CHECK(reply[strlen(reply) - 1] == '\n'); /* the stop line was never cut mid-line */
}

TEST(overflow_during_the_last_row_still_names_it)
{
    /* 40 non-zero shared-L2 qwords plus every fwroot qword: the room runs out inside the handoff walk,
     * after fwroot completed */
    run(full_adt(), 0);
    for (u32 i = 1; i <= 40; i++) {
        u64 v = 0x600000ULL + 8 * i;

        memcpy(backing + (SHL2 - W) + 8 * i, &v, 8);
    }
    for (u32 i = 0; i < 64; i++) {
        u64 v = 0x900000ULL + 8 * i;

        memcpy(backing + (FWRT - W) + 8 * i, &v, 8);
    }
    for (u64 off = 0; off < 0x640; off += 8) {
        u64 v = 0xa00000ULL + off;

        memcpy(backing + (HOFF - W) + off, &v, 8);
    }
    n_rd = 0;
    memset(reply, 0, sizeof reply);
    dbg_hwprobe_format_agxmem(full_adt(), &io, reply, AGXMEM_MIN_CAP);
    CHECK(strstr(reply, "hwprobe agxmem fwroot[0x0] = ") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem handoff[0x0] = ") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: stopped before handoff[0x") != NULL);
    CHECK(strstr(reply, "hwprobe agxmem: done") == NULL);
    CHECK(reply[strlen(reply) - 1] == '\n');
}

TEST(a_small_reply_room_reads_nothing)
{
    size_t len = run(full_adt(), AGXMEM_MIN_CAP - 1);

    CHECK(strstr(reply, "hwprobe agxmem: reply room ") != NULL);
    CHECK(strstr(reply, ", nothing read\n") != NULL);
    CHECK_EQ(n_rd, 0);
    CHECK_EQ(n_rl, 0);
    CHECK_EQ(len, strlen(reply));
}

TEST(no_sgx_node_is_one_line_and_no_reads)
{
    static const u64 *const none[4][2] = {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}};
    const void *a = build_adt(none);

    *(u32 *)((u8 *)a + 4) = 0; /* arm-io: no children now (the sgx node bytes stay unused) */
    run(a, sizeof reply);
    CHECK_STR(reply, "hwprobe agxmem: /arm-io/sgx not in the ADT, nothing read\n");
    CHECK_EQ(n_rd, 0);
    CHECK_EQ(n_rl, 0);
}
