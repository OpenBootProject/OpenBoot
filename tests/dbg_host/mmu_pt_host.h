// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* What mmu_pt.c takes from the firmware's utils.h, malloc.h and string.h, on the host (the tables are built from host memory, the
 * virtual and physical addresses in them are plain numbers). */
#ifndef MMU_PT_HOST_H
#define MMU_PT_HOST_H

#include <assert.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include "types.h"

extern bool mmu_host_16k;
extern u64 mmu_host_image_base;

#define MMU_IMAGE_BASE mmu_host_image_base

#define ALIGN_UP(x, a)   (((x) + ((a) - 1)) & ~((a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1))
#define min(a, b)        (((a) < (b)) ? (a) : (b))

static inline bool is_16k(void)
{
    return mmu_host_16k;
}

static inline size_t get_page_size(void)
{
    return is_16k() ? 16384 : 4096;
}

static inline void memset64(void *dst, u64 value, size_t size)
{
    u64 *p = dst;

    for (size_t i = 0; i < size / 8; i++)
        p[i] = value;
}

#endif
