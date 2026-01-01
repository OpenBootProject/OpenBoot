// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* A tiny ADT for host tests: /arm-io and its children, each with reg[] pairs. Node offsets are index + 1 (0 ends a path). */
#ifndef FAKE_ADT_H
#define FAKE_ADT_H
#include "types.h"

#define FAKE_ADT_MAX_REGS 16
struct fake_adt_node {
    const char *name; /* a child of /arm-io */
    u32 nregs;
    u64 reg[FAKE_ADT_MAX_REGS][2]; /* base, size */
};
/* Replaces the tree; the array stays the caller's. The returned pointer is what code under test takes as `adt`. */
const void *fake_adt_set(const struct fake_adt_node *nodes, u32 n);
#endif
