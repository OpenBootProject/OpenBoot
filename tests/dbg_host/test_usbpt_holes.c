// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usbpt_holes.c: the hole list of the identity DART table and the launch check, over 's builder and walker. */
#include "dbg_test.h"
#include "usbpt_holes.h"
#include <stdlib.h>
#include <string.h>

#define WB 0x10110000000ULL
#define WS 0x600000000ULL /* 24 GiB */
#define PA0 0x8000000000ULL
#define PG USBPT_DART_PAGE

TEST(hole_round_outward)
{
    struct usbpt_range o = {WB + 0x1230, 0x100}, out[4];

    CHECK(usbpt_holes_build(&o, 1, WB, WS, out, 4) == 1);
    CHECK(out[0].base == WB && out[0].size == PG);
}

TEST(hole_clip_to_window)
{
    struct usbpt_range o[3] = {{WB - 0x8000, 0x10000}, {WB + WS - 0x4000, 0x10000}, {WB + WS + 0x100000, 0x1000}}, out[4];

    CHECK(usbpt_holes_build(o, 3, WB, WS, out, 4) == 2);
    CHECK(out[0].base == WB && out[0].size == 0x8000);
    CHECK(out[1].base == WB + WS - 0x4000 && out[1].size == 0x4000);
    struct usbpt_range far = {WB - 0x100000, 0x1000};
    CHECK(usbpt_holes_build(&far, 1, WB, WS, out, 4) == 0);
}

TEST(hole_merge)
{
    struct usbpt_range o[4] = {{WB + 0x20000, 0x4000}, {WB + 0x4000, 0x4000}, {WB + 0x8000, 0x4000}, {WB + 0x5000, 0x1000}}, out[4];

    CHECK(usbpt_holes_build(o, 4, WB, WS, out, 4) == 2);
    CHECK(out[0].base == WB + 0x4000 && out[0].size == 0x8000);
    CHECK(out[1].base == WB + 0x20000 && out[1].size == 0x4000);
}

TEST(hole_overflow)
{
    struct usbpt_range o[33], out[USBPT_HOLES_MAX];

    for (u32 i = 0; i < 33; i++) {
        o[i].base = WB + (u64)i * 0x100000;
        o[i].size = 0x4000;
    }
    CHECK(usbpt_holes_build(o, 33, WB, WS, out, USBPT_HOLES_MAX) == -1);
    CHECK(usbpt_holes_build(o, 32, WB, WS, out, USBPT_HOLES_MAX) == 32);
}

/* the fixture of ruling 3: the image, the heap, the stage-2 pool, the vCPU block, the table pages, the debug and lifeline regions, el2_state,
 * a vANS page and an input-ring page, all inside the 24 GiB window */
static const struct usbpt_range own[] = {
    {WB + 0x00100000, 0x00900000}, /* the image */
    {WB + 0x01000000, 0x03000000}, /* the heap */
    {WB + 0x04400000, 0x00080000}, /* the stage-2 pool */
    {WB + 0x04500000, 0x00140000}, /* the vCPU block */
    {WB + 0x05000000, 0x014a0000}, /* the table pages */
    {WB + 0x07000000, 0x00800000}, /* the debug region */
    {WB + 0x07800000, 0x00040000}, /* the lifeline region */
    {WB + 0x07900123, 0x00000400}, /* el2_state */
    {WB + 0x07a00000, 0x00004000}, /* a vANS page */
    {WB + 0x07b00080, 0x00001000}, /* an input-ring page */
};
#define NOWN (sizeof own / sizeof own[0])

static void *build(const struct usbpt_range *o, u32 n, struct usbpt_dart_plan *p)
{
    struct usbpt_range h[USBPT_HOLES_MAX];
    int nh = usbpt_holes_build(o, n, WB, WS, h, USBPT_HOLES_MAX);

    CHECK(nh >= 0);
    CHECK(usbpt_dart_plan(WB, WS, h, (u32)nh, p) == 0);
    void *buf = aligned_alloc(PG, p->bytes);
    CHECK(usbpt_dart_build(p, h, (u32)nh, buf, p->bytes, PA0) == 0);
    return buf;
}

TEST(holes_cover_every_owned_range)
{
    struct usbpt_dart_plan p;
    void *buf = build(own, NOWN, &p);
    u64 pa;

    for (u32 i = 0; i < NOWN; i++) {
        for (u64 a = own[i].base & ~(PG - 1); a < own[i].base + own[i].size; a += PG)
            CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, a, &pa));
    }
    /* the page before and after each merged hole is mapped */
    struct usbpt_range h[USBPT_HOLES_MAX];
    int nh = usbpt_holes_build(own, NOWN, WB, WS, h, USBPT_HOLES_MAX);
    for (int i = 0; i < nh; i++) {
        CHECK(usbpt_dart_walk(buf, p.bytes, PA0, h[i].base - PG, &pa) || h[i].base == WB);
        CHECK(usbpt_dart_walk(buf, p.bytes, PA0, h[i].base + h[i].size, &pa));
    }
    u32 which = 99;
    struct usbpt_range s2h = {WB + 0x05000000, 0x014a0000};
    CHECK(usbpt_holes_check(buf, p.bytes, PA0, WB, WS, own, NOWN, &s2h, 1, &which) == 0);
    free(buf);
}

TEST(launch_check_refuses_owned_mapped)
{
    struct usbpt_dart_plan p;
    struct usbpt_range partial[NOWN - 1];
    u32 which = 99;

    /* the table is built without the debug region (index 5) */
    for (u32 i = 0, k = 0; i < NOWN; i++)
        if (i != 5)
            partial[k++] = own[i];
    void *buf = build(partial, NOWN - 1, &p);
    CHECK(usbpt_holes_check(buf, p.bytes, PA0, WB, WS, own, NOWN, NULL, 0, &which) == USBPT_HOLES_E_OVERLAP);
    CHECK(which == 5);
    /* a hidden range the table maps is refused too, and named after the owned list */
    struct usbpt_range s2h = {WB + 0x0a000000, 0x4000};
    CHECK(usbpt_holes_check(buf, p.bytes, PA0, WB, WS, partial, NOWN - 1, &s2h, 1, &which) == USBPT_HOLES_E_OVERLAP);
    CHECK(which == NOWN - 1);
    free(buf);
}
