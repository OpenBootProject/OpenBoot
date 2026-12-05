/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* A write build names its profile in the binary, so `strings obans.sys` tells it from a read-only one: the gated build holds obans-write-gate=<id>, the release
 * build obans-profile=release; a read-only build holds neither. */
#include "obans.h"

#if OBANS_WRITE_BUILD && defined(OBANS_RELEASE)
const char obans_profile[] = "obans-profile=release";
#elif OBANS_WRITE_BUILD
const char obans_write_gate[] = "obans-write-gate=" OBANS_WRITE_GATE_ID;
#endif
