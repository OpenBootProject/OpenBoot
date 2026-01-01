// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The DBG_HOST hooks dbg_util.c needs when it is linked into test_agxpwr without tests/dbg_host/fake_mem.c (the step itself
 * reaches no hardware: its accesses are the callbacks of the test's fake). */
#include "dbg/dbg_hw.h"

void dbg_dmb(void) {}
