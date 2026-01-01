/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Planted fixture for check_smc_session.sh (self-test of rule O1). It is never compiled or linked: it only has to be found by the
 * O1 grep. A caller of the host register path (ui_mtp_ctl/ui_mtp_rd/ui_mtp_wr/ui_mtp_step) outside ui_mtp_probe.c would be a second
 * user of the SMC mailbox next to the cpuperf session (design.md section 21.3), so O1 must reject this file. */

#include "ui.h"

u64 planted_ctl_caller(void)
{
    return ui_mtp_ctl(0x400);
}
