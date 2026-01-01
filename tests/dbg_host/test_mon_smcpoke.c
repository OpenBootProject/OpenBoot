// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor tests with the CPUPERF_SMC_POKE=1 command table (`cpuperf smc read` exists only in these builds):
 * the A8B refusal of the one-shot secure-boot word on the text command is compiled in here. The tests themselves
 * live in test_mon.c (#ifdef CPUPERF_SMC_POKE); this TU only selects the flag, like test_svctick_on.c does. */
#include "test_mon.c"
