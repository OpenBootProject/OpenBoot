// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obmedia.c: the plan of the RAM media reservation. Chunk sizes and the two LUN caps are checked, the chunk list stops at the first gap,
 * the reservation sits at the top of the window 2 MiB aligned, and the guest keeps at least 4 GiB of the window. */
#include "dbg_test.h"
#include "obmedia.h"

#define GiB (1ull << 30)
#define MiB (1ull << 20)
#define WIN_BASE (4 * GiB)
#define WIN_SIZE (16 * GiB)

struct fx {
    bool present[OBM_MAX_CHUNKS + 8];
    u64 bytes[OBM_MAX_CHUNKS + 8];
    u32 calls;
};

static bool exists(void *ctx, u32 i, u64 *bytes)
{
    struct fx *f = ctx;
    f->calls++;
    if (i >= OBM_MAX_CHUNKS + 8 || !f->present[i])
        return false;
    *bytes = f->bytes[i];
    return true;
}

static void put(struct fx *f, u32 i, u64 bytes)
{
    f->present[i] = true;
    f->bytes[i] = bytes;
}

TEST(obm_plan_three_chunks)
{
    struct fx f = {0};
    struct obm_plan p;

    put(&f, 0, 2 * GiB);
    put(&f, 1, 2 * GiB);
    put(&f, 2, 1 * GiB);
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE, &p), 0);
    CHECK_EQ(p.n_chunks, 3);
    CHECK_EQ(p.lun0_bytes, 5 * GiB);
    CHECK_EQ(p.lun1_bytes, 16 * MiB);
    CHECK_EQ(p.size, 5 * GiB + 16 * MiB);
    CHECK_EQ(p.base, WIN_BASE + WIN_SIZE - p.size);
    CHECK_EQ(p.base & (2 * MiB - 1), 0);
    /* a driver image that is not a whole number of 2 MiB blocks rounds the reservation up, the base stays aligned */
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB + 512, WIN_BASE, WIN_SIZE, &p), 0);
    CHECK_EQ(p.lun1_bytes, 16 * MiB + 512);
    CHECK_EQ(p.size, 5 * GiB + 18 * MiB);
    CHECK_EQ(p.base, WIN_BASE + WIN_SIZE - p.size);
    /* a window top that is not 2 MiB aligned: the reservation ends at the aligned top below it */
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE + 0x1000, &p), 0);
    CHECK_EQ(p.base & (2 * MiB - 1), 0);
    CHECK(p.base + p.size <= WIN_BASE + WIN_SIZE + 0x1000);
    CHECK(p.base + p.size > WIN_BASE + WIN_SIZE + 0x1000 - 2 * MiB);
}

TEST(obm_stops_at_gap)
{
    struct fx f = {0};
    struct obm_plan p;

    put(&f, 0, 1 * GiB);
    put(&f, 1, 1 * GiB);
    put(&f, 3, 1 * GiB);
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE, &p), 0);
    CHECK_EQ(p.n_chunks, 2);
    CHECK_EQ(p.lun0_bytes, 2 * GiB);
}

TEST(obm_refuses_chunk_4g)
{
    static const u64 bad[] = {0, 4 * GiB, 5 * GiB, 1 * GiB + 1, 1 * GiB + 511};
    struct obm_plan p;

    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        struct fx f = {0};

        put(&f, 0, 1 * GiB);
        put(&f, 1, bad[i]);
        CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE, &p), OBM_E_CHUNK_SIZE);
    }
    CHECK_STR(obm_reason(OBM_E_CHUNK_SIZE), "chunk-size");
    {
        struct fx f = {0};

        put(&f, 0, 4 * GiB - 512); /* the largest chunk there is */
        CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE, &p), 0);
    }
}

TEST(obm_refuses_lun0_cap)
{
    struct obm_plan p;
    struct fx f = {0};

    for (u32 i = 0; i < 4; i++)
        put(&f, i, 2 * GiB);
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE, &p), 0); /* exactly 8 GiB */
    CHECK_EQ(p.lun0_bytes, OBM_LUN0_CAP);
    put(&f, 4, 512);
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE, &p), OBM_E_LUN0_CAP);
    CHECK_STR(obm_reason(OBM_E_LUN0_CAP), "lun0-cap");
}

TEST(obm_refuses_lun1_cap)
{
    struct obm_plan p;
    struct fx f = {0};

    put(&f, 0, 1 * GiB);
    CHECK_EQ(obm_plan_make(exists, &f, OBM_LUN1_CAP, WIN_BASE, WIN_SIZE, &p), 0);
    CHECK_EQ(obm_plan_make(exists, &f, OBM_LUN1_CAP + 512, WIN_BASE, WIN_SIZE, &p), OBM_E_LUN1_CAP);
    CHECK_STR(obm_reason(OBM_E_LUN1_CAP), "lun1-cap");
}

TEST(obm_refuses_no_room)
{
    struct obm_plan p;
    struct fx f = {0};
    u64 size = 1 * GiB + 16 * MiB;

    put(&f, 0, 1 * GiB);
    /* the window minus the plan is exactly 4 GiB: allowed; one block less: refused */
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, 4 * GiB + size, &p), 0);
    CHECK_EQ(p.base - WIN_BASE, 4 * GiB);
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, 4 * GiB + size - 2 * MiB, &p), OBM_E_NO_ROOM);
    /* a window smaller than the plan does not wrap */
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, 1 * GiB, &p), OBM_E_NO_ROOM);
    CHECK_STR(obm_reason(OBM_E_NO_ROOM), "no-room");
}

TEST(obm_no_driver)
{
    struct obm_plan p;
    struct fx f = {0};

    put(&f, 0, 1 * GiB);
    CHECK_EQ(obm_plan_make(exists, &f, 0, WIN_BASE, WIN_SIZE, &p), OBM_E_NO_DRIVER);
    CHECK_STR(obm_reason(OBM_E_NO_DRIVER), "no-driver");
}

TEST(obm_refuses_too_many)
{
    struct obm_plan p;
    struct fx f = {0};

    for (u32 i = 0; i < OBM_MAX_CHUNKS; i++)
        put(&f, i, 512);
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE, &p), 0);
    CHECK_EQ(p.n_chunks, OBM_MAX_CHUNKS);
    put(&f, OBM_MAX_CHUNKS, 512);
    CHECK_EQ(obm_plan_make(exists, &f, 16 * MiB, WIN_BASE, WIN_SIZE, &p), OBM_E_TOO_MANY);
    CHECK_STR(obm_reason(OBM_E_TOO_MANY), "too-many");
}
