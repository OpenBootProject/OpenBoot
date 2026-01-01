/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "lifeline_ring.h"

#ifdef DBG_HOST
#define LL_SYNC(op) __asm__ volatile("" ::: "memory")
#else
#include "utils.h"
#define LL_SYNC(op) sysop(op)
#endif
#ifdef DBG_HOST
int debug_printf(const char *fmt, ...);
#define printf(...) debug_printf(__VA_ARGS__)
#endif

void lifeline_ring_init(lifeline_log_t *h)
{
    u64 gen = 1;

    /* Detach first: any console output while we reset must not be logged
     * into the region we are about to clear. */
    h->magic = 0;
    LL_SYNC("dmb sy");

    if (h->size == LIFELINE_LOG_SIZE && h->generation)
        gen = h->generation + 1;

    for (u64 i = 0; i < LIFELINE_LOG_SIZE / 8; i++)
        ((volatile u64 *)h)[i] = 0;
    h->magic = LIFELINE_LOG_MAGIC;
    h->size = LIFELINE_LOG_SIZE;
    h->generation = gen;
    LL_SYNC("dsb sy");
}

bool lifeline_ring_dump_previous(lifeline_log_t *h, void (*emit)(const void *buf, size_t len))
{
    if (h->magic != LIFELINE_LOG_MAGIC || h->size != LIFELINE_LOG_SIZE)
        return false;

    u64 written = h->write_off;
    u64 gen = h->generation;
    if (!written)
        return false;

    /* Detach: stop logging before we emit the old log to the console. */
    h->magic = 0;
    LL_SYNC("dmb sy");

    u64 show = written < LIFELINE_LOG_DATA ? written : LIFELINE_LOG_DATA;
    u64 start = written - show; /* ring tail, continuous since show <= DATA */

    printf("lifeline: previous boot (gen %lu) left %lu bytes:\n", gen, written);
    printf("--- begin previous log tail ---\n");
    for (u64 i = 0; i < show; i++) {
        char c = h->data[(start + i) % LIFELINE_LOG_DATA];
        emit(&c, 1);
    }
    if (h->data[(start + show - 1) % LIFELINE_LOG_DATA] != '\n')
        emit("\n", 1);
    printf("--- end previous log tail ---\n");

    /* Re-attach, empty, next generation. */
    h->write_off = 0;
    h->generation = gen + 1;
    h->magic = LIFELINE_LOG_MAGIC;
    LL_SYNC("dsb sy");
    return true;
}

void lifeline_ring_boot(lifeline_log_t *h, void (*emit)(const void *buf, size_t len))
{
    lifeline_ring_dump_previous(h, emit);
    lifeline_ring_init(h);
}
