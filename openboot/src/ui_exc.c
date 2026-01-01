/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Device side of the exception integration: reads the record the global exception handler
 * (openboot_exception.S) keeps after catching a fault and restarting the main loop. */

#include "ui.h"

UI_BX u64 ui_exc_get(u32 sel)
{
    (void)sel;
    return 0;
}
