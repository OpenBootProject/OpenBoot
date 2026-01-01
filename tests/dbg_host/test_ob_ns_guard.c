// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The guest's hypercall surface (el2_hvc_classify) has no call that can reach OpenBoot's own NVRAM namespace. The settings writer is reachable from the
 * menu, the debug monitor and the failure panel only (check_ob_ns.sh checks the call graph); this pins the other side: the set of function IDs a guest can
 * make EL2 act on is exactly the reviewed one, so a new hypercall (an NVRAM set, say) fails here until it is reviewed against rule 3 of check_ob_ns.sh. */
#include "dbg_test.h"
#include "el2_guest_cfg.h"

static int count_ob(u64 lo, u64 hi, int *by_class)
{
    int n = 0;

    for (u64 x = lo; x <= hi; x++) {
        enum el2_hvc_class c = el2_hvc_classify(x, 16);
        if (c == EL2_HVC_UNKNOWN || c == EL2_HVC_PSCI || c == EL2_HVC_PSCI_DENIED)
            continue;
        by_class[c]++;
        n++;
    }
    return n;
}

TEST(guest_hvc_surface_is_the_reviewed_set)
{
    int by[16] = {0};
    int n = 0;

    /* every function ID of the SMCCC vendor-hypervisor and standard-secure ranges, fast and yielding, 32 and 64 bit calls, the first 64 K numbers each */
    n += count_ob(0x86000000u, 0x8600FFFFu, by);
    n += count_ob(0xC6000000u, 0xC600FFFFu, by);
    n += count_ob(0x84000000u, 0x8400FFFFu, by);
    n += count_ob(0xC4000000u, 0xC400FFFFu, by);
    n += count_ob(0x85000000u, 0x8500FFFFu, by);
    n += count_ob(0xC5000000u, 0xC500FFFFu, by);
    n += count_ob(0, 0xFFFF, by);
    CHECK_EQ(by[EL2_HVC_OB_VERSION], 1);
    CHECK_EQ(by[EL2_HVC_OB_FIQ_DONE], 1);
    CHECK_EQ(by[EL2_HVC_OB_OBHID_CLAIM], 1);
    CHECK_EQ(by[EL2_HVC_OB_BOOT_FAIL], 1);
    CHECK_EQ(by[EL2_HVC_OB_WLAN_FW], 1);
    CHECK_EQ(by[EL2_HVC_OB_GPU_TLBI], 1);
#ifdef RELEASE
    CHECK_EQ(by[EL2_HVC_OB_OBHID_TEST], 0);
    CHECK_EQ(n, 6);
#else
    CHECK_EQ(by[EL2_HVC_OB_OBHID_TEST], 1);
    CHECK_EQ(n, 7);
#endif
}

/* the classes are a closed enum: a new one changes this number and has to be looked at (EL2_HVC_UNKNOWN is last) */
TEST(guest_hvc_class_count_is_pinned)
{
    CHECK_EQ(EL2_HVC_UNKNOWN, 9);
}

/* the vendor range above 0xC6000006 answers unknown: nothing an unreviewed guest could hit */
TEST(guest_hvc_vendor_ids_past_the_last_are_unknown)
{
    for (u64 x = 0xC6000007u; x <= 0xC600FFFFu; x++)
        CHECK_EQ(el2_hvc_classify(x, 16), EL2_HVC_UNKNOWN);
}
