// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* el2_nvme_reh.c: the rehearsal reservation and the text ring. The unit is built into this file (utils.h replaced by a printf stub); the window is a
 * heap block, so the overlay, gather buffer and ring really exist at the reserved addresses. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"

#define UTILS_H
#define printf(...) fake_printf(__VA_ARGS__)
static int fake_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int fake_printf(const char *fmt, ...) { (void)fmt; return 0; }

#include "../../openboot/src/el2_nvme_reh.c"

#define MiB (1ull << 20)
#define WIN_BYTES (UEFI_WINDOW_MIN + 64 * MiB)

TEST(el2_nvme_reh_reserve_and_ring)
{
    u8 *mem = aligned_alloc(2 * MiB, WIN_BYTES);
    u64 base = (u64)(uintptr_t)mem, size = WIN_BYTES, rb, rs;
    struct nvme_med_cfg c = {0};
    struct nvme_reh_snap s;
    char line[160];
    u32 want = 0;

    CHECK(mem != NULL);
    /* a window with no room above UEFI_WINDOW_MIN refuses and reserves nothing */
    u64 small = UEFI_WINDOW_MIN;
    CHECK_EQ(el2_nvme_reh_reserve(base, &small), -1);
    CHECK(!el2_nvme_reh_range(&rb, &rs));

    CHECK_EQ(el2_nvme_reh_reserve(base, &size), 0);
    CHECK(el2_nvme_reh_range(&rb, &rs));
    CHECK_EQ(rb & (2 * MiB - 1), 0);
    CHECK_EQ(rb + rs, base + WIN_BYTES);
    CHECK_EQ(size, rb - base);
    CHECK(rs >= med_reh_mem_bytes(EL2_NVME_REH_CAP_PAGES) + EL2_NVME_REH_GATHER_BYTES + EL2_NVME_REH_RING_BYTES);
    /* a second prepare with the same window gives the same cut */
    size = WIN_BYTES;
    CHECK_EQ(el2_nvme_reh_reserve(base, &size), 0);
    CHECK_EQ(size, rb - base);

    CHECK(el2_nvme_reh_arm(&c));
    memset(line, 'x', 159);
    line[159] = 0;
    while (g_ring_used + 160 <= EL2_NVME_REH_RING_BYTES) {
        el2_nvme_reh_log(line);
        want++;
    }
    el2_nvme_reh_log(line); /* the ring is full: dropped, not wrapped */
    el2_nvme_reh_snap(&s);
    CHECK(s.armed);
    CHECK_EQ(s.lines, want);
    CHECK_EQ(s.dropped, 1);
    CHECK_EQ(s.ring_used, (u64)want * 160);
    CHECK(s.ring_used <= EL2_NVME_REH_RING_BYTES);
    CHECK_EQ(g_ring[159], '\n');
    CHECK_EQ(g_ring[0], 'x');
    free(mem);
}
