/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Planted fixture for check_smc_session.sh (self-test of rule O2). It is never compiled or linked: it only has to be found by the
 * O2 grep. The one-way claim of the trackpad path's SMC session has exactly one caller, the smc.c session glue on the boot core
 * after input_handover (design.md section 21.3 items 1-2), so a claim or peek anywhere else must be rejected. */

#include "ui_mtp_smc.h"

bool planted_claim_caller(void)
{
    return ui_mtp_smc_claim();
}
