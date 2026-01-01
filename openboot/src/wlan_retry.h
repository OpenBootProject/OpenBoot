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

#endif
