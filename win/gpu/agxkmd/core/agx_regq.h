// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* RtlQueryRegistryValues tables built from a descriptor list. The table size is derived from the list (n values + 1 optional REG_SZ entry + 1 terminating zero entry), so adding a value can never
 * leave the table without its terminator (bugcheck 0x7E in DriverEntry when q[40] held 39 values + RenderBase). The including file provides the WDK types (ntddk.h) or, in the host test, stand-ins. */
#ifndef AGX_REGQ_H
#define AGX_REGQ_H

#include <stddef.h>

struct agx_regq_dw {
    PCWSTR name;
    size_t off; /* byte offset of the ULONG in the destination structure */
};

/* The exact table length for a descriptor array: every value, the REG_SZ entry, the terminator. */
#define AGX_REGQ_SLOTS(dw) (sizeof(dw) / sizeof((dw)[0]) + 2)
#define AGX_REGQ_SLOTS_NOSTR(dw) (sizeof(dw) / sizeof((dw)[0]) + 1) /* a table without the REG_SZ entry */
#define AGX_REGQ_COUNT(dw) ((unsigned)(sizeof(dw) / sizeof((dw)[0])))

/* Fills q[0..qcap): the first ndw DWORD descriptors, then (str_name != NULL) one REG_SZ entry into str_ctx, then the zero terminator. Returns the number of live entries, or 0xffffffff when the table is
 * too small (the table is then all zero, so a query reads nothing). The whole table is zeroed first: the terminator exists by construction. */
static inline unsigned agx_regq_build(RTL_QUERY_REGISTRY_TABLE *q, unsigned qcap, const struct agx_regq_dw *dw, unsigned ndw, void *base, PCWSTR str_name, void *str_ctx)
{
    unsigned n;
    unsigned live = ndw + (str_name != NULL ? 1u : 0u);

    RtlZeroMemory(q, (size_t)qcap * sizeof q[0]);
    if (live + 1u > qcap)
        return 0xffffffffu;
    for (n = 0; n < ndw; n++) {
        q[n].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
        q[n].Name = (PWSTR)dw[n].name;
        q[n].EntryContext = (PUCHAR)base + dw[n].off;
        q[n].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    }
    if (str_name != NULL) {
        q[n].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
        q[n].Name = (PWSTR)str_name;
        q[n].EntryContext = str_ctx;
        q[n].DefaultType = (REG_SZ << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
        n++;
    }
    return n; /* q[n] is the zero terminator */
}

#endif
