// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The positive release marker: linked only into an OB_PROFILE=release image (openboot/Makefile), so the string occurs exactly once in the release ELF and not at all in a gate ELF
 * (tests/dbg_host/check_release_marker.sh). hw-run and the install scripts read the profile from it, never from the mere absence of a gate id. */
#include "dbg/dbg_config.h"

#ifndef OB_RELEASE_PROFILE
#error "ob_profile.c is the release profile's marker: build it with OB_PROFILE=release"
#endif

const char ob_release_marker[] __attribute__((used)) = "ob-release-marker: profile=release v1";

/* The hold marker: `ob-lab-hold: 0` in every published object. A lab object with the USB hold carries `ob-lab-hold: 1`, which the release checks and the manifest refuse. */
#ifndef OB_LAB_HOLD_VAL
#error "OB_LAB_HOLD_VAL comes from the Makefile (OB_HOLD)"
#endif
#define OB_LH_STR2(x) #x
#define OB_LH_STR(x) OB_LH_STR2(x)

/* The key set the installed object trusts, printed as `sb: keyset <name>` (nvme_build_banner). The value is the Makefile's OB_KEYSET, the seal.json secureboot_keyset text. */
#ifndef OB_KEYSET_VAL
#define OB_KEYSET_VAL "unset"
#endif
const char ob_keyset_name[] __attribute__((used)) = OB_KEYSET_VAL;

/* OB_LAB_IMAGE=1: a sideloaded trial image. The text is all it adds (retain: nothing names it, the linker would drop it): the install kit and the install scripts refuse an object that has it (tools/install). */
#ifdef OB_LAB_IMAGE
const char ob_lab_image_text[] __attribute__((used, retain)) = "ob-lab-image: 1";
#endif

const char ob_lab_hold_marker[] __attribute__((used)) = "ob-lab-hold: " OB_LH_STR(OB_LAB_HOLD_VAL);
