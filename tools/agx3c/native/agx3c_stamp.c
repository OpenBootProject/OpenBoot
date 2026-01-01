// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c_stamp.c - the build stamp of the compiler library (tools/agxpkg/stamp.sh writes agxbuild.h next to this file; verify-pkg.sh and the UMD read it back).
 * The UMD refuses to start when agx3c_header_hash() differs from the hash of the agx3c.h it was compiled with (a stale library is the failure this prevents). */
#include "agx3c.h"
#if defined(__has_include)
#  if __has_include("agxbuild.h")
#    include "agxbuild.h"
#  endif
#endif
#ifndef AGXBUILD_STR
#  define AGXBUILD_STR "AGXBUILD unstamped - -"
#  define AGXBUILD_H3C "unstamped"
#endif
static const char agx3c_stamp_str[] = AGXBUILD_STR " h3c=" AGXBUILD_H3C " lib";
static const char agx3c_h3c_str[] = AGXBUILD_H3C;
const char *agx3c_build_stamp(void) { return agx3c_stamp_str; }
const char *agx3c_header_hash(void) { return agx3c_h3c_str; }
