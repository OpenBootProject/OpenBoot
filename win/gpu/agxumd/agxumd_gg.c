// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_gg.c - GLOBALGEN support bits (agxumd_gg.h). Portable. */
#include <errno.h>
#include <stdlib.h>
#include "agxumd_gg.h"

static uint64_t agx_gg_mask = AGX_GG_DEFAULT;

uint64_t agx_gg_bits(void) { return agx_gg_mask; }

void agx_gg_set(uint64_t mask) { agx_gg_mask = mask; }

uint64_t agx_gg_parse(const char *s, uint64_t dflt)
{
    char *end;
    unsigned long long v;

    if (s == NULL || *s == '\0')
        return dflt;
    errno = 0;
    v = strtoull(s, &end, 0);
    if (end == s || *end != '\0' || errno == ERANGE)
        return dflt;
    return (uint64_t)v;
}
