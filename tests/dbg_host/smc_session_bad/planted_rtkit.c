// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Fixture for check_smc_session.sh (self-test of N1): session code must never call RTKit. Not compiled. */
void planted_session_boot(void *rk)
{
    rtkit_boot(rk);
}
