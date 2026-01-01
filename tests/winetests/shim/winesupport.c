// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* winetests support: tiny stand-ins for Wine runtime symbols used by wine/debug.h inlines. */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
const char * __cdecl __wine_dbg_strdup(const char *str)
{
    static char ring[16][2048]; static LONG idx;
    char *p = ring[(unsigned)InterlockedIncrement(&idx) % 16];
    strncpy(p, str, 2047); p[2047] = 0; return p;
}
int __cdecl __wine_dbg_output(const char *str) { return fputs(str, stderr); }
