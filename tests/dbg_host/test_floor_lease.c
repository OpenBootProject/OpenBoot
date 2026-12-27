// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* floor_lease.c: the dead-man of the GPU clock floor. The rules under test: EL2 writes nothing but 0, to nothing but the registered word, and only to end a held
 * lease or to clear a floor that stands without one; a floor is never confirmed without a fresh, cool GPU reading and a NORMAL guard. */
#include "dbg_test.h"
#include "floor_lease.h"
#include <stdlib.h>
#include <string.h>

#define POOL 0x10a00000000ULL
#define LEN 0x1000000ULL
#define WORD (POOL + 0x40ec)
static struct floor_lease L;
static struct fl_env E;
static u32 MEM;
static u32 NLOAD, NZERO, NBAD;

static u32 load(u64 a)
{
    NLOAD++;
    NBAD += a < POOL || a + 4 > POOL + LEN || (a & 3);
    return MEM;
}
static void zero(u64 a)
{
    NZERO++;
    NBAD += !L.addr || a != L.addr || (L.state != FL_ST_HELD && !MEM); /* only the registered word, only to end a lease or a floor without one */
    MEM = 0;
}
static const struct fl_mem M = {load, zero};

static u64 call(u64 now, u64 op, u64 a, u64 b)
{
    return fl_call(&L, &M, &E, now, op, a, b);
}

static void rig(void)
{
    fl_init(&L, POOL, LEN);
    E = (struct fl_env){.gpu_fresh = true, .gpu_mc = 60000, .guard_normal = true};
    MEM = NLOAD = NZERO = NBAD = 0;
}

static void held(u64 now)
{
    rig();
    CHECK_EQ(call(now, FL_OP_REGISTER, WORD, 100), FL_OK);
    CHECK_EQ(call(now, FL_OP_RENEW, 0, 0), FL_OK);
    MEM = 1300; /* the driver raises */
}

TEST(nobody_registers_nothing_happens)
{
    rig();
    CHECK_EQ(call(1, FL_OP_PROBE, 0, 0), FL_VERSION);
    CHECK_EQ(call(1, FL_OP_RENEW, 0, 0), FL_E_NOREG);
    CHECK_EQ(call(1, FL_OP_RELEASE, 0, 0), FL_E_NOREG);
    CHECK_EQ(call(1, FL_OP_UNREGISTER, 0, 0), FL_OK);
    E.gpu_fresh = false;
    for (u64 t = 0; t < 100000; t += 100)
        CHECK(!fl_check(&L, &M, &E, t));
    CHECK(!fl_park(&L, &M));
    CHECK_EQ(NLOAD + NZERO, 0u);
    CHECK_EQ(L.state, FL_ST_NONE);
}

TEST(only_an_aligned_word_of_the_drivers_pool_is_taken)
{
    static const u64 bad[] = {0, 4, POOL - 4, POOL + LEN, POOL + LEN - 2, POOL + 1, POOL + 2, WORD + 3, ~0ULL, ~3ULL, 0x210e00000ULL, POOL + (1ULL << 63)};

    rig();
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK_EQ(call(1, FL_OP_REGISTER, bad[i], 100), FL_E_ADDR);
    CHECK_EQ(NLOAD, 0u); /* a refused address is not even read */
    CHECK_EQ(L.addr, 0u);
    CHECK_EQ(call(1, FL_OP_REGISTER, POOL + LEN - 4, 100), FL_OK); /* a refusal costs no token */
    fl_init(&L, 0, 0); /* an image without the pool */
    CHECK_EQ(call(1, FL_OP_REGISTER, WORD, 100), FL_E_ADDR);
    CHECK_EQ(call(1, FL_OP_REGISTER, 0, 100), FL_E_ADDR);
    fl_init(&L, ~0ULL - 15, 16); /* a range at the end of the address space does not wrap */
    CHECK_EQ(call(1, FL_OP_REGISTER, 0, 100), FL_E_ADDR);
}

TEST(one_registration_per_driver_start)
{
    rig();
    CHECK_EQ(call(1, FL_OP_REGISTER, WORD, 0), FL_E_TOKEN);
    CHECK_EQ(call(1, FL_OP_REGISTER, WORD, 100), FL_OK);
    CHECK_EQ(call(2, FL_OP_REGISTER, WORD, 100), FL_E_AGAIN);
    CHECK_EQ(call(2, FL_OP_REGISTER, WORD + 4, 101), FL_E_AGAIN); /* not even with a new token while one stands */
    CHECK_EQ(L.addr, WORD);
    CHECK_EQ(call(3, FL_OP_UNREGISTER, 0, 0), FL_OK);
    CHECK_EQ(L.state, FL_ST_NONE);
    CHECK_EQ(call(4, FL_OP_REGISTER, WORD, 100), FL_E_TOKEN); /* the same start again */
    CHECK_EQ(call(4, FL_OP_REGISTER, WORD + 4, 101), FL_OK);  /* the next one */
    CHECK_EQ(L.addr, WORD + 4);
    CHECK_EQ(NZERO, 0u);
}

TEST(a_word_that_is_not_zero_is_not_a_floor_word_at_rest)
{
    rig();
    MEM = 1300;
    CHECK_EQ(call(1, FL_OP_REGISTER, WORD, 100), FL_E_NOTZERO);
    CHECK_EQ(L.addr, 0u);
    MEM = 0;
    CHECK_EQ(call(1, FL_OP_REGISTER, WORD, 100), FL_OK);
}

TEST(a_renewed_lease_stays_and_a_forgotten_one_is_cleared_once)
{
    held(1000);
    for (u64 t = 1000; t <= 60000; t += 100) {
        if (t % 1000 == 0)
            CHECK_EQ(call(t, FL_OP_RENEW, 0, 0), FL_OK);
        CHECK(!fl_check(&L, &M, &E, t));
    }
    CHECK_EQ(MEM, 1300u);
    CHECK_EQ(NZERO, 0u);
    /* Windows freezes: the last renewal was at 60000 */
    CHECK(!fl_check(&L, &M, &E, 60000 + FL_LEASE_MS - 1));
    CHECK(fl_check(&L, &M, &E, 60000 + FL_LEASE_MS));
    CHECK_EQ(MEM, 0u);
    CHECK_EQ(L.state, FL_ST_CLEARED);
    CHECK_EQ(L.why, FL_E_EXPIRED);
    for (u64 t = 62100; t < 90000; t += 100)
        CHECK(!fl_check(&L, &M, &E, t)); /* once: the word is 0 and stays alone */
    CHECK(!fl_park(&L, &M));
    CHECK_EQ(NZERO, 1u);
    CHECK_EQ(L.stray, 0u);
    CHECK_EQ(NBAD, 0u);
}

TEST(heat_a_missing_reading_and_the_guard_end_a_lease_at_once)
{
    static const struct { struct fl_env e; u32 why; } c[] = {
        {{true, FL_GPU_MAX_MC + 1, true}, FL_E_HOT},
        {{false, 60000, true}, FL_E_NOTEMP},
        {{false, 0, false}, FL_E_NOTEMP},
        {{true, 60000, false}, FL_E_GUARD},
    };

    for (u32 i = 0; i < 4; i++) {
        held(1000);
        E.gpu_mc = FL_GPU_MAX_MC; /* exactly the limit still stands */
        CHECK(!fl_check(&L, &M, &E, 1100));
        E = c[i].e;
        CHECK(fl_check(&L, &M, &E, 1200));
        CHECK_EQ(MEM, 0u);
        CHECK_EQ(L.why, c[i].why);
        CHECK_EQ(call(1300, FL_OP_RENEW, 0, 0), c[i].why); /* and it is not given again while the reason lasts */
        CHECK_EQ(L.state, FL_ST_CLEARED);
        E = (struct fl_env){true, 60000, true};
        CHECK_EQ(call(1400, FL_OP_RENEW, 0, 0), FL_OK); /* the next good renew starts again, nothing has to be reset */
        CHECK_EQ(L.state, FL_ST_HELD);
        CHECK_EQ(NZERO, 1u);
        CHECK_EQ(NBAD, 0u);
    }
}

TEST(a_refused_renew_ends_the_lease_that_was_held)
{
    held(1000);
    E.gpu_mc = 90000;
    CHECK_EQ(call(1500, FL_OP_RENEW, 0, 0), FL_E_HOT);
    CHECK_EQ(MEM, 0u);
    CHECK_EQ(NZERO, 1u);
    held(1000);
    CHECK_EQ(call(1000 + FL_LEASE_MS, FL_OP_RENEW, 0, 0), FL_OK); /* late, but nobody cleared it yet and all is well */
    CHECK_EQ(NZERO, 0u);
}

TEST(release_leaves_the_word_alone_and_the_registration_in_place)
{
    held(1000);
    MEM = 0; /* the driver wrote it */
    CHECK_EQ(call(1100, FL_OP_RELEASE, 0, 0), FL_OK);
    CHECK_EQ(L.state, FL_ST_IDLE);
    CHECK_EQ(call(1100, FL_OP_RELEASE, 0, 0), FL_OK);
    CHECK(!fl_check(&L, &M, &E, 99999));
    CHECK_EQ(NZERO, 0u);
    CHECK_EQ(call(100000, FL_OP_RENEW, 0, 0), FL_OK);
}

TEST(a_floor_without_a_lease_is_cleared_at_the_next_check)
{
    held(1000);
    CHECK(fl_check(&L, &M, &E, 3000)); /* the driver's thread was held up between its renewal and its write ... */
    MEM = 1300;                        /* ... writes now, and stops again */
    CHECK(fl_check(&L, &M, &E, 3100));
    CHECK_EQ(MEM, 0u);
    CHECK_EQ(L.state, FL_ST_CLEARED);
    CHECK_EQ(L.why, FL_E_STRAY);
    CHECK_EQ(L.stray, 1u);
    CHECK_EQ(L.cleared, 1u); /* counted apart from the ended leases */
    CHECK(!fl_check(&L, &M, &E, 3200));
    CHECK_EQ(call(3300, FL_OP_RENEW, 0, 0), FL_OK); /* nothing has to be reset */
    MEM = 1300;
    CHECK(!fl_check(&L, &M, &E, 3400));
    CHECK_EQ(MEM, 1300u);
    CHECK_EQ(call(3500, FL_OP_RELEASE, 0, 0), FL_OK); /* a release that forgot the 0 */
    CHECK(fl_check(&L, &M, &E, 3600));
    CHECK_EQ(MEM, 0u);
    CHECK_EQ(L.stray, 2u);
    MEM = 5; /* before the first lease of a registration as well, and whatever the reading and the guard say */
    L.state = FL_ST_IDLE;
    E = (struct fl_env){0};
    CHECK(fl_check(&L, &M, &E, 3700));
    CHECK_EQ(MEM, 0u);
    MEM = 7;
    CHECK_EQ(call(3800, FL_OP_UNREGISTER, 0, 0), FL_OK);
    CHECK_EQ(MEM, 0u);
    MEM = 9; /* no registration: the word is nobody's */
    CHECK(!fl_check(&L, &M, &E, 3900));
    CHECK(!fl_park(&L, &M));
    CHECK_EQ(call(4000, FL_OP_UNREGISTER, 0, 0), FL_OK);
    CHECK_EQ(MEM, 9u);
    CHECK_EQ(NBAD, 0u);
}

TEST(a_stopped_guest_leaves_no_floor_without_a_lease)
{
    held(1000);
    CHECK(fl_check(&L, &M, &E, 3000));
    MEM = 1300;
    CHECK(fl_park(&L, &M));
    CHECK_EQ(MEM, 0u);
    CHECK_EQ(L.addr, 0u);
    CHECK_EQ(NBAD, 0u);
}

TEST(unregister_and_a_stopped_guest_end_a_held_lease_with_a_zero)
{
    held(1000);
    CHECK_EQ(call(1100, FL_OP_UNREGISTER, 0, 0), FL_OK);
    CHECK_EQ(MEM, 0u);
    CHECK_EQ(NZERO, 1u);
    CHECK_EQ(L.addr, 0u);
    CHECK_EQ(L.why, FL_E_UNREG);
    held(1000);
    CHECK(fl_park(&L, &M));
    CHECK_EQ(MEM, 0u);
    CHECK_EQ(L.why, FL_E_PARK);
    CHECK_EQ(L.addr, 0u);
    CHECK_EQ(L.state, FL_ST_CLEARED);
    CHECK(!fl_park(&L, &M)); /* the park loops call it again and again */
    CHECK_EQ(call(1200, FL_OP_RENEW, 0, 0), FL_E_NOREG);
    CHECK_EQ(NBAD, 0u);
}

TEST(a_clock_that_steps_back_does_not_extend_a_lease)
{
    held(50000);
    CHECK(fl_check(&L, &M, &E, 40000)); /* more than a lease ahead: not a lease this clock gave */
    CHECK_EQ(MEM, 0u);
}

TEST(unknown_ops_do_nothing)
{
    held(1000);
    CHECK_EQ(call(1100, 5, WORD, 200), FL_E_OP);
    CHECK_EQ(call(1100, FL_OP_RENEW | 1ULL << 32, 0, 0), FL_E_OP);
    CHECK_EQ(L.state, FL_ST_HELD);
    CHECK_EQ(MEM, 1300u);
    for (u32 i = 0; i < FL_WHY_N; i++)
        CHECK(strcmp(fl_why_name(i), "?"));
    CHECK(!strcmp(fl_why_name(FL_WHY_N), "?"));
}

/* 200,000 random calls and checks against the rules as they are written down */
TEST(random_calls_never_break_the_rules)
{
    u64 now = 1000, token = 0, last_ok = 0;

    rig();
    srand(7);
    for (u32 n = 0; n < 200000; n++) {
        u32 r = (u32)rand();

        now += r % 700;
        E = (struct fl_env){(r >> 10) % 8 != 0, 40000 + (s32)((r >> 13) % 50000), (r >> 20) % 16 != 0};
        bool good = E.gpu_fresh && E.gpu_mc <= FL_GPU_MAX_MC && E.guard_normal;
        u32 before = NZERO, st = L.state, mem = MEM;

        switch (rand() % 7) {
        case 0:
            if (call(now, FL_OP_REGISTER, rand() % 3 ? WORD + 4 * (u64)(rand() % 9) : (u64)rand(), rand() % 2 ? ++token : token) == FL_OK)
                CHECK(st == FL_ST_NONE);
            break;
        case 1:
            if (rand() % 40 == 0)
                call(now, FL_OP_UNREGISTER, 0, 0);
            break;
        case 2:
            if (rand() % 4)
                mem = MEM = 0; /* else a driver that forgets */
            call(now, FL_OP_RELEASE, 0, 0);
            break;
        case 3:
        case 4:
            if (call(now, FL_OP_RENEW, 0, 0) == FL_OK) {
                CHECK(good && L.state == FL_ST_HELD);
                last_ok = now;
                MEM = 100 * (u32)(1 + rand() % 13);
            } else {
                CHECK(L.state != FL_ST_HELD);
                if (L.addr && rand() % 50 == 0)
                    MEM = 1300; /* a driver that raises all the same */
            }
            break;
        default:
            fl_check(&L, &M, &E, now);
            if (L.state == FL_ST_HELD)
                CHECK(good && now - last_ok < FL_LEASE_MS);
            else
                CHECK(!L.addr || MEM == 0); /* after a check: no lease, no floor, whatever the driver did */
        }
        CHECK(NZERO == before || st == FL_ST_HELD || mem); /* a write ends a lease or a floor without one */
    }
    CHECK(L.cleared > 100u && L.stray > 100u);
    CHECK_EQ(NBAD, 0u);
}
