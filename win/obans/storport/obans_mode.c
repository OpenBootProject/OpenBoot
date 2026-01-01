/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* A write build names its gate id in the binary, so `strings obans.sys` tells it from a read-only one; a read-only build holds no such text. */
#include "obans.h"

#if OBANS_WRITE_BUILD
const char obans_write_gate[] = "obans-write-gate=" OBANS_WRITE_GATE_ID;
#endif
