// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The guest CPU set: the alive prefix below the held cores. */
#include "dbg_test.h"
#include "input_ring.h"
#include "smp_cfg.h"

TEST(guest_cpus_table) {
    bool a[18];

    for (int i = 0; i < 18; i++)
        a[i] = true;
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, 0), 16);
    CHECK_EQ(smp_guest_cpus(18, 0, -1, 17, a, 0), 17);
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, 2), 2);
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, 1), 1);
    a[9] = false;
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, 0), 9); /* no holes */
    a[0] = false;
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, 0), -1);
    a[0] = true;
    CHECK_EQ(smp_guest_cpus(18, 3, 17, 16, a, 0), -1); /* boot must be cpu0 */
}

/* a DARK boot: no debug core, no service core (tick image): the guest has all 18 */
TEST(guest_cpus_18_no_dbg_no_svc) {
    bool a[18];

    for (int i = 0; i < 18; i++)
        a[i] = true;
    CHECK_EQ(smp_guest_cpus(18, 0, -1, -1, a, 0), 18);
}

/* a debug boot in a tick image: cpu17 is the debug core, the guest has cpu0..16 */
TEST(guest_cpus_17_dbg_17) {
    bool a[18];

    for (int i = 0; i < 18; i++)
        a[i] = true;
    CHECK_EQ(smp_guest_cpus(18, 0, 17, -1, a, 0), 17);
}

TEST(guest_cpus_held_cores_and_limits) {
    bool a[18];

    for (int i = 0; i < 18; i++)
        a[i] = true;
    CHECK_EQ(smp_guest_cpus(18, 0, -1, -1, a, 0), 18); /* nothing held: every core */
    CHECK_EQ(smp_guest_cpus(18, 0, 17, -1, a, 0), 17);
    CHECK_EQ(smp_guest_cpus(18, 0, -1, 16, a, 0), 16);
    CHECK_EQ(smp_guest_cpus(18, 0, 16, 17, a, 0), 16); /* held cores in either role, the lower one cuts */
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, 40), 16); /* a cap above the prefix changes nothing */
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, -1), 16); /* a negative cap is no cap */
    CHECK_EQ(smp_guest_cpus(1, 0, -1, -1, a, 0), 1);
    CHECK_EQ(smp_guest_cpus(0, 0, -1, -1, a, 0), -1);
    CHECK_EQ(smp_guest_cpus(18, 0, 0, -1, a, 0), -1); /* the debug core is cpu0: no guest */
    CHECK_EQ(smp_guest_cpus(18, 0, 99, 99, a, 0), 18); /* held indices past ncpus are ignored */
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, 0, 0), -1); /* no alive table */
}

/* The service core input_pick_cpu returns (what input_core_cpu is) never lies inside the guest prefix, whatever is alive. */
TEST(service_core_is_outside_the_guest_prefix) {
    static const int dead[] = {-1, 16, 9, 1, 17};

    for (unsigned d = 0; d < sizeof dead / sizeof dead[0]; d++) {
        for (int dbg = -1; dbg <= 17; dbg += 18) {
            bool a[18];
            int svc, n;

            for (int i = 0; i < 18; i++)
                a[i] = i != dead[d];
            svc = input_pick_cpu(18, 0, dbg, a);
            n = smp_guest_cpus(18, 0, dbg, svc, a, 0);
            CHECK(n >= 1);
            CHECK(svc < 0 || svc >= n);
            CHECK(dbg < 0 || dbg >= n);
            for (int i = 0; i < n; i++)
                CHECK(a[i]);
        }
    }
    {
        bool a[18] = {true}; /* only cpu0 alive: no service core, the guest is cpu0 */

        CHECK_EQ(input_pick_cpu(18, 0, 17, a), -1);
        CHECK_EQ(smp_guest_cpus(18, 0, 17, -1, a, 0), 1);
    }
}

/* No startable cap: the 16 cores below the debug and the service core reach the layout as they are (CPU_ON is built). */
TEST(guest_cpus_unclamped) {
    bool a[18];

    for (int i = 0; i < 18; i++)
        a[i] = true;
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, 0), 16);
    CHECK_EQ(smp_guest_cpus(18, 0, 17, 16, a, 4), 4);
    CHECK_EQ(smp_guest_cpus_bound(18, 0), 18);
    CHECK_EQ(smp_guest_cpus_bound(18, 4), 4);
}

/* The heap block of the vCPU structs is reserved for this bound before the cores are started: the alive prefix never exceeds it. */
TEST(bound_is_never_below_the_prefix) {
    bool a[18];

    for (int i = 0; i < 18; i++)
        a[i] = true;
    for (int limit = 0; limit <= 20; limit++)
        for (int dbg = -1; dbg < 18; dbg++)
            for (int svc = -1; svc < 18; svc++) {
                int n = smp_guest_cpus(18, 0, dbg, svc, a, limit);

                if (n > 0)
                    CHECK(n <= smp_guest_cpus_bound(18, limit));
            }
    for (int dead = 1; dead < 18; dead++) {
        a[dead] = false; /* a dead core only shortens the prefix */
        CHECK(smp_guest_cpus(18, 0, -1, -1, a, 0) <= smp_guest_cpus_bound(18, 0));
        a[dead] = true;
    }
    CHECK_EQ(smp_guest_cpus_bound(1, 0), 1);
    CHECK_EQ(smp_guest_cpus_bound(0, 0), 0);
    CHECK_EQ(smp_guest_cpus_bound(-3, 0), 0);
}

/* dbgcore=give: the full table of (reserved, in_slot, core_up, alive, serror). The sideload chain every dev run uses starts the debug core from the previous image's park slot: after that start it
 * is a running core with its monitor up and no longer in the slot, and the verdict is the one of a cold-started core. */
TEST(give_check_table) {
    CHECK_EQ(smp_dbg_give_check(true, false, true, true, false), SMP_GIVE_OK);      /* cold start, or started from the previous image's slot: parked again by the give */
    CHECK_EQ(smp_dbg_give_check(false, false, false, false, false), SMP_GIVE_NO_CORE);
    CHECK_EQ(smp_dbg_give_check(false, false, true, false, false), SMP_GIVE_NO_CORE); /* a DARK boot: released, whatever the mailbox says */
    CHECK_EQ(smp_dbg_give_check(false, true, false, false, false), SMP_GIVE_NO_CORE);
    CHECK_EQ(smp_dbg_give_check(false, true, true, false, false), SMP_GIVE_NO_CORE);
    CHECK_EQ(smp_dbg_give_check(true, true, false, false, false), SMP_GIVE_IN_SLOT);  /* handed over and never started by this image */
    CHECK_EQ(smp_dbg_give_check(true, true, true, false, false), SMP_GIVE_IN_SLOT);   /* inconsistent inputs refuse: the slot is occupied */
    CHECK_EQ(smp_dbg_give_check(true, false, false, false, false), SMP_GIVE_NOT_UP);  /* its start failed or it restarts: no monitor to quiesce */
    CHECK_EQ(smp_dbg_give_check(true, false, false, true, false), SMP_GIVE_NOT_UP);   /* a core_up/alive pair like this is inconsistent: refuse, the monitor may not answer a quiesce */
    CHECK_EQ(smp_dbg_give_check(true, false, true, false, false), SMP_GIVE_NOT_UP);   /* DBG_INLINE: reserved and never started, the mailbox word is STARTED on the main core itself */
    CHECK_EQ(smp_dbg_give_check(true, false, true, true, true), SMP_GIVE_SERROR);     /* the monitor recorded an SError: the restart into exception_initialize would take it and reboot */
}

/* Every refusal has a console reason of its own, and only the OK verdict has none. */
TEST(give_reasons_are_distinct) {
    const char *r[4] = {smp_give_reason(SMP_GIVE_NO_CORE), smp_give_reason(SMP_GIVE_IN_SLOT), smp_give_reason(SMP_GIVE_NOT_UP), smp_give_reason(SMP_GIVE_SERROR)};

    CHECK(smp_give_reason(SMP_GIVE_OK) == 0);
    for (int i = 0; i < 4; i++) {
        CHECK(r[i] && r[i][0]);
        for (int j = i + 1; j < 4; j++)
            CHECK(r[i] != r[j] && __builtin_strcmp(r[i], r[j]) != 0);
    }
}

/* The cold start's RVBAR decision (smp.c smp_start_cpu): hardware values from the M5 runs. */
TEST(rvbar_plan_matches_writes_unlocked_and_refuses_a_locked_foreign_vector) {
    u64 base = 0x100055b0000ULL;

    /* a raw install: iBoot locks every core's RVBAR at the image base; upper bits [63:48] are the core's cluster tag, not address */
    CHECK_EQ(smp_rvbar_plan(0x0210000000000000ULL | base | 1, base, false), SMP_RVBAR_MATCH);
    /* a kernel-collection install with a plain image sideloaded: RVBAR is the KC's __TEXT_EXEC page, locked: not started */
    CHECK_EQ(smp_rvbar_plan((base + 0x194000) | 1, base, false), SMP_RVBAR_REFUSE);
    /* the same address left unlocked: written, then started */
    CHECK_EQ(smp_rvbar_plan(base + 0x194000, base, false), SMP_RVBAR_WRITE);
    /* a chip with unlocked Apple registers writes it whatever the lock says (m1n1's behaviour before M4) */
    CHECK_EQ(smp_rvbar_plan((base + 0x194000) | 1, base, true), SMP_RVBAR_WRITE);
    /* bits below 4 KiB are not address */
    CHECK_EQ(smp_rvbar_plan(base | 0xfff, base, false), SMP_RVBAR_MATCH);
}
