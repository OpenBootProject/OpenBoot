// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_stamp.c - the build stamp of agxkmd.sys (tools/agxpkg/stamp.sh writes agxbuild.h into win/gpu/agxkmd/msvc; verify-pkg.sh reads the string back from the binary). */
#if defined(__has_include)
#  if __has_include("agxbuild.h")
#    include "agxbuild.h"
#  endif
#endif
#ifndef AGXBUILD_STR
#  define AGXBUILD_STR "AGXBUILD unstamped - -"
#  define AGXBUILD_H3C "unstamped"
#endif
const char agxkmd_build_stamp[] = AGXBUILD_STR " h3c=" AGXBUILD_H3C " kmd";
#pragma comment(linker, "/include:agxkmd_build_stamp")
