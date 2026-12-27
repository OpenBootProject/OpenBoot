/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The bounded retry of the N1 module's gP13 read at the launch (wlan_boot.c power_on). In an image that autoboots, the launch comes ~20 s
 * after the image starts and its cpuperf_boot opens the SMC session; the first stage-0 read can then fail at once (prod-bt2: "stage3 refused:
 * stage0 gP13 read incomplete", bring-up 20 ms). The read is repeated (read-only, nothing written to the SMC) until it completes, at most
 * WLAN_RETRY_MAX attempts and WLAN_RETRY_BOUND_MS in all, WLAN_RETRY_GAP_MS apart; then the boot goes on without Bluetooth. Pure. */
#ifndef WLAN_RETRY_H
#define WLAN_RETRY_H

#include "types.h"

#define WLAN_RETRY_GAP_MS   250u
#define WLAN_RETRY_BOUND_MS 4000u /* below the guard's dead-man (CPUPERF_DEADMAN_MS 5 s): the gaps release the engine, but no round must be starved */
#define WLAN_RETRY_MAX      12u

/* after `attempts` failed attempts (>= 1) and `elapsed_ms` since the first began: whether to try once more (the gap comes first) */
static inline bool wlan_retry_again(u32 attempts, u32 elapsed_ms)
{
    return attempts < WLAN_RETRY_MAX && elapsed_ms <= WLAN_RETRY_BOUND_MS - WLAN_RETRY_GAP_MS;
}

/* WLAN_REENUM_RETRY=1 (wlan_boot.c boot(), step 2): the re-enumeration of the module after its ROM image. In some boots it ends with WLAN_BOOT_E_REENUM and Windows has no Wi-Fi
 * and no Bluetooth until the next one. Counted over the consoles of 1067 boots (2026-11-16 to 12-23): 9 of 346 with the module firmware of macOS 27.3 beta, 0 of 721 with the one
 * of 27.0.1, while this step's code was the same; and it does not matter how the machine was restarted (6 of 563 after a restart by Windows, 3 of 278 after a hard reset).
 * The good hand-overs took 1 to 2 s, the failed ones less than one, so neither the 1 s bound of the link nor the 3 s bound of the stage ran out. What is left are the checks that
 * read once, right after the link is up: 27 to 52 ms after the reset ends, where PCI Express gives a device 100 ms and more until it has to answer configuration reads. The newer
 * firmware seems to need that time now and then; that is an inference, and the line fn_id() prints is there to prove it. So the ids are waited for (the readiness itself, up to
 * WLAN_ID_WAIT_MS), and when the step fails all the same it is done again from its start, a bounded number of times. A good boot reads the ids at the first try and does nothing
 * else than before. */
#define WLAN_ID_WAIT_MS       1000u
#define WLAN_REENUM_MAX       3u    /* tries in all */
#define WLAN_REENUM_BOUND_MS  2500u /* no new try later than this after the first one's start */

static inline bool wlan_reenum_again(u32 tries, u32 elapsed_ms)
{
    return tries < WLAN_REENUM_MAX && elapsed_ms <= WLAN_REENUM_BOUND_MS;
}

/* does this configuration word show the function `want` (device id << 16 | 0x106b; 0: any of the module's)? Not all ones (nobody answers), not vendor id 1 (PCI Express' "retry
 * later" made visible), not another function's id that is still there */
static inline bool wlan_id_ready(u32 id, u32 want) { return want ? id == want : (id & 0xffff) == 0x106b; }

#endif
