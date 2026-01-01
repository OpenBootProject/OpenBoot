/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "smp_cfg.h"

int smp_guest_cpus(int ncpus, int boot_idx, int dbg_idx, int svc_idx, const bool *alive, int limit)
{
    int n = ncpus;

    if (!alive || ncpus <= 0 || boot_idx != 0 || !alive[0])
        return -1;
    if (dbg_idx >= 0 && dbg_idx < n)
        n = dbg_idx;
    if (svc_idx >= 0 && svc_idx < n)
        n = svc_idx;
    for (int i = 0; i < n; i++)
        if (!alive[i])
            n = i;
    if (limit > 0 && limit < n)
        n = limit;
    return n ? n : -1;
}

int smp_guest_cpus_bound(int ncpus, int limit)
{
    int n = ncpus > 0 ? ncpus : 0;

    if (limit > 0 && limit < n)
        n = limit;
    return n;
}

enum smp_give smp_dbg_give_check(bool reserved, bool in_slot, bool core_up, bool alive, bool serror)
{
    if (!reserved)
        return SMP_GIVE_NO_CORE;
    if (in_slot)
        return SMP_GIVE_IN_SLOT;
    if (!core_up || !alive)
        return SMP_GIVE_NOT_UP;
    if (serror)
        return SMP_GIVE_SERROR;
    return SMP_GIVE_OK;
}

const char *smp_give_reason(enum smp_give v)
{
    switch (v) {
    case SMP_GIVE_NO_CORE:
        return "no debug core in this boot (a DARK boot has given it to the guest already)";
    case SMP_GIVE_IN_SLOT:
        return "the core is still waiting in its park slot, this image never started it";
    case SMP_GIVE_NOT_UP:
        return "the debug core's monitor is not running, so it cannot be parked";
    case SMP_GIVE_SERROR:
        return "the monitor recorded an SError: the restarted core would take it and reboot";
    default:
        return NULL;
    }
}

enum smp_rvbar smp_rvbar_plan(u64 rvbar, u64 vectors, bool sysregs_unlocked)
{
    if ((rvbar & SMP_RVBAR_ADDR) == vectors)
        return SMP_RVBAR_MATCH;
    if (sysregs_unlocked || !(rvbar & SMP_RVBAR_LOCK))
        return SMP_RVBAR_WRITE;
    return SMP_RVBAR_REFUSE;
}
