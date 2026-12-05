// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* _DSD integer lookup of win/network/obbt-n1/core on a buffer laid out as acpiioct.h's ACPI_EVAL_OUTPUT_BUFFER. */
#include <string.h>
#include "dbg_test.h"
#include "obbt_core.h"

static unsigned H = 4; /* argument header: 4 (V1) or 8 (V2) */

static u8 *arg(u8 *p, unsigned type, const void *data, unsigned dl)
{
    memset(p, 0, H);
    p[0] = (u8)type;
    if (H == 4) {
        p[2] = (u8)dl; p[3] = (u8)(dl >> 8);
    } else {
        p[4] = (u8)dl; p[5] = (u8)(dl >> 8);
    }
    memset(p + H, 0, dl < 4 ? 4 : dl);
    if (data)
        memcpy(p + H, data, dl);
    return p + H + (dl < 4 ? 4 : dl);
}

/* Package(UUID, Package(Package("apple,dma-offset", int), Package("apple,bd-address", int))) as ACPI.sys returns it */
static u32 build(u8 *b, unsigned intw)
{
    u8 uuid[16] = {0x14, 0xd8, 0xff, 0xda};
    u64 off = 0x10000000000ull, bd = 0x881e1cdbc7c0ull;
    u8 inner1[80], inner2[80], props[200], *q;
    u32 n1, n2, np;

    q = arg(inner1, 1, "apple,dma-offset", 17);
    q = arg(q, 0, &off, intw);
    n1 = (u32)(q - inner1);
    q = arg(inner2, 1, "apple,bd-address", 17);
    q = arg(q, 0, &bd, intw);
    n2 = (u32)(q - inner2);
    q = arg(props, 3, inner1, n1);
    q = arg(q, 3, inner2, n2);
    np = (u32)(q - props);
    memset(b, 0, 512);
    b[0] = 'A'; b[1] = 'e'; b[2] = 'o'; b[3] = H == 4 ? 'B' : 'K';
    b[8] = 2;
    q = arg(b + 12, 2, uuid, 16);
    q = arg(q, 3, props, np);
    b[4] = (u8)(q - b);
    b[5] = (u8)((q - b) >> 8);
    return (u32)(q - b);
}

TEST(dsd_integers_found)
{
    u8 b[512];
    u64 v = 0;
    u32 w = 0, n;

    H = 4;
    n = build(b, 8);

    CHECK_EQ(obbt_dsd_int(b, n, "apple,dma-offset", &v, &w), 0);
    CHECK_EQ(v, 0x10000000000ull);
    CHECK_EQ(w, 8);
    CHECK_EQ(obbt_dsd_int(b, n, "apple,bd-address", &v, &w), 0);
    CHECK_EQ(v, 0x881e1cdbc7c0ull);
    CHECK_EQ(obbt_dsd_int(b, n, "apple,missing", &v, &w), -1);
    CHECK_EQ(obbt_dsd_int(b, n, "apple,dma", &v, &w), -1);
    n = build(b, 4);
    CHECK_EQ(obbt_dsd_int(b, n, "apple,bd-address", &v, &w), 0);
    CHECK_EQ(w, 4);
    CHECK_EQ(v, 0xdbc7c0ull | 0x1cull << 24);
}

TEST(dsd_v2_carries_64_bits)
{
    u8 b[512];
    u64 v = 0;
    u32 w = 0, n;

    H = 8;
    n = build(b, 8);
    CHECK_EQ(obbt_dsd_int(b, n, "apple,dma-offset", &v, &w), 0);
    CHECK_EQ(v, 0x10000000000ull);
    CHECK_EQ(w, 8);
    CHECK_EQ(obbt_dsd_int(b, n, "apple,bd-address", &v, &w), 0);
    CHECK_EQ(v, 0x881e1cdbc7c0ull);
    b[3] = 'B'; /* a V2 buffer read as V1 finds nothing sane */
    CHECK_EQ(obbt_dsd_int(b, n, "apple,bd-address", &v, &w), -1);
    H = 4;
}

TEST(dsd_bad_buffers)
{
    u8 b[512];
    u64 v;
    u32 w, n;

    H = 4;
    n = build(b, 8);

    CHECK_EQ(obbt_dsd_int(b, 11, "apple,dma-offset", &v, &w), -1);
    b[0] = 'X';
    CHECK_EQ(obbt_dsd_int(b, n, "apple,dma-offset", &v, &w), -1);
    n = build(b, 8);
    CHECK_EQ(obbt_dsd_int(b, 60, "apple,bd-address", &v, &w), -1); /* truncated */
}
