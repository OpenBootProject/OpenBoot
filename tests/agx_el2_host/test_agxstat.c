// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of `hwprobe agxstat` (openboot/src/dbg/dbg_hwprobe.c, the S1-H2-INIT gate): the read-only status answer
 * that gates the post-drvload EL2 readback of the dedicated AGX_INIT_PROBE KMD. Pure: memory is a fake window behind
 * one read callback; no-write is structural (the resolver's only access is the dbg_hwprobe_rd callback). Every fake
 * read checks the width: a wider or narrower access fails the test, not silently. The addresses are the PROVEN M5
 * constants shared with dbg_agxpwr.h, so a test pins them here (a resolver that moved an address would be caught). */
#include "agx_test.h"
#include "dbg/dbg_hwprobe.h"
#include "dbg/dbg_agxpwr.h"
#include <string.h>

/* the PROVEN GPU window base (dbg_agxpwr.h AGXPWR_GPU_WIN): the words the fake serves sit at these offsets in it */
#define W 0x2300000000ULL

/* the fake serves exactly the four words, one cell each: a read of any other address (a constant that moved) fails
 * the test; every access checks its exact width */
#define PS_GFX (W + 0xe80110ULL)
#define CPUCTL (W + 0x2600044ULL)
#define UATEN  (W + 0xd08000ULL)
#define RVBAR  (W + 0x2050000ULL)

static u32 v_psgfx, v_cpuctl, v_uaten;
static u64 v_rvbar;

static u64 rd_log[16];
static u32 n_rd;
static u64 fault_at;  /* fake_rd returns 1 at this address (a guarded fault) */
static u64 serror_at; /* fake_rd returns 2 at this address (a sticky SError) */

static int fake_rd(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    UNUSED(ctx);
    if (n_rd < sizeof rd_log / sizeof rd_log[0])
        rd_log[n_rd] = addr;
    n_rd++;
    if (addr == fault_at) {
        CHECK_EQ(width, 4);
        *esr = 0x96000005;
        return 1;
    }
    if (addr == serror_at) {
        CHECK_EQ(width, 4);
        return 2;
    }
    switch (addr) {
    case PS_GFX:
        CHECK_EQ(width, 4);
        *val = v_psgfx;
        return 0;
    case CPUCTL:
        CHECK_EQ(width, 4);
        *val = v_cpuctl;
        return 0;
    case UATEN:
        CHECK_EQ(width, 4);
        *val = v_uaten;
        return 0;
    case RVBAR:
        CHECK_EQ(width, 8);
        *val = v_rvbar;
        return 0;
    default:
        CHECK(0); /* a read of anything but the four proven words: an address moved */
        return 1;
    }
}

static char reply[4096];

static size_t run(size_t cap)
{
    return dbg_hwprobe_format_agxstat(fake_rd, NULL, reply, cap);
}

static bool was_read(u64 pa)
{
    for (u32 i = 0; i < n_rd; i++)
        if (rd_log[i] == pa)
            return true;
    return false;
}

/* the addresses are the PROVEN ones (pinned here, shared with the agxpwr step through dbg_agxpwr.h) */
TEST(agxstat_addresses_are_the_proven_h1_ones)
{
    CHECK_EQ(AGXPWR_PS_GFX, PS_GFX);
    CHECK_EQ(AGXPWR_GPU_WIN + 0x2600044ULL, CPUCTL);
    CHECK_EQ(AGXPWR_GPU_WIN + 0xd08000ULL, UATEN);
    CHECK_EQ(AGXPWR_GPU_WIN + 0x2050000ULL, RVBAR);
}

/* the fixture of every test below: the measured H1/H-words (a-pwr-1, gpu-s1-h1) */
static void fixture(void)
{
    n_rd = 0;
    fault_at = ~0ULL;
    serror_at = ~0ULL;
    v_psgfx = 0x0f0403ffu;            /* the measured on word (MEAS_AFTER_PS_GFX) */
    v_cpuctl = 0x0u;                  /* H1: ASC CPU_CONTROL = 0 */
    v_uaten = 0x1u;                   /* H1: iBoot enabled the UAT */
    v_rvbar = 0x0000010001028001ULL;  /* the H1 RVBAR value */
    memset(reply, 0, sizeof reply);
}

TEST(agxstat_gfx_on_answers_ps_gfx_then_the_three_rows)
{
    size_t len;

    fixture();
    len = run(sizeof reply);
    CHECK(len > 0);
    CHECK(strstr(reply, "hwprobe agxstat ps_gfx 0x2300e80110 = 0x0f0403ff\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat asc_cpu_control 0x2302600044 = 0x00000000\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat uat_enable 0x2300d08000 = 0x00000001\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat rvbar 0x2302050000 = 0x0000010001028001\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat: done, GFX on\n") != NULL);
    /* ps_gfx first, the rows in order, exactly four reads */
    CHECK_EQ(n_rd, 4);
    CHECK_EQ(rd_log[0], PS_GFX);
    CHECK_EQ(rd_log[1], CPUCTL);
    CHECK_EQ(rd_log[2], UATEN);
    CHECK_EQ(rd_log[3], RVBAR);
}

TEST(agxstat_gfx_off_stops_after_ps_gfx_with_no_gpu_window_read)
{
    fixture();
    v_psgfx = 0x0f040300u; /* the measured off word (MEAS_BEFORE_PS_GFX) */
    run(sizeof reply);
    CHECK(strstr(reply, "hwprobe agxstat ps_gfx 0x2300e80110 = 0x0f040300\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat: stop, ps_gfx 0x0f040300 bits 7:4 are not 0xf (GFX off); no GPU window read\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat: done") == NULL);
    CHECK_EQ(n_rd, 1); /* ps_gfx only: nothing of the GPU window was read */
    CHECK(!was_read(CPUCTL) && !was_read(UATEN) && !was_read(RVBAR));
}

TEST(agxstat_fault_on_ps_gfx_is_a_stop_with_nothing_else_read)
{
    fixture();
    fault_at = PS_GFX;
    run(sizeof reply);
    CHECK(strstr(reply, "hwprobe agxstat ps_gfx 0x2300e80110 fault esr=0x96000005\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat: stop at ps_gfx 0x2300e80110, no later reads\n") != NULL);
    CHECK_EQ(n_rd, 1);
}

TEST(agxstat_serror_on_ps_gfx_is_a_stop_with_nothing_else_read)
{
    fixture();
    serror_at = PS_GFX;
    run(sizeof reply);
    CHECK(strstr(reply, "hwprobe agxstat ps_gfx 0x2300e80110 serror\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat: stop at ps_gfx 0x2300e80110, no later reads\n") != NULL);
    CHECK_EQ(n_rd, 1);
}

TEST(agxstat_fault_on_a_row_stops_with_no_later_reads)
{
    fixture();
    fault_at = UATEN;
    run(sizeof reply);
    CHECK(strstr(reply, "hwprobe agxstat asc_cpu_control 0x2302600044 = 0x00000000\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat uat_enable 0x2300d08000 fault esr=0x96000005\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat: stop at uat_enable 0x2300d08000, no later reads\n") != NULL);
    CHECK(strstr(reply, "hwprobe agxstat: done") == NULL);
    CHECK_EQ(n_rd, 3); /* ps_gfx, asc_cpu_control, uat_enable: rvbar was not read */
    CHECK(!was_read(RVBAR));
}

TEST(agxstat_no_reader_or_small_reply_reads_nothing)
{
    size_t len;

    memset(reply, 0, sizeof reply);
    len = dbg_hwprobe_format_agxstat(NULL, NULL, reply, sizeof reply);
    CHECK(len > 0);
    CHECK_STR(reply, "hwprobe agxstat: no reader, nothing read\n");
    n_rd = 0;
    memset(reply, 0, sizeof reply);
    len = dbg_hwprobe_format_agxstat(fake_rd, NULL, reply, AGXSTAT_MIN_CAP - 1);
    CHECK(len > 0);
    CHECK(strstr(reply, "hwprobe agxstat: reply room ") != NULL);
    CHECK(strstr(reply, ", nothing read\n") != NULL);
    CHECK_EQ(n_rd, 0);
}
