// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of agx_guest: the AGX_GUEST launch gate (six rules, in order), its console text, the IRQ take plan (gap 3) and the stage-2
 * self-check. Pure code; nothing here touches hardware. */
#include "agx_test.h"
#include "agx_guest.h"
#include "guest_reset.h"
#include <string.h>

#define WIN_BASE 0x2300000000ull
#define WIN_SIZE 0x3fdc000ull

static const struct agx_gate_range g_regions[] = {
    {0x10bfff20000ull, 0x4000, "gfx-handoff"},
    {0x10bfff28000ull, 0x80000, "gfx-shared"},
    {0x10bfff24000ull, 0x4000, "gfx-shared-l2"},
    {0x10bfffa8000ull, 0x4000, "gpu-region"},
    {0x100024f4000ull, 0xc0000, "gfx-data"},
};
/* the iBoot carve-outs the regions claim whole (region-id 56, 52, 217, 8) */
static const struct agx_gate_range g_carve[] = {
    {0x10bfff20000ull, 0x4000, "region-id-56"},
    {0x10bfff24000ull, 0x4000, "region-id-217"},
    {0x10bfff28000ull, 0x80000, "region-id-52"},
    {0x10bfffa8000ull, 0x4000, "region-id-8"},
};
static const struct agx_gate_range g_hidden[] = {
    {0x10b00000000ull, 0x1000000, "tz"},
    {0x10af0000000ull, 0x10000, "tz band"},
    {0x2a0000000ull, 0x4000, "ans"},
    {0x10100000000ull, 0x1000000, "el2 image"},
};

static struct agx_gate_in good(void)
{
    struct agx_gate_in in;
    memset(&in, 0, sizeof in);
    in.node_flags = AGX_GATE_NODE_ALL;
    in.window = (struct agx_gate_range){WIN_BASE, WIN_SIZE, "gpu window"};
    in.region = g_regions;
    in.nregion = 5;
    in.hidden = g_hidden;
    in.nhidden = 4;
    in.carve = g_carve;
    in.ncarve = 4;
    in.power = AGX_GATE_PWR_OK;
    return in;
}

static int gate(const struct agx_gate_in *in, struct agx_gate_out *o)
{
    return agx_guest_gate(in, o);
}

TEST(accept_case_no_disk_write)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
    CHECK_EQ(o.verdict, AGX_GATE_ALLOW);
    CHECK_STR(o.rule, "");
}

TEST(accept_case_disk_write_with_owner_switch)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    in.disk_write = true;
    in.disk_ok = true;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
}

TEST(rule1_fw_boot_refuses_and_wins_over_everything)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    in.fw_boot_attempted = true;
    in.node_flags = 0;
    in.power = AGX_GATE_PWR_FAILED;
    in.disk_write = true;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R1_FWBOOT);
    CHECK_STR(o.rule, "fw-boot");
}

TEST(rule2_each_missing_prerequisite_refuses_and_names_the_bit)
{
    static const u32 bits[] = {AGX_GATE_NODE_EL1, AGX_GATE_NODE_RECORD, AGX_GATE_NODE_VGIC_IPA, AGX_GATE_NODE_INTIDS};
    for (u32 i = 0; i < 4; i++) {
        struct agx_gate_in in = good();
        struct agx_gate_out o;
        in.node_flags = AGX_GATE_NODE_ALL & ~bits[i];
        CHECK_EQ(gate(&in, &o), AGX_GATE_R2_NODE);
        CHECK_EQ(o.node_missing, bits[i]);
        CHECK_STR(o.rule, "node");
    }
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    in.node_flags = 0;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R2_NODE);
    CHECK_EQ(o.node_missing, AGX_GATE_NODE_ALL);
}

TEST(rule2_wins_over_rule3)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    static const struct agx_gate_range h[] = {{WIN_BASE, 0x1000, "x"}};
    in.hidden = h;
    in.nhidden = 1;
    in.node_flags = 0;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R2_NODE);
}

TEST(rule3_window_overlap_names_both_ranges)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    static const struct agx_gate_range h[] = {{WIN_BASE + 0x1000, 0x1000, "dcp pool"}};
    in.hidden = h;
    in.nhidden = 1;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_OVERLAP);
    CHECK_STR(o.a.name, "gpu window");
    CHECK_STR(o.b.name, "dcp pool");
    CHECK_EQ(o.b.base, WIN_BASE + 0x1000);
    CHECK_STR(o.rule, "overlap");
}

TEST(rule3_region_overlap_each_hidden_kind)
{
    static const char *const kinds[] = {"tz", "tz band", "dcp pool", "ans", "sart", "usb dart", "usb dart table", "obmedia", "el2 image", "el2 heap"};
    for (u32 k = 0; k < 10; k++) {
        struct agx_gate_in in = good();
        struct agx_gate_out o;
        /* a hidden range that covers the middle of gfx-data */
        struct agx_gate_range h[1] = {{0x100024f4000ull + 0x8000, 0x1000, kinds[k]}};
        in.hidden = h;
        in.nhidden = 1;
        CHECK_EQ(gate(&in, &o), AGX_GATE_R3_OVERLAP);
        CHECK_STR(o.a.name, "gfx-data");
        CHECK_STR(o.b.name, kinds[k]);
    }
}

TEST(rule3_touching_ranges_do_not_overlap)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    /* ends exactly where the window begins; starts exactly where it ends; same for a region */
    struct agx_gate_range h[4] = {
        {WIN_BASE - 0x1000, 0x1000, "below window"},
        {WIN_BASE + WIN_SIZE, 0x1000, "above window"},
        {0x100024f4000ull - 0x4000, 0x4000, "below gfx-data"},
        {0x100024f4000ull + 0xc0000, 0x4000, "above gfx-data"},
    };
    in.hidden = h;
    in.nhidden = 4;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
    h[1].base -= 1; /* one byte in */
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_OVERLAP);
}

TEST(rule3_one_byte_overlaps_at_both_edges_of_a_region)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    struct agx_gate_range h[1];
    in.hidden = h;
    in.nhidden = 1;
    h[0] = (struct agx_gate_range){0x10bfff20000ull - 1, 2, "straddles start"};
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_OVERLAP);
    h[0] = (struct agx_gate_range){0x10bfff20000ull + 0x4000 - 1, 2, "straddles end"};
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_OVERLAP);
    h[0] = (struct agx_gate_range){0x10bfff20000ull + 1, 1, "inside"};
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_OVERLAP);
}

TEST(rule3_zero_size_ranges_are_absent)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    struct agx_gate_range h[2] = {
        {WIN_BASE + 0x100, 0, "empty hidden inside the window"},
        {0x10bfff20000ull + 8, 0, "empty hidden inside a region"},
    };
    struct agx_gate_range reg[2] = {
        {0x10b00000000ull + 4, 0, "empty region inside tz"},
        {0x10bfff20000ull, 0x4000, "gfx-handoff"},
    };
    in.hidden = h;
    in.nhidden = 2;
    in.region = reg;
    in.nregion = 2;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
    /* an empty window overlaps nothing either */
    in.window.size = 0;
    in.hidden = g_hidden;
    in.nhidden = 4;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
}

TEST(rule3_wraparound_is_refused_not_ignored)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    struct agx_gate_range h[1] = {{0xfffffffffffff000ull, 0x2000, "wraps hidden"}};
    in.hidden = h;
    in.nhidden = 1;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_RANGE);
    CHECK_STR(o.a.name, "wraps hidden");
    in = good();
    in.window.base = 0xffffffffffff0000ull;
    in.window.size = 0x20000;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_RANGE);
    in = good();
    struct agx_gate_range r[1] = {{0xfffffffffffffff0ull, 0x20, "wraps region"}};
    in.region = r;
    in.nregion = 1;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_RANGE);
    CHECK_STR(o.a.name, "wraps region");
    /* a range ending exactly at 2^64 is refused too: base + size is 0 in 64 bits, the planner's own rule (agx_reserve.c wraps) */
    r[0] = (struct agx_gate_range){0xfffffffffffff000ull, 0x1000, "last page"};
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_RANGE);
    /* one byte less is fine */
    r[0] = (struct agx_gate_range){0xfffffffffffff000ull, 0xfff, "almost last page"};
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
}

TEST(rule4_whole_carveout_inside_a_bigger_region_is_the_claim)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    /* one region that holds two whole entries */
    struct agx_gate_range r[1] = {{0x10bfff20000ull, 0x10000, "big"}};
    static const struct agx_gate_range c[2] = {{0x10bfff20000ull, 0x4000, "e1"}, {0x10bfff24000ull, 0x4000, "e2"}};
    in.region = r;
    in.nregion = 1;
    in.carve = c;
    in.ncarve = 2;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
}

TEST(rule4_region_covers_only_part_of_an_entry)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    static const struct agx_gate_range c[1] = {{0x10bfff28000ull, 0x100000, "entry sticks out above"}};
    in.carve = c;
    in.ncarve = 1;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R4_PARTIAL);
    CHECK_STR(o.a.name, "gfx-shared");
    CHECK_STR(o.b.name, "entry sticks out above");
    CHECK_STR(o.rule, "partial");
}

TEST(rule4_entry_sticks_out_below_and_region_inside_entry)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    struct agx_gate_range c[1] = {{0x10bfff24000ull - 0x4000, 0x8000, "starts below shared-l2"}};
    in.carve = c;
    in.ncarve = 1;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R4_PARTIAL);
    /* a region smaller than its entry: also a partial claim */
    c[0] = (struct agx_gate_range){0x10bfffa8000ull, 0x8000, "bigger than gpu-region"};
    CHECK_EQ(gate(&in, &o), AGX_GATE_R4_PARTIAL);
    CHECK_STR(o.a.name, "gpu-region");
}

TEST(rule4_touching_entry_is_not_a_partial_claim)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    static const struct agx_gate_range c[2] = {{0x10bfff20000ull - 0x4000, 0x4000, "ends where handoff starts"},
                                               {0x10bfff20000ull + 0x4000, 0, "empty entry"}};
    in.carve = c;
    in.ncarve = 2;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
}

TEST(rule4_a_wrapping_entry_is_refused)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    static const struct agx_gate_range c[1] = {{0xfffffffffffff000ull, 0x2000, "wraps"}};
    in.carve = c;
    in.ncarve = 1;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R4_PARTIAL);
}

TEST(rule3_wins_over_rule4)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    static const struct agx_gate_range c[1] = {{0x10bfff28000ull, 0x100000, "partial"}};
    static const struct agx_gate_range h[1] = {{0x10bfff20000ull, 0x1000, "tz"}};
    in.carve = c;
    in.ncarve = 1;
    in.hidden = h;
    in.nhidden = 1;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R3_OVERLAP);
}

TEST(rule5_power_not_run_asks_for_the_step_then_failure_refuses)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    in.power = AGX_GATE_PWR_NOT_RUN;
    CHECK_EQ(gate(&in, &o), AGX_GATE_NEED_POWER);
    in.power = AGX_GATE_PWR_FAILED;
    in.power_end = 5;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R5_POWER);
    CHECK_STR(o.rule, "power");
}

TEST(rule5_is_asked_only_after_rules_1_to_4_hold)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    in.power = AGX_GATE_PWR_NOT_RUN;
    in.fw_boot_attempted = true;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R1_FWBOOT);
    in.fw_boot_attempted = false;
    in.node_flags = 0;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R2_NODE);
}

TEST(rule6_disk_write_without_the_owner_switch_refuses)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    in.disk_write = true;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R6_DISK);
    CHECK_STR(o.rule, "disk-write");
    in.disk_ok = true;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
    in.disk_write = false;
    in.disk_ok = false;
    CHECK_EQ(gate(&in, &o), AGX_GATE_ALLOW);
}

TEST(rule6_comes_after_rule5)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    in.disk_write = true;
    in.power = AGX_GATE_PWR_FAILED;
    CHECK_EQ(gate(&in, &o), AGX_GATE_R5_POWER);
    in.power = AGX_GATE_PWR_NOT_RUN;
    CHECK_EQ(gate(&in, &o), AGX_GATE_NEED_POWER);
}

TEST(null_and_bad_input)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    CHECK_EQ(agx_guest_gate(NULL, &o), AGX_GATE_BAD_INPUT);
    CHECK_EQ(agx_guest_gate(&in, NULL), AGX_GATE_BAD_INPUT);
    in.region = NULL;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_BAD_INPUT);
    in = good();
    in.hidden = NULL;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_BAD_INPUT);
    in = good();
    in.carve = NULL;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_BAD_INPUT);
    in = good();
    in.nregion = 0;
    in.region = NULL;
    in.nhidden = 0;
    in.hidden = NULL;
    in.ncarve = 0;
    in.carve = NULL;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_ALLOW);
}

/* ---- text ---- */

static bool has(const char *hay, const char *needle)
{
    return strstr(hay, needle) != NULL;
}

TEST(text_allow_lists_every_input_range_once_and_ends_with_the_verdict)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    char buf[4096];
    gate(&in, &o);
    u32 n = agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK_EQ(n, strlen(buf));
    CHECK(has(buf, "agx guest gate: in window gpu window 0x2300000000+0x3fdc000\n"));
    CHECK(has(buf, "agx guest gate: in region gfx-handoff 0x10bfff20000+0x4000\n"));
    CHECK(has(buf, "agx guest gate: in hidden ans 0x2a0000000+0x4000\n"));
    CHECK(has(buf, "agx guest gate: in carve region-id-8 0x10bfffa8000+0x4000\n"));
    CHECK(has(buf, "agx guest gate: ALLOW regions=5 hidden=4 carve=4 power=on disk_write=0\n"));
    /* every line starts with the prefix; one line per range: 1 header + 1 window + 5 + 4 + 4 + verdict */
    u32 lines = 0;
    for (const char *p = buf; *p; p++)
        if (*p == '\n')
            lines++;
    CHECK_EQ(lines, 1 + 1 + 5 + 4 + 4 + 1);
    for (const char *p = buf; *p; p = strchr(p, '\n') + 1)
        CHECK(strncmp(p, "agx guest gate: ", 16) == 0);
    /* the verdict is the last line */
    const char *last = strrchr(buf, '\n');
    CHECK(last != NULL);
    last = buf + n - 1;
    while (last > buf && last[-1] != '\n')
        last--;
    CHECK(strncmp(last, "agx guest gate: ALLOW", 21) == 0);
}

TEST(text_allow_with_disk_write_says_the_owner_switch)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    char buf[4096];
    in.disk_write = in.disk_ok = true;
    gate(&in, &o);
    agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "disk_write=1 (maintainer switch AGX_GUEST_DISK_OK set)\n"));
}

TEST(text_each_refusal_names_the_rule_and_the_ranges)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    char buf[4096];

    in.fw_boot_attempted = true;
    gate(&in, &o);
    agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "agx guest gate: REFUSED: fw-boot: agxfw boot ran in this boot"));

    in = good();
    in.node_flags = AGX_GATE_NODE_ALL & ~(AGX_GATE_NODE_EL1 | AGX_GATE_NODE_VGIC_IPA);
    gate(&in, &o);
    agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "REFUSED: node: GPU node prerequisites missing: not-an-EL1-launch,vGIC-window-not-at-0x1F000000000\n"));

    in = good();
    static const struct agx_gate_range h[1] = {{WIN_BASE + 0x1000, 0x1000, "dcp pool"}};
    in.hidden = h;
    in.nhidden = 1;
    gate(&in, &o);
    agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "REFUSED: overlap: gpu window 0x2300000000+0x3fdc000 overlaps dcp pool 0x2300001000+0x1000 (hidden or protected by stage 2)\n"));

    in = good();
    static const struct agx_gate_range c[1] = {{0x10bfff28000ull, 0x100000, "big entry"}};
    in.carve = c;
    in.ncarve = 1;
    gate(&in, &o);
    agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "REFUSED: partial: gfx-shared 0x10bfff28000+0x80000 claims only part of carve-out big entry 0x10bfff28000+0x100000\n"));

    in = good();
    in.power = AGX_GATE_PWR_FAILED;
    in.power_end = 5;
    gate(&in, &o);
    agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "REFUSED: power: the GFX power step failed (agxpwr end 5)\n"));

    in = good();
    in.disk_write = true;
    gate(&in, &o);
    agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "REFUSED: disk-write: the image can write to the disk and the GPU has no IOMMU; build with AGX_GUEST_DISK_OK=1"));

    in = good();
    in.power = AGX_GATE_PWR_NOT_RUN;
    gate(&in, &o);
    agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "agx guest gate: pending power step\n"));
}

TEST(text_truncates_and_terminates_and_survives_null)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    char buf[64];
    gate(&in, &o);
    u32 n = agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(n <= sizeof buf - 1);
    CHECK_EQ(buf[n], 0);
    CHECK_EQ(agx_guest_gate_format(&in, &o, NULL, 10), 0);
    CHECK_EQ(agx_guest_gate_format(&in, &o, buf, 0), 0);
    char one[1];
    CHECK_EQ(agx_guest_gate_format(&in, &o, one, 1), 0);
    char big[512];
    agx_guest_gate_format(NULL, NULL, big, sizeof big);
    CHECK(has(big, "REFUSED: input"));
}

TEST(text_cuts_input_lines_not_the_verdict_when_the_room_is_short)
{
    struct agx_gate_in in = good();
    struct agx_gate_out o;
    char buf[420];
    gate(&in, &o);
    u32 n = agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(n < sizeof buf);
    CHECK(has(buf, "more input lines cut (reply room)\n"));
    CHECK(has(buf, "agx guest gate: ALLOW regions=5 hidden=4 carve=4 power=on disk_write=0\n"));
    CHECK_EQ(buf[n - 1], '\n');
    /* a refusal keeps its named ranges when the room is short */
    static const struct agx_gate_range h[1] = {{WIN_BASE + 0x1000, 0x1000, "dcp pool"}};
    in.hidden = h;
    in.nhidden = 1;
    gate(&in, &o);
    n = agx_guest_gate_format(&in, &o, buf, sizeof buf);
    CHECK(has(buf, "REFUSED: overlap: gpu window 0x2300000000+0x3fdc000 overlaps dcp pool 0x2300001000+0x1000 (hidden or protected by stage 2)\n"));
    /* nothing but the verdict fits in a very small room */
    char tiny[200];
    n = agx_guest_gate_format(&in, &o, tiny, sizeof tiny);
    CHECK(n < sizeof tiny && tiny[n] == 0);
    CHECK(has(tiny, "agx guest gate: REFUSED: overlap"));
}

/* ---- gap 3: the take plan ---- */

TEST(take_plan_table)
{
    /* usbpt_compiled, usb_empty, guest, gpu_table, owner -> who, reads */
    static const struct {
        bool usbpt, empty, guest, gpu;
        int owner, who;
        u32 reads;
    } t[] = {
        /* USBPT not compiled: the GPU-only take reads once when the table is installed */
        {false, true, false, true, AGX_OWNER_GPU, AGX_TAKE_GPU, 1},
        {false, true, false, true, AGX_OWNER_NONE, AGX_TAKE_NOBODY, 1},
        {false, true, false, false, AGX_OWNER_GPU, AGX_TAKE_NOBODY, 0},
        {false, true, true, true, AGX_OWNER_GPU, AGX_TAKE_GPU, 1},
        /* USBPT compiled, a USB table with rows: one read, USB first, a foreign event offered to the GPU rows */
        {true, false, false, true, AGX_OWNER_USB, AGX_TAKE_USB, 1},
        {true, false, false, true, AGX_OWNER_GPU, AGX_TAKE_GPU, 1},
        {true, false, false, true, AGX_OWNER_NONE, AGX_TAKE_NOBODY, 1},
        {true, false, true, true, AGX_OWNER_GPU, AGX_TAKE_GPU, 1},
        {true, false, true, false, AGX_OWNER_GPU, AGX_TAKE_NOBODY, 1},
        /* USBPT compiled, empty USB table, flag off: today's defect, nothing is read and the GPU event is lost */
        {true, true, false, true, AGX_OWNER_GPU, AGX_TAKE_NOBODY, 0},
        {true, true, false, true, AGX_OWNER_NONE, AGX_TAKE_NOBODY, 0},
        {true, true, false, true, AGX_OWNER_USB, AGX_TAKE_NOBODY, 0},
        /* the same with AGX_GUEST: the GPU rows are offered, still one read */
        {true, true, true, true, AGX_OWNER_GPU, AGX_TAKE_GPU, 1},
        {true, true, true, true, AGX_OWNER_NONE, AGX_TAKE_NOBODY, 1},
        {true, true, true, true, AGX_OWNER_USB, AGX_TAKE_NOBODY, 1},
        {true, true, true, false, AGX_OWNER_GPU, AGX_TAKE_NOBODY, 0},
    };
    for (u32 i = 0; i < sizeof t / sizeof t[0]; i++) {
        struct agx_take_in in = {t[i].usbpt, t[i].empty, t[i].guest, t[i].gpu, t[i].owner};
        struct agx_take_out o;
        agx_guest_take_plan(&in, &o);
        CHECK_EQ(o.who, t[i].who);
        CHECK_EQ(o.aic_reads, t[i].reads);
    }
}

TEST(take_plan_never_reads_twice_in_any_combination)
{
    for (u32 m = 0; m < 32; m++)
        for (int owner = AGX_OWNER_NONE; owner <= AGX_OWNER_GPU; owner++) {
            struct agx_take_in in = {!!(m & 1), !!(m & 2), !!(m & 4), !!(m & 8), owner};
            struct agx_take_out o;
            agx_guest_take_plan(&in, &o);
            CHECK(o.aic_reads <= 1);
            CHECK(o.who == AGX_TAKE_NOBODY || o.aic_reads == 1);
        }
    struct agx_take_out o;
    agx_guest_take_plan(NULL, &o);
    CHECK_EQ(o.who, AGX_TAKE_NOBODY);
    CHECK_EQ(o.aic_reads, 0);
}

TEST(take_entry_decision_matches_the_plan)
{
    CHECK(agx_guest_usb_empty_offers_gpu(true));
    CHECK(!agx_guest_usb_empty_offers_gpu(false));
    for (int g = 0; g < 2; g++) {
        struct agx_take_in in = {true, true, !!g, true, AGX_OWNER_GPU};
        struct agx_take_out o;
        agx_guest_take_plan(&in, &o);
        CHECK_EQ(o.aic_reads, agx_guest_usb_empty_offers_gpu(!!g) ? 1 : 0);
    }
}

/* ---- the stage-2 self-check ---- */

struct fake_s2 {
    struct agx_gate_range mapped[4];
    u32 n, asked;
};

static bool fake_mapped(void *ctx, u64 ipa)
{
    struct fake_s2 *f = ctx;
    f->asked++;
    for (u32 i = 0; i < f->n; i++)
        if (ipa >= f->mapped[i].base && ipa < f->mapped[i].base + f->mapped[i].size)
            return true;
    return false;
}

TEST(selfcheck_clean_and_mapped)
{
    static const struct agx_gate_range ans[] = {{0x2a0000000ull, 0x4000, "ans"}, {0x2a8000000ull + 0x80, 0x100, "sart"}, {0x2b0000000ull, 0, "empty"}};
    struct fake_s2 f = {{{0x2a0004000ull, 0x1000, 0}}, 1, 0};
    u64 ipa = 7;
    CHECK_EQ(agx_guest_s2_selfcheck(ans, 3, fake_mapped, &f, &ipa), 0);
    CHECK_EQ(ipa, 0);
    CHECK_EQ(f.asked, 4 + 1); /* ans: 4 pages, sart: 1 page (an unaligned base is rounded down), empty: none */
    /* a page of the second range is still mapped */
    f.mapped[0] = (struct agx_gate_range){0x2a8000000ull, 0x1000, 0};
    CHECK_EQ(agx_guest_s2_selfcheck(ans, 3, fake_mapped, &f, &ipa), 2);
    CHECK_EQ(ipa, 0x2a8000000ull);
    /* the last page of the first range */
    f.mapped[0] = (struct agx_gate_range){0x2a0003000ull, 0x1000, 0};
    CHECK_EQ(agx_guest_s2_selfcheck(ans, 3, fake_mapped, &f, &ipa), 1);
    CHECK_EQ(ipa, 0x2a0003000ull);
    /* a page just past the end is not asked */
    f.mapped[0] = (struct agx_gate_range){0x2a0004000ull, 0x1000, 0};
    CHECK_EQ(agx_guest_s2_selfcheck(ans, 1, fake_mapped, &f, &ipa), 0);
}

TEST(selfcheck_refuses_nulls_and_wraps)
{
    struct fake_s2 f = {{{0}}, 0, 0};
    u64 ipa = 1;
    static const struct agx_gate_range w[] = {{0xfffffffffffff000ull, 0x2000, "wraps"}};
    CHECK_EQ(agx_guest_s2_selfcheck(NULL, 1, fake_mapped, &f, &ipa), -1);
    CHECK_EQ(agx_guest_s2_selfcheck(w, 1, NULL, &f, &ipa), -1);
    CHECK_EQ(agx_guest_s2_selfcheck(w, 1, fake_mapped, &f, &ipa), -1);
    CHECK_EQ(ipa, 0xfffffffffffff000ull);
    CHECK_EQ(agx_guest_s2_selfcheck(NULL, 0, fake_mapped, &f, NULL), 0);
    /* a range that ends at 2^64 counts as a wrap (base + size is 0); one byte short is walked, one page, and the loop ends */
    static const struct agx_gate_range last[] = {{0xfffffffffffff000ull, 0x1000, "last"}};
    CHECK_EQ(agx_guest_s2_selfcheck(last, 1, fake_mapped, &f, &ipa), -1);
    static const struct agx_gate_range last2[] = {{0xfffffffffffff000ull, 0xfff, "almost last"}};
    CHECK_EQ(agx_guest_s2_selfcheck(last2, 1, fake_mapped, &f, &ipa), 0);
    CHECK_EQ(f.asked, 1);
}

/* ---- the guest reset policy (agx_guest.h) ---- */

TEST(reset_policy_request_numbers_are_guest_reset_kinds)
{
    /* agx_guest.h repeats the numbers of enum guest_reset_kind (the classifier the PSCI code uses): they must stay the same */
    CHECK_EQ(AGX_GRESET_REQ_NONE, GUEST_RESET_NONE);
    CHECK_EQ(AGX_GRESET_REQ_RESET, GUEST_RESET_SYSTEM_RESET);
    CHECK_EQ(AGX_GRESET_REQ_RESET2, GUEST_RESET_SYSTEM_RESET2);
    CHECK_EQ(AGX_GRESET_REQ_OFF, GUEST_RESET_SYSTEM_OFF);
    CHECK_EQ(guest_reset_classify(0x84000009u), GUEST_RESET_SYSTEM_RESET); /* the classifier on the real function ids, SMC32 and SMC64 */
    CHECK_EQ(guest_reset_classify(0xc4000009u), GUEST_RESET_SYSTEM_RESET);
    CHECK_EQ(guest_reset_classify(0x84000008u), GUEST_RESET_SYSTEM_OFF);
    CHECK_EQ(guest_reset_classify(0x84000012u), GUEST_RESET_SYSTEM_RESET2);
}

TEST(reset_policy_table)
{
    /* the guest does not own the GPU: nothing changes, whatever the request */
    for (int req = AGX_GRESET_REQ_NONE; req <= AGX_GRESET_REQ_OFF; req++)
        CHECK_EQ(agx_guest_reset_decide(req, false), AGX_GRESET_ACT_UNCHANGED);
    /* it owns it */
    CHECK_EQ(agx_guest_reset_decide(AGX_GRESET_REQ_RESET, true), AGX_GRESET_ACT_MACHINE_RESET);
    CHECK_EQ(agx_guest_reset_decide(AGX_GRESET_REQ_OFF, true), AGX_GRESET_ACT_OFF_PARK);
    CHECK_EQ(agx_guest_reset_decide(AGX_GRESET_REQ_RESET2, true), AGX_GRESET_ACT_RESET2_REFUSED);
    CHECK_EQ(agx_guest_reset_decide(AGX_GRESET_REQ_NONE, true), AGX_GRESET_ACT_UNCHANGED);
    CHECK_EQ(agx_guest_reset_decide(-1, true), AGX_GRESET_ACT_UNCHANGED);
    CHECK_EQ(agx_guest_reset_decide(99, true), AGX_GRESET_ACT_UNCHANGED);
    /* no request ever maps to "restart the guest": the only actions are a machine reset, the existing park, and the existing NOT_SUPPORTED */
    for (int req = -2; req < 6; req++) {
        int act = agx_guest_reset_decide(req, true);
        CHECK(act == AGX_GRESET_ACT_UNCHANGED || act == AGX_GRESET_ACT_MACHINE_RESET || act == AGX_GRESET_ACT_OFF_PARK || act == AGX_GRESET_ACT_RESET2_REFUSED);
    }
}

TEST(reset_policy_lines)
{
    CHECK_STR(agx_guest_reset_line(AGX_GRESET_ACT_UNCHANGED), "");
    CHECK_STR(agx_guest_reset_line(77), "");
    CHECK_STR(agx_guest_reset_line(AGX_GRESET_ACT_MACHINE_RESET),
              "agx guest reset: SYSTEM_RESET while the guest owns the GPU: resetting the whole machine (never a warm guest restart)\n");
    for (int act = AGX_GRESET_ACT_MACHINE_RESET; act <= AGX_GRESET_ACT_RESET2_REFUSED; act++) {
        const char *l = agx_guest_reset_line(act);
        size_t n = strlen(l);

        CHECK(strncmp(l, "agx guest reset: SYSTEM_", 24) == 0);
        CHECK(n > 24 && l[n - 1] == '\n' && strchr(l, '\n') == l + n - 1); /* one line */
    }
    CHECK(strstr(agx_guest_reset_line(AGX_GRESET_ACT_OFF_PARK), "SYSTEM_OFF") != NULL);
    CHECK(strstr(agx_guest_reset_line(AGX_GRESET_ACT_RESET2_REFUSED), "SYSTEM_RESET2") != NULL);
}
