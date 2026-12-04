// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The positive release marker: linked only into an OB_PROFILE=release image (openboot/Makefile), so the string occurs exactly once in the release ELF and not at all in a gate ELF
 * (tests/dbg_host/check_release_marker.sh). hw-run and the install scripts read the profile from it, never from the mere absence of a gate id. */
#include "dbg/dbg_config.h"

#ifndef OB_RELEASE_PROFILE
#error "ob_profile.c is the release profile's marker: build it with OB_PROFILE=release"
#endif

const char ob_release_marker[] __attribute__((used)) = "ob-release-marker: profile=release v1";
