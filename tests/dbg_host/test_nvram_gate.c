// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvram_gate.h: one writer at a time, a second one is refused and never waits (I2 of the final review). */
#include <pthread.h>
#include <unistd.h>
#include "dbg_test.h"
#include "nvram_gate.h"

static u32 busy;
static u32 inside, max_inside, entered, refused;

static void *writer(void *arg)
{
    (void)arg;
    for (int i = 0; i < 2000; i++) {
        if (!nvram_gate_enter(&busy)) {
            __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
            continue;
        }
        u32 n = __atomic_add_fetch(&inside, 1, __ATOMIC_RELAXED);
        if (n > __atomic_load_n(&max_inside, __ATOMIC_RELAXED))
            __atomic_store_n(&max_inside, n, __ATOMIC_RELAXED);
        __atomic_add_fetch(&entered, 1, __ATOMIC_RELAXED);
        usleep(1); /* the erase and program of a bank take seconds: a window for the others */
        __atomic_sub_fetch(&inside, 1, __ATOMIC_RELAXED);
        nvram_gate_leave(&busy);
    }
    return NULL;
}

TEST(second_writer_is_refused_not_waited) {
    CHECK(nvram_gate_enter(&busy));
    CHECK(!nvram_gate_enter(&busy)); /* returns at once, with no spin */
    nvram_gate_leave(&busy);
    CHECK(nvram_gate_enter(&busy)); /* free again after the leave */
    nvram_gate_leave(&busy);
}

TEST(never_two_writers_across_threads) {
    pthread_t t[8];

    for (int i = 0; i < 8; i++)
        pthread_create(&t[i], NULL, writer, NULL);
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], NULL);
    CHECK_EQ(max_inside, 1);
    CHECK(entered > 0);
    CHECK(refused > 0); /* the race did happen: somebody was turned away */
    CHECK_EQ(inside, 0);
}
