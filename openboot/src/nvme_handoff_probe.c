/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See nvme_handoff_probe.h. EL2 only, before any guest, probe images only. */

#include "nvme_handoff_probe.h"
#include "nvme.h"
#include "string.h"
#include "utils.h"

#define HP_ROUNDS 2
#define HP_CMP_BYTES 92 /* the GPT header */

static u8 hp_ref[4096] ALIGNED(4096);
static u8 hp_buf[4096] ALIGNED(4096);

static const char *const hp_name[] = {"full", "attach", "quiesce"};

/* one release and take of form kind; true when the disk answered with the same header afterwards */
static bool hp_round(u32 kind, u32 n)
{
    const char *name = hp_name[kind];
    u64 t0 = get_ticks(), t1, t2;
    bool rel = true, same;

    if (kind == 0)
        nvme_shutdown();
    else
        rel = nvme_release_light(kind == 1 ? NVME_RELEASE_ATTACH : NVME_RELEASE_QUIESCE);
    t1 = get_ticks();
    if (!rel || nvme_is_initialized()) {
        printf("nvme-handoff: %s %u release FAILED (%lu us)\n", name, n, ticks_to_usecs(t1 - t0));
        if (nvme_is_initialized())
            return false;
    }
    if (!nvme_init()) {
        printf("nvme-handoff: %s %u take FAILED (release %lu us)\n", name, n, ticks_to_usecs(t1 - t0));
        return false;
    }
    t2 = get_ticks();
    memset(hp_buf, 0, sizeof(hp_buf));
    if (!nvme_read(1, 1, hp_buf)) {
        printf("nvme-handoff: %s %u read FAILED after the take\n", name, n);
        return false;
    }
    same = !memcmp(hp_buf, hp_ref, HP_CMP_BYTES);
    printf("nvme-handoff: %s %u release %lu us take %lu us read ok header %s\n", name, n, ticks_to_usecs(t1 - t0), ticks_to_usecs(t2 - t1),
           same ? "same" : "DIFFERS");
    return rel && same;
}

void nvme_handoff_probe_run(void)
{
    u32 ok[3] = {0, 0, 0};

    if (!nvme_is_initialized() || !nvme_read(1, 1, hp_ref)) {
        printf("nvme-handoff: not run, the controller is not up or LBA 1 cannot be read\n");
        return;
    }
    for (u32 kind = 0; kind < 3; kind++) {
        bool alive = true;

        for (u32 n = 0; n < HP_ROUNDS && alive; n++) {
            alive = hp_round(kind, n);
            ok[kind] += alive;
        }
        if (alive)
            continue;
        /* the form failed: the next one needs a controller that is up */
        if (!nvme_is_initialized() && !nvme_init()) {
            printf("nvme-handoff: no recovery after %s (a plain nvme_init failed), later forms not run\n", hp_name[kind]);
            break;
        }
        printf("nvme-handoff: recovered after %s\n", hp_name[kind]);
    }
    printf("nvme-handoff: verdict full=%u/%u attach=%u/%u quiesce=%u/%u\n", ok[0], HP_ROUNDS, ok[1], HP_ROUNDS, ok[2], HP_ROUNDS);
}
