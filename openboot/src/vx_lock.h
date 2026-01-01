/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The virtual xHCI's lock: one word, __atomic builtins only (the host tests build it too). Order with the vGIC's lock:
 * vx_lock first, vgic_lock second, never the other way round. */

#ifndef VX_LOCK_H
#define VX_LOCK_H

#include "types.h"

static inline bool vx_trylock(u32 *l)
{
    u32 expected = 0;

    return __atomic_compare_exchange_n(l, &expected, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static inline void vx_lock(u32 *l)
{
    while (!vx_trylock(l)) {
#if defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#endif
    }
}

static inline void vx_unlock(u32 *l)
{
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

#endif
