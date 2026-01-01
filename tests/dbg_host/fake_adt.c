// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "adt.h"
#include "fake_adt.h"

#define ARM_IO 1000

static const struct fake_adt_node *nodes;
static u32 n_nodes;

const void *fake_adt_set(const struct fake_adt_node *n, u32 count)
{
    nodes = n;
    n_nodes = count;
    return n;
}

static const struct fake_adt_node *node_of(int off)
{
    return off >= 1 && (u32)off <= n_nodes ? &nodes[off - 1] : NULL;
}

int adt_path_offset_trace(const void *a, const char *path, int *offsets)
{
    int off = -1, i = 0;

    if (!strcmp(path, "/arm-io")) {
        off = ARM_IO;
    } else if (!strncmp(path, "/arm-io/", 8)) {
        for (u32 k = 0; k < n_nodes; k++)
            if (!strcmp(nodes[k].name, path + 8))
                off = (int)k + 1;
        if (off < 0)
            return -1;
    } else {
        return -1;
    }
    if (offsets) {
        offsets[i++] = ARM_IO;
        if (off != ARM_IO)
            offsets[i++] = off;
        offsets[i] = 0;
    }
    return off;
}

int adt_path_offset(const void *a, const char *path)
{
    return adt_path_offset_trace(a, path, NULL);
}

int adt_get_reg(const void *a, int *path, const char *prop, int idx, u64 *addr, u64 *size)
{
    int n = 0;
    const struct fake_adt_node *node;

    if (strcmp(prop, "reg") || !path || !*path)
        return -1;
    while (path[n])
        n++;
    node = node_of(path[n - 1]);
    if (!node || idx < 0 || (u32)idx >= node->nregs)
        return -1;
    if (addr)
        *addr = node->reg[idx][0];
    if (size)
        *size = node->reg[idx][1];
    return 0;
}

const char *adt_get_name(const void *a, int off)
{
    const struct fake_adt_node *node = node_of(off);

    return node ? node->name : "arm-io";
}

int adt_get_child_count(const void *a, int off)
{
    return off == ARM_IO ? (int)n_nodes : 0;
}

int adt_first_child_offset(const void *a, int off)
{
    return off == ARM_IO && n_nodes ? 1 : -1;
}

int adt_next_sibling_offset(const void *a, int off)
{
    return off >= 1 && (u32)off < n_nodes ? off + 1 : -1;
}
