// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_stamp.h - the build stamp of agxumd.dll (tools/agxpkg/stamp.sh writes agxbuild.h next to this file) and the check against the compiler library.
 * The stamp string "AGXBUILD <branch> <commit> <date> h3c=<hash of third_party/agx3c/agx3c.h> umd" sits in the binary for verify-pkg.sh.  With the runtime compiler linked
 * (AGXUMD_WITH_AGX3C) OpenAdapter12 refuses to start when the library was built against another agx3c.h (a stale library: hazard 10, the capgc-1 package). */
#ifndef AGXUMD_STAMP_H
#define AGXUMD_STAMP_H
#include <string.h>
#if defined(__has_include)
#  if __has_include("agxbuild.h")
#    include "agxbuild.h"
#  endif
#endif
#ifndef AGXBUILD_STR
#  define AGXBUILD_STR "AGXBUILD unstamped - -"
#  define AGXBUILD_H3C "unstamped"
#endif
#ifdef AGXUMD_WITH_AGX3C
#include "agx3c.h"
#endif

const char agxumd_build_stamp[] = AGXBUILD_STR " h3c=" AGXBUILD_H3C " umd";

/* 0 = ok (or no compiler linked); -1 = the library's header hash differs from this build's; `why` names both stamps */
static int agxumd_check_stamp(char *why, size_t cap)
{
#ifdef AGXUMD_WITH_AGX3C
    if (strcmp(agx3c_header_hash(), AGXBUILD_H3C) != 0) {
        _snprintf_s(why, cap, _TRUNCATE, "compiler library stamp mismatch: library '%s' (agx3c.h hash %s), umd '%s' (agx3c.h hash %s)", agx3c_build_stamp(), agx3c_header_hash(), agxumd_build_stamp, AGXBUILD_H3C);
        return -1;
    }
#endif
    (void)why; (void)cap;
    return 0;
}
#endif
