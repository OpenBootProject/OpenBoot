// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* check_boundary.sh must reject this: printf is outside the allow-list, strlen and memmove are
 * libc string calls. */
#include <stdio.h>
#include <string.h>

void dbg_bad(char *d, const char *s)
{
    size_t n = strlen(s);

    memmove(d, s, n);
    printf("%s\n", d);
}
