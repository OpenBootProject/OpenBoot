/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "guest_reset.h"
#include "psci.h"

#define FID_SMC64            0x40000000U
#define FID_NUMBER           0xFFFFU
#define FID_NUMBER_RESET2    0x12U /* PSCI 1.1 SYSTEM_RESET2: not in psci.h, this stage 1 does not implement it */

enum guest_reset_kind guest_reset_classify(u64 x0)
{
    if ((x0 & ~(u64)(FID_SMC64 | FID_NUMBER)) != PSCI_FID_BASE)
        return GUEST_RESET_NONE;
    switch (x0 & FID_NUMBER) {
        case PSCI_FID_NUMBER_SYSTEM_RESET:
            return GUEST_RESET_SYSTEM_RESET;
        case FID_NUMBER_RESET2:
            return GUEST_RESET_SYSTEM_RESET2;
        case PSCI_FID_NUMBER_SYSTEM_OFF:
            return GUEST_RESET_SYSTEM_OFF;
        default:
            return GUEST_RESET_NONE;
    }
}

const char *guest_reset_name(enum guest_reset_kind kind)
{
    switch (kind) {
        case GUEST_RESET_SYSTEM_RESET:
            return "SYSTEM_RESET";
        case GUEST_RESET_SYSTEM_RESET2:
            return "SYSTEM_RESET2";
        case GUEST_RESET_SYSTEM_OFF:
            return "SYSTEM_OFF";
        default:
            return "none";
    }
}
