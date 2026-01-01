/* SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 Sasha Kot
 *
 * The known-component table of the analysis mode: the ADT compatibles that existing drivers already bind to.
 * It is not a binding mechanism (drivers keep binding to the ADT themselves); tests/dbg_host/check_devcomp.sh ties
 * every row to the driver source it names. Pure: a const table and a matcher, no heap, no printf, no MMIO. */
#ifndef DEVCOMP_H
#define DEVCOMP_H

#include "types.h"

#define DC_NONE   0
#define DC_GREEN  1 /* an accepted version: a driver exists for this compatible (it does not say the block works) */
#define DC_YELLOW 2 /* the family matches, the version is not accepted */
#define DC_RED    3 /* no component */

struct devcomp {
    const char *name;
    const char *path_prefix; /* ADT path of the M5 Pro node; a `needed` row counts as present only under it */
    const char *family;      /* every version starts with it */
    const char *const *versions;
    u32 n_versions;
    const char *source; /* the binding file, relative to openboot/src */
    bool needed;        /* the M5 Pro boot does not work without a node of this family */
    bool needs_reg;     /* green needs a readable `reg` */
};

extern const struct devcomp devcomp_table[];
extern const unsigned devcomp_n;

/* Match a raw NUL-separated `compatible` list of `len` bytes. An entry equal to an accepted version gives DC_GREEN, an
 * entry that only starts with the family gives DC_YELLOW, otherwise DC_RED with *c == NULL. The first row in table order
 * that matches wins. A trailing fragment with no NUL before `len` is not an entry. Returns 0. */
int devcomp_match(const char *compat_list, u32 len, const struct devcomp **c, u32 *colour);

#endif
