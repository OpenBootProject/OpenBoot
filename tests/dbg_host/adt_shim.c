// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The subset of the ADT API (adt.h, implemented in rust/src/adt.rs on the target) that tz_map.c uses, over the plain ADT bytes of `adt`, for the host
 * tests. Offsets are byte offsets, as in the Rust code: a node's offset is its header, a property's offset is its 32-byte name. No bounds checks:
 * the test ADTs are whole. */
#include <stdint.h>
#include <string.h>
#include "adt.h"

extern void *adt;

u32 adt_shim_size; /* the size of the ADT being read: a read past it gives 0, as the Rust code's bounds checks give an error */

static u32 rd32(const void *a, int off)
{
    u32 v;

    if (off < 0 || (u32)off + 4 > adt_shim_size)
        return 0;
    memcpy(&v, (const u8 *)a + off, 4);
    return v;
}

static int skip_props(const void *a, int off)
{
    u32 n = rd32(a, off);

    off += 8;
    while (n--)
        off += 36 + ((rd32(a, off + 32) & 0x7fffffff) + 3) / 4 * 4;
    return off;
}

static int skip_node(const void *a, int off)
{
    u32 c = rd32(a, off + 4);

    off = skip_props(a, off);
    while (c--)
        off = skip_node(a, off);
    return off;
}

int adt_get_property_count(const void *a, int node)
{
    return (int)rd32(a, node);
}

int adt_first_property_offset(const void *a, int node)
{
    (void)a;
    return node + 8;
}

int adt_next_property_offset(const void *a, int off)
{
    return off + 36 + ((rd32(a, off + 32) & 0x7fffffff) + 3) / 4 * 4;
}

int adt_get_child_count(const void *a, int node)
{
    return (int)rd32(a, node + 4);
}

int adt_first_child_offset(const void *a, int node)
{
    return skip_props(a, node);
}

int adt_next_sibling_offset(const void *a, int node)
{
    return skip_node(a, node);
}

const void *adt_getprop(const void *a, int node, const char *name, u32 *lenp)
{
    int off = node + 8;

    for (u32 n = rd32(a, node); n; n--, off = adt_next_property_offset(a, off))
        if ((u32)off + 36 <= adt_shim_size && !strncmp((const char *)a + off, name, 32)) {
            if (lenp)
                *lenp = rd32(a, off + 32) & 0x7fffffff;
            return (const u8 *)a + off + 36;
        }
    return NULL;
}

const char *adt_get_name(const void *a, int node)
{
    return adt_getprop(a, node, "name", NULL);
}

static int child_named(const void *a, int node, const char *name, int len)
{
    int c = adt_first_child_offset(a, node);

    for (int n = adt_get_child_count(a, node); n; n--, c = skip_node(a, c)) {
        const char *nm = (u32)c < adt_shim_size ? adt_get_name(a, c) : NULL;

        if (nm && !strncmp(nm, name, len) && !nm[len])
            return c;
    }
    return -1;
}

int adt_path_offset(const void *a, const char *path)
{
    int node = 0;

    while (*path == '/')
        path++;
    while (*path) {
        const char *e = path;

        while (*e && *e != '/')
            e++;
        node = child_named(a, node, path, (int)(e - path));
        if (node < 0)
            return -1;
        path = e;
        while (*path == '/')
            path++;
    }
    return node;
}
