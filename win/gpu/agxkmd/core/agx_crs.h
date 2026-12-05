/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The resource list of the GPU0 node as a few compact P-LOG records (task H, Q-H4). Pure: no OS include beyond agx_os.h, no libc formatter (the core's formatting is agx_log; this builds
 * the record text itself so that ONE record can carry the whole list). The glue converts every CM_PARTIAL_RESOURCE_DESCRIPTOR of the translated and of the raw list (same index = same
 * resource, the PnP manager keeps the order of the _CRS: that is the claim the log answers) into a struct agx_crs_pair and calls agx_crs_log at the start and again in the summary.
 *
 * Record text (prefix "agxsys: crs <tag> ", tag = "start" / "summary"): one item per resource, in _CRS order, separated by spaces:
 *   M<k> <start>+<len>             a memory window (hex);   I<k> v<vector> L<level> a<affinity hex> f<flags hex> s<share> g<group>   an interrupt (vector / level / group decimal).
 * Every value is printed as `translated` when the raw descriptor has the same value, else `translated/raw`. Other resource types print `X<k> t<type>`. A record holds as many items as fit in 183
 * characters; the next record continues the list with the same prefix and the next item number, so the 1-window + 3-interrupt list of the GPU0 node is ONE record. */
#ifndef AGX_CRS_H
#define AGX_CRS_H

#include <stddef.h>
#include <stdint.h>
#include "agx_os.h"

#define AGX_CRS_MEMORY 1u    /* CmResourceTypeMemory */
#define AGX_CRS_INTERRUPT 2u /* CmResourceTypeInterrupt */
#define AGX_CRS_REC 184u     /* AGX_LOGBUF_TEXT: a record's text buffer, NUL included */

struct agx_crs_res {
    uint32_t type;                 /* AGX_CRS_MEMORY / AGX_CRS_INTERRUPT / other (the CM_RESOURCE type value) */
    uint32_t share;                /* ShareDisposition */
    uint32_t flags;                /* Flags (CM_RESOURCE_INTERRUPT_LATCHED = 1 ...) */
    uint32_t vector, level, group; /* interrupt */
    uint64_t affinity;             /* interrupt */
    uint64_t start, len;           /* memory */
};
struct agx_crs_pair {
    struct agx_crs_res tr, raw;
};

/* Formats the list into records of at most AGX_CRS_REC bytes (NUL-terminated); returns the number of records (0 when n is 0 or maxrec is 0). Items that do not fit in maxrec records are cut off and
 * the last record ends in " +<count> more". */
unsigned agx_crs_format(const struct agx_crs_pair *p, unsigned n, const char *tag, char rec[][AGX_CRS_REC], unsigned maxrec);
/* agx_log of every record of agx_crs_format, one line each. Returns the record count. */
unsigned agx_crs_log(agx_os *os, const char *tag, const struct agx_crs_pair *p, unsigned n);

#endif
