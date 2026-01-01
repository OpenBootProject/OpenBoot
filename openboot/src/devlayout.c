/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "devlayout.h"
#include "adt.h"
#include <string.h>

static int get_u64(const void *adt, int node, const char *name, u64 *out)
{
    u32 len = 0;
    const void *p = adt_getprop(adt, node, name, &len);

    if (!p)
        return DL_E_NOPROP;
    if (len != 8)
        return DL_E_FORMAT;
    memcpy(out, p, 8);
    return DL_OK;
}

int dl_dram_from_boot_args(u64 phys_base, u64 mem_size_actual, u64 *base, u64 *end)
{
    u64 b;

    if (!base || !end)
        return DL_E_ARG;
    if (!phys_base || !mem_size_actual)
        return DL_E_RANGE;
    b = phys_base & ~((1ULL << 32) - 1);
    if (b + mem_size_actual < b)
        return DL_E_RANGE;
    *base = b;
    *end = b + mem_size_actual;
    return DL_OK;
}

int dl_dram_from_adt(const void *adt, u64 *base, u64 *end)
{
    int node, r;
    u64 b, s;

    if (!adt || !base || !end)
        return DL_E_ARG;
    node = adt_path_offset(adt, "/chosen");
    if (node < 0)
        return DL_E_NOPROP;
    if ((r = get_u64(adt, node, "dram-base", &b)) != DL_OK || (r = get_u64(adt, node, "dram-size", &s)) != DL_OK)
        return r;
    if (!b || !s || b + s < b)
        return DL_E_RANGE;
    *base = b;
    *end = b + s;
    return DL_OK;
}

int dl_dram_window(const void *adt, u64 phys_base, u64 mem_size_actual, u64 *base, u64 *end, int *source)
{
    int rc;

    if (!base || !end || !source)
        return DL_E_ARG;
    rc = dl_dram_from_adt(adt, base, end);
    if (rc == DL_OK) {
        *source = DL_DRAM_ADT;
        return DL_OK;
    }
    rc = dl_dram_from_boot_args(phys_base, mem_size_actual, base, end);
    if (rc == DL_OK)
        *source = DL_DRAM_BOOT_ARGS;
    return rc;
}

int dl_dram_check(u64 base, u64 end, u64 max_end)
{
    const u64 gib = 1ULL << 30;

    if (base & (gib - 1) || end & (gib - 1))
        return DL_E_FORMAT;
    if (!base || end <= base || end > max_end)
        return DL_E_RANGE;
    return DL_OK;
}

int dl_aic_base(const void *adt, u64 *addr)
{
    int io, aic;
    u32 len = 0, cells = 0, i;
    const u8 *reg, *rng;

    if (!adt || !addr)
        return DL_E_ARG;
    io = adt_path_offset(adt, "/arm-io");
    aic = adt_path_offset(adt, "/arm-io/aic");
    if (io < 0 || aic < 0)
        return DL_E_NOPROP;
    reg = adt_getprop(adt, aic, "reg", &len);
    if (!reg)
        return DL_E_NOPROP;
    if (len < 16)
        return DL_E_FORMAT;
    for (i = 0; i < 2; i++) {
        const void *c = adt_getprop(adt, io, i ? "#size-cells" : "#address-cells", &len);

        if (!c)
            return DL_E_NOPROP;
        if (len != 4)
            return DL_E_FORMAT;
        memcpy(&cells, c, 4);
        if (cells != 2)
            return DL_E_FORMAT;
    }
    rng = adt_getprop(adt, io, "ranges", &len);
    if (!rng)
        return DL_E_NOPROP;
    if (len % 24)
        return DL_E_FORMAT;
    {
        u64 off;

        memcpy(&off, reg, 8);
        for (i = 0; i < len / 24; i++) {
            u64 child, parent, size;

            memcpy(&child, rng + 24 * i, 8);
            memcpy(&parent, rng + 24 * i + 8, 8);
            memcpy(&size, rng + 24 * i + 16, 8);
            if (off >= child && off - child < size) {
                if (parent + (off - child) < parent)
                    return DL_E_RANGE;
                *addr = parent + (off - child);
                return DL_OK;
            }
        }
    }
    return DL_E_RANGE;
}

static bool is_cpu_name(const char *n)
{
    if (!n || n[0] != 'c' || n[1] != 'p' || n[2] != 'u' || n[3] < '0' || n[3] > '9')
        return false;
    for (n += 3; *n; n++)
        if (*n < '0' || *n > '9')
            return false;
    return true;
}

int dl_cpu_topology(const void *adt, struct dl_topology *t)
{
    int cpus, node, rc;
    u32 n, i;

    if (!adt || !t)
        return DL_E_ARG;
    dl_topo_init(t);
    cpus = adt_path_offset(adt, "/cpus");
    if (cpus < 0)
        return DL_E_NOPROP;
    n = (u32)adt_get_child_count(adt, cpus);
    node = adt_first_child_offset(adt, cpus);
    for (i = 0; i < n; i++, node = adt_next_sibling_offset(adt, node)) {
        u32 len = 0, reg;
        const void *p;

        if (!is_cpu_name(adt_get_name(adt, node)))
            continue;
        p = adt_getprop(adt, node, "reg", &len);
        if (!p)
            return DL_E_NOPROP;
        if (len != 4)
            return DL_E_FORMAT;
        memcpy(&reg, p, 4);
        rc = dl_topo_add(t, reg);
        if (rc != DL_OK)
            return rc;
    }
    return dl_topo_finish(t);
}

u32 dl_cpu_mask_shift(const struct dl_topology *t, u32 cluster, u32 core)
{
    if (!t || cluster >= t->cluster_count || core >= t->max_cores_per_cluster)
        return 0xffffffffu;
    return cluster * t->max_cores_per_cluster + core;
}

int dl_ranges_overlap(const struct dl_range *r, u32 n, u32 *a, u32 *b)
{
    u32 i, j;

    if (!r || !a || !b)
        return -1;
    for (i = 0; i < n; i++)
        if (!r[i].size || r[i].base + r[i].size < r[i].base)
            return -1;
    for (i = 0; i < n; i++)
        for (j = i + 1; j < n; j++)
            if (r[i].base < r[j].base + r[j].size && r[j].base < r[i].base + r[i].size) {
                *a = i;
                *b = j;
                return 1;
            }
    return 0;
}

/* ---- the early fixed regions (rule A, see devlayout.h) ---- */

static u64 align_down(u64 v, u64 a)
{
    return v & ~(a - 1);
}

static bool parse_region_id(const char *name, u32 *id)
{
    u32 v = 0;

    if (strncmp(name, "region-id-", 10))
        return false;
    name += 10;
    if (!*name)
        return false;
    for (; *name; name++) {
        if (*name < '0' || *name > '9' || v > 0x0fffffffu)
            return false;
        v = v * 10 + (u32)(*name - '0');
    }
    *id = v;
    return true;
}

int dl_carveout_region(const void *adt, u32 id, u64 *base, u64 *size)
{
    char name[24] = "region-id-";
    char digits[12];
    u32 n = 0, len = 0, p = 10;
    int node;
    const void *rec;
    u64 b, s;

    if (!adt || !base || !size)
        return DL_E_ARG;
    node = adt_path_offset(adt, "/chosen/carveout-memory-map");
    if (node < 0)
        return DL_E_NOPROP;
    do {
        digits[n++] = (char)('0' + id % 10);
        id /= 10;
    } while (id);
    while (n)
        name[p++] = digits[--n];
    name[p] = 0;
    rec = adt_getprop(adt, node, name, &len);
    if (!rec)
        return DL_E_NOPROP;
    if (len != 16)
        return DL_E_FORMAT;
    memcpy(&b, rec, 8);
    memcpy(&s, (const u8 *)rec + 8, 8);
    if (!s || b + s < b)
        return DL_E_RANGE;
    *base = b;
    *size = s;
    return DL_OK;
}

int dl_carveout_hit(const void *adt, u64 base, u64 size, u32 *id)
{
    int node;

    if (!adt || !id)
        return DL_E_ARG;
    if (!size || base + size < base)
        return DL_E_RANGE;
    node = adt_path_offset(adt, "/chosen/carveout-memory-map");
    if (node < 0)
        return DL_E_NOPROP;
    ADT_FOREACH_PROPERTY(adt, node, prop)
    {
        u32 rid;
        u64 b, s;

        if (!parse_region_id(prop->name, &rid))
            continue;
        if ((prop->size & 0x7fffffffu) != 16)
            return DL_E_FORMAT;
        memcpy(&b, prop->value, 8);
        memcpy(&s, prop->value + 8, 8);
        if (!s || b + s < b)
            return DL_E_RANGE;
        if (base < b + s && b < base + size) {
            *id = rid;
            return 1;
        }
    }
    return 0;
}

int dl_early_regions(const void *adt, u64 fallback_dram_top, struct dl_early *out)
{
    u64 b = 0, s = 0, db = 0, de = 0, anchor, lo;
    int r;

    if (!adt || !out)
        return DL_E_ARG;
    memset(out, 0, sizeof(*out));
    if (dl_dram_from_adt(adt, &db, &de) != DL_OK) {
        db = 0;
        de = fallback_dram_top;
    }
    r = dl_carveout_region(adt, DL_ISLAND_REGION_ID, &b, &s);
    if (r == DL_OK) {
        if (s < DL_DBG_FROM_ANCHOR)
            return DL_E_RANGE;
        anchor = b + s;
        lo = b;
        out->source = DL_PLACE_ISLAND;
    } else if (r == DL_E_NOPROP) {
        if (!de)
            return DL_E_NOPROP;
        anchor = de;
        lo = db;
        out->source = DL_PLACE_DRAM_TOP;
    } else {
        return r;
    }
    if (anchor < DL_DBG_FROM_ANCHOR)
        return DL_E_RANGE;
    out->anchor = anchor;
    out->lifeline_log_base = align_down(anchor - DL_LIFELINE_FROM_ANCHOR, DL_LIFELINE_ALIGN);
    out->dbg_base = align_down(anchor - DL_DBG_FROM_ANCHOR, DL_DBG_ALIGN);
    /* the block must lie above the start of what it is placed in, with the 64 KiB bounce buffer below the log */
    if (out->dbg_base < lo || out->lifeline_log_base - 0x10000 < lo)
        return DL_E_RANGE;
    out->dram_base = db;
    out->dram_end = de;
    return DL_OK;
}

int dl_early_validate(const struct dl_early *e, u64 image_base, u64 image_size, u64 fd_base, u32 *a, u32 *b)
{
    struct dl_range r[4];
    u32 i, j, n = 0, idx[4];
    int rc;

    if (!e || !a || !b)
        return DL_E_ARG;
    *a = *b = 0xffffffffu;
    if (!e->dram_end || fd_base < e->dram_base || fd_base >= e->dram_end)
        return DL_E_RANGE;
    if (e->lifeline_log_base - 0x10000 < e->dram_base || e->lifeline_log_base + 0x10000 > e->dram_end || e->dbg_base < e->dram_base ||
        e->dbg_base + DL_DBG_SIZE > e->dram_end)
        return DL_E_RANGE;
    idx[n] = 0;
    r[n++] = (struct dl_range){"lifeline", e->lifeline_log_base - 0x10000, DL_LIFELINE_REGION_SIZE};
    idx[n] = 1;
    r[n++] = (struct dl_range){"dbg", e->dbg_base, DL_DBG_SIZE};
    if (image_size) { /* 0: the image has no address in DRAM to compare (a virtual link address) */
        idx[n] = 2;
        r[n++] = (struct dl_range){"image", image_base, image_size};
    }
    idx[n] = 3;
    r[n++] = (struct dl_range){"fd", fd_base, e->dram_end - fd_base};
    rc = dl_ranges_overlap(r, n, &i, &j);
    if (rc == 0)
        return DL_OK;
    if (rc == 1) {
        *a = idx[i];
        *b = idx[j];
    }
    return DL_E_RANGE;
}
