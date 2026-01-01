// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_probe.h"
#include "agx_regs.h"

#define GFX AGX_GFX_WIN_BASE

static fake_os f;
static uint32_t (*orig_rd32)(agx_os *, uint64_t);
static uint64_t (*orig_rd64)(agx_os *, uint64_t);
static agx_dev dev;
static struct { uint64_t addr; int width; } rlog[64];
static unsigned nreads;

static uint32_t w_rd32(agx_os *os, uint64_t a)
{
    if (nreads < 64) { rlog[nreads].addr = a; rlog[nreads].width = 32; }
    nreads++;
    return orig_rd32(os, a);
}

static uint64_t w_rd64(agx_os *os, uint64_t a)
{
    if (nreads < 64) { rlog[nreads].addr = a; rlog[nreads].width = 64; }
    nreads++;
    return orig_rd64(os, a);
}

static void setup(uint32_t ps)
{
    fake_os_init(&f);
    orig_rd32 = f.os.rd32; /* the fake is cast back from the agx_os pointer, so the wrapper goes into its own vtable */
    orig_rd64 = f.os.rd64;
    f.os.rd32 = w_rd32;
    f.os.rd64 = w_rd64;
    dev = (agx_dev){.os = &f.os, .gfx_base = GFX, .gfx_len = AGX_GFX_WIN_LEN};
    nreads = 0;
    fake_os_set32(&f, GFX + AGX_GFX_FENDER_PG_STATUS, ps);
}

#define PS_ON 0x000000ffu /* target 0xf, actual 0xf */

TEST(probe_never_writes) {
    struct agx_probe_result r;
    setup(PS_ON);
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(nreads, AGX_PROBE_NREADS);
    CHECK_EQ(r.gfx_on, 1);
    CHECK_EQ(r.skipped, 0);
}

TEST(probe_skips_gpu_reads_when_gfx_off) {
    struct agx_probe_result r;
    setup(0x00000030u); /* bits 7:4 != 0xf */
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    CHECK_EQ(nreads, 1);
    CHECK_EQ(rlog[0].addr, GFX + 0xe80110u);
    CHECK_EQ(r.skipped, 0x3fffeu);
    CHECK_EQ(r.gfx_on, 0);
    CHECK_EQ(r.value[0], 0x30);
    CHECK_EQ(f.nwrites, 0);
}

TEST(probe_target_on_actual_off_is_off) {
    struct agx_probe_result r;
    setup(0x0000000fu); /* target bits 3:0 = 0xf, actual bits 7:4 = 0 */
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    CHECK_EQ(nreads, 1);
    CHECK_EQ(rlog[0].addr, GFX + 0xe80110u);
    CHECK_EQ(r.skipped, 0x3fffeu);
    CHECK_EQ(r.gfx_on, 0);
    CHECK_EQ(f.nwrites, 0);
}

TEST(probe_actual_on_target_off_is_on) {
    struct agx_probe_result r;
    setup(0x100000f0u); /* actual bits 7:4 = 0xf, target bits 3:0 = 0, bit 28 set */
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    CHECK_EQ(nreads, AGX_PROBE_NREADS);
    CHECK_EQ(r.skipped, 0);
    CHECK_EQ(r.gfx_on, 1);
    CHECK_EQ(f.nwrites, 0);
}

TEST(probe_reads_in_table_order_with_widths) {
    static const uint32_t off[AGX_PROBE_NREADS] = {0xe80110, 0xd04000, 0xd04008, 0xd04010, 0xd04014, 0xd04018, 0xd0401c,
                                                   0xd08000, 0xd08004, 0xd08008, 0xd08014, 0xd08018, 0xd0802c,
                                                   0x2600044, 0x2608000, 0x2608114, 0x2050000, 0xd8c0};
    struct agx_probe_result r;
    unsigned i;
    setup(PS_ON);
    fake_os_set32(&f, GFX + 0xd04000, 0x0b020000);
    fake_os_set64(&f, GFX + 0x2050000, 0x1122334455667788ull);
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    CHECK_EQ(nreads, AGX_PROBE_NREADS);
    for (i = 0; i < AGX_PROBE_NREADS; i++) {
        CHECK_EQ(agx_probe_reads[i].gpu_off, off[i]);
        CHECK_EQ(rlog[i].addr, GFX + off[i]);
        CHECK_EQ(rlog[i].width, (i == 16 || i == 17) ? 64 : 32);
        CHECK_EQ(agx_probe_reads[i].width, rlog[i].width);
        CHECK_EQ(agx_probe_reads[i].pre, i == 0 ? AGX_PROBE_ALWAYS : AGX_PROBE_IF_GFX_ON);
        CHECK(agx_probe_reads[i].name && agx_probe_reads[i].name[0]);
    }
    CHECK_STR(agx_probe_reads[0].name, "ps_gfx");
    CHECK_STR(agx_probe_reads[1].name, "chip_info_0");
    CHECK_STR(agx_probe_reads[16].name, "rvbar");
    CHECK_STR(agx_probe_reads[17].name, "fault");
    CHECK_EQ(r.value[1], 0x0b020000);
    CHECK_EQ(r.value[16], 0x1122334455667788ull);
}

TEST(probe_never_reads_a_mailbox_data_word) {
    struct agx_probe_result r;
    unsigned i;
    setup(PS_ON);
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    for (i = 0; i < nreads; i++) {
        uint64_t a = rlog[i].addr;
        CHECK(!(a >= AGX_ASC_GFX_BASE + 0x8800 && a <= AGX_ASC_GFX_BASE + 0x8838)); /* a read pops the FIFO */
        CHECK(!(a >= AGX_ASC_GFX_BASE + 0x8800 && a < AGX_ASC_GFX_BASE + 0x8840));
        CHECK(a != GFX + 0xd14000u);                        /* Q-A2 stays an OpenBoot monitor read */
        CHECK(!(a >= 0x288374000ull && a < 0x288375000ull)); /* FTAB fabric */
    }
    for (i = 0; i < AGX_PROBE_NREADS; i++) {
        uint32_t o = agx_probe_reads[i].gpu_off;
        CHECK(!(o >= AGX_OFF_ASC_GFX + 0x8800 && o <= AGX_OFF_ASC_GFX + 0x8838));
        CHECK(o != 0xd14000u);
    }
}

TEST(probe_table_offsets_lie_inside_the_window) {
    unsigned i;
    for (i = 0; i < AGX_PROBE_NREADS; i++) {
        uint64_t o = agx_probe_reads[i].gpu_off, w = agx_probe_reads[i].width;
        CHECK(w == 32 || w == 64);
        CHECK(!(o & (w / 8 - 1)));
        CHECK(o + w / 8 <= AGX_GFX_WIN_LEN);
    }
}

TEST(probe_rejects_null) {
    struct agx_probe_result r;
    setup(PS_ON);
    CHECK_EQ(agx_probe_run(NULL, &r), AGX_EINVAL);
    CHECK_EQ(agx_probe_run(&dev, NULL), AGX_EINVAL);
    CHECK_EQ(nreads, 0);
}

TEST(probe_log_prints_the_step_one_line) {
    struct agx_probe_result r;
    setup(PS_ON);
    fake_os_set32(&f, GFX + 0xd04000, 0x0b020000);
    fake_os_set32(&f, GFX + 0xd08000, 1);
    fake_os_set32(&f, GFX + 0xd08004, 0x3ff);
    fake_os_set64(&f, GFX + 0x2050000, 0x5);
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    agx_probe_log(&dev, &r);
    CHECK_STR(f.last_log, "agx: probe done armed=0 ps=0xff chip=0xb020000 uat=0x1/0x3ff asc=0x0/0x0 rvbar=0x5\n");
    CHECK_EQ(f.nwrites, 0);
}

TEST(probe_log_with_gfx_off_says_skipped) {
    struct agx_probe_result r;
    setup(0);
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    agx_probe_log(&dev, &r);
    CHECK(strstr(f.last_log, "gfx off") != NULL);
    CHECK(strstr(f.last_log, "ps=0x0") != NULL);
}

TEST(chip_decode_matches_the_kb_table) {
    uint32_t chip = 0xdead, sub = 0xdead;
    /* D:581-586: family byte 0x0b; v2 (23:16) 2/3/4/6 -> 0x17/0x18/0x19/0x1a */
    CHECK_EQ(agx_chip_decode(0x0b020000, &chip, &sub), AGX_OK);
    CHECK_EQ(chip, 0x17); CHECK_EQ(sub, AGX_FW_SUB_A0);
    CHECK_EQ(agx_chip_decode(0x0b031000, &chip, &sub), AGX_OK);
    CHECK_EQ(chip, 0x18); CHECK_EQ(sub, AGX_FW_SUB_B0);
    CHECK_EQ(agx_chip_decode(0x0b041100, &chip, &sub), AGX_OK);
    CHECK_EQ(chip, 0x19); CHECK_EQ(sub, AGX_FW_SUB_B1);
    CHECK_EQ(agx_chip_decode(0x0b042000, &chip, &sub), AGX_OK);
    CHECK_EQ(chip, 0x19); CHECK_EQ(sub, AGX_FW_SUB_C0);
    CHECK_EQ(agx_chip_decode(0x0b061000, &chip, &sub), AGX_OK);
    CHECK_EQ(chip, 0x1a); CHECK_EQ(sub, AGX_FW_SUB_A0);
    CHECK_EQ(agx_chip_decode(0x0b061100, &chip, &sub), AGX_OK);
    CHECK_EQ(chip, 0x1a); CHECK_EQ(sub, AGX_FW_SUB_A1);
}

TEST(chip_decode_rejects_what_it_does_not_know) {
    uint32_t chip = 0xdead, sub = 0xdead;
    CHECK_EQ(agx_chip_decode(0x0a020000, &chip, &sub), AGX_EIO); /* family 0x0a */
    CHECK_EQ(agx_chip_decode(0x0b050000, &chip, &sub), AGX_EIO); /* unknown variant byte */
    CHECK_EQ(agx_chip_decode(0x0b020100, &chip, &sub), AGX_EIO); /* G17G with nibbles 0/1 */
    CHECK_EQ(agx_chip_decode(0x0b060000, &chip, &sub), AGX_EIO); /* G17D with nibbles 0/0 */
    CHECK_EQ(agx_chip_decode(0x0b063000, &chip, &sub), AGX_EIO);
    CHECK_EQ(agx_chip_decode(0, &chip, &sub), AGX_EIO);
    CHECK_EQ(chip, 0xdead); /* outputs untouched on failure */
    CHECK_EQ(sub, 0xdead);
    CHECK_EQ(agx_chip_decode(0x0b020000, NULL, &sub), AGX_EINVAL);
    CHECK_EQ(agx_chip_decode(0x0b020000, &chip, NULL), AGX_EINVAL);
}
