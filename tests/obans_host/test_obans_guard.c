// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* B6: obans_guard_write at its edges, and against med_guard_write (the mediator's own guard) over a grid, so the two cannot drift apart. */
#include "obans_rig.h"
#include "nvme_med_guard.h"

#define LB 4096u
#define MDTS (1024u * 1024u)

static struct vans_info info(u64 first, u64 last)
{
    struct vans_info i = {.flags = VANS_INFO_WRITE_ENABLED, .lba_bytes = LB, .mdts_bytes = MDTS, .win_first = first, .win_last = last};
    return i;
}

TEST(obans_guard_boundaries)
{
    struct vans_info w = info(1000, 2000);
    CHECK(!obans_guard_write(&w, 999, 1));       /* first - 1 */
    CHECK(obans_guard_write(&w, 1000, 1));       /* first */
    CHECK(obans_guard_write(&w, 2000, 1));       /* last */
    CHECK(!obans_guard_write(&w, 2001, 1));      /* last + 1 */
    CHECK(!obans_guard_write(&w, 1999, 3));      /* runs one block past last */
    CHECK(obans_guard_write(&w, 1999, 2));       /* ends on last */
    CHECK(!obans_guard_write(&w, 999, 2));       /* starts one before first */
    CHECK(!obans_guard_write(&w, 1000, 0));      /* no blocks */
    CHECK(!obans_guard_write(&w, ~0ull, 1));     /* SLBA = 2^64 - 1 */
    CHECK(!obans_guard_write(&w, ~0ull, 2));     /* wraps */
    CHECK(!obans_guard_write(&w, 2000, 0xFFFFFFFFu)); /* NLB + 1 at the top of u32 must not wrap to 0 */
    CHECK(obans_guard_write(&w, 1000, 256));     /* 256 x 4 KiB = 1 MiB */
    CHECK(!obans_guard_write(&w, 1000, 257));    /* above MDTS */
    w = info(0, 0);
    CHECK(!obans_guard_write(&w, 0, 1));         /* no window: disabled */
    w = info(2000, 1000);
    CHECK(!obans_guard_write(&w, 1500, 1));      /* last < first: disabled */
    w = info(1000, 2000);
    w.lba_bytes = 0;
    CHECK(!obans_guard_write(&w, 1000, 1));
    w = info(0, ~0ull);                          /* a window that reaches the top: the end of the disk is the edge */
    CHECK(obans_guard_write(&w, ~0ull - 1, 2));
    CHECK(!obans_guard_write(&w, ~0ull - 1, 3));
}

TEST(obans_guard_agrees_with_the_mediators_guard)
{
    static const u64 pts[] = {0, 1, 255, 256, 999, 1000, 1001, 1999, 2000, 2001, 3000, ~0ull - 1, ~0ull};
    static const u32 ns[] = {0, 1, 2, 3, 255, 256, 257, 1000, 0xFFFFFFFFu};
    static const u32 bytes[] = {512, 4096};
    u32 diff = 0, cases = 0;
    for (u32 b = 0; b < 2; b++) {
        struct vans_info w = info(1000, 2000);
        struct med_window mw = {.first = 1000, .last = 2000, .enabled = true};
        w.lba_bytes = bytes[b];
        for (u32 i = 0; i < sizeof(pts) / sizeof(pts[0]); i++) {
            for (u32 j = 1; j < sizeof(ns) / sizeof(ns[0]); j++) { /* blocks >= 1; the mediator takes the 0-based NLB */
                bool o = obans_guard_write(&w, pts[i], ns[j]);
                bool m = med_guard_write(&mw, 1, pts[i], ns[j] - 1, bytes[b], MDTS);
                diff += o != m;
                cases++;
            }
        }
    }
    CHECK(cases > 100);
    CHECK_EQ(diff, 0);
}

/* the second window (OBLLLOG next to the Windows window): a write is wholly inside one of the two, never across the gap, never with 0/0 */
TEST(obans_guard_second_window)
{
    struct vans_info w = info(1000, 2000);
    CHECK(obans_guard_write2(&w, 5000, 5100, 1000, 1));  /* first window */
    CHECK(obans_guard_write2(&w, 5000, 5100, 5000, 1));  /* second window, first */
    CHECK(obans_guard_write2(&w, 5000, 5100, 5100, 1));  /* second window, last */
    CHECK(obans_guard_write2(&w, 5000, 5100, 5099, 2));  /* ends on last */
    CHECK(!obans_guard_write2(&w, 5000, 5100, 5100, 2)); /* one past the second window */
    CHECK(!obans_guard_write2(&w, 5000, 5100, 4999, 2)); /* starts one before it */
    CHECK(!obans_guard_write2(&w, 5000, 5100, 2001, 1)); /* in the gap */
    CHECK(!obans_guard_write2(&w, 5000, 5100, 2000, 3001)); /* spans the gap into the second window */
    CHECK(!obans_guard_write2(&w, 0, 0, 5000, 1));       /* no second window */
    CHECK(!obans_guard_write2(&w, 5100, 5000, 5050, 1)); /* last < first: disabled */
    CHECK(!obans_guard_write2(&w, 5000, 5100, 5000, 0));
    CHECK(!obans_guard_write2(&w, 5000, 5100, ~0ull, 2));
    w = info(0, 0);                                      /* no first window: the second one alone */
    CHECK(obans_guard_write2(&w, 5000, 5100, 5000, 1));
    CHECK(!obans_guard_write2(&w, 5000, 5100, 4000, 1));
}

/* the write path opens only on the EL2 info page: without VANS_INFO_WRITE_ENABLED no window of either kind admits a write, whatever the window fields hold;
 * the window bounds are the page's own fields, nothing in the driver supplies one */
TEST(obans_guard_needs_the_write_flag_of_the_info_page)
{
    struct vans_info w = info(1000, 2000);

    CHECK(obans_guard_write(&w, 1000, 1));
    CHECK(obans_guard_write2(&w, 5000, 5100, 5000, 1));
    w.flags = 0;
    CHECK(!obans_guard_write(&w, 1000, 1));
    CHECK(!obans_guard_write(&w, 1500, 4));
    CHECK(!obans_guard_write2(&w, 5000, 5100, 1000, 1));
    CHECK(!obans_guard_write2(&w, 5000, 5100, 5000, 1));
    w.flags = VANS_INFO_GPT_FORWARD | VANS_INFO_REHEARSAL; /* other flags do not open the write path */
    CHECK(!obans_guard_write(&w, 1000, 1));
    CHECK(!obans_guard_write2(&w, 5000, 5100, 5000, 1));
    w.flags = VANS_INFO_WRITE_ENABLED | VANS_INFO_REHEARSAL;
    CHECK(obans_guard_write(&w, 1000, 1));
    /* the flag with no window opens nothing */
    w = info(0, 0);
    CHECK(!obans_guard_write(&w, 0, 1));
    CHECK(!obans_guard_write2(&w, 0, 0, 0, 1));
    w = info(1000, 2000);
    w.win_first = 3000; /* the page changes: the next decision follows it, the driver keeps no copy */
    w.win_last = 3100;
    CHECK(!obans_guard_write(&w, 1000, 1));
    CHECK(obans_guard_write(&w, 3050, 1));
}
