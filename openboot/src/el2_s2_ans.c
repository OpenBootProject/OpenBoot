/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The real ANS and SART pages leave the guest's stage 2. Kept out of el2_stage2.c so the host groups that
 * link the pure tables need no ADT. */

#include "adt.h"
#include "el2_stage2.h"

#define PAGE_BYTES 0x1000ULL
#define PATH_MAX_NODES 8 /* offsets of a path to a child of /arm-io, and the 0 that ends it */

static u64 page_down(u64 v)
{
    return v & ~(PAGE_BYTES - 1);
}

static u64 page_up(u64 v)
{
    return page_down(v + PAGE_BYTES - 1);
}

/* The name of the first child of /arm-io but self whose reg overlaps the pages [lo, hi), or NULL. io_path is the trace of /arm-io. */
static const char *shared_with(const void *adt, const int *io_path, int self, u64 lo, u64 hi)
{
    int path[PATH_MAX_NODES] = {0};
    int depth = 0, node;

    while (io_path[depth] && depth < PATH_MAX_NODES - 2) {
        path[depth] = io_path[depth];
        depth++;
    }
    node = path[depth - 1];
    ADT_FOREACH_CHILD(adt, node)
    {
        u64 b, sz;

        if (node == self)
            continue;
        path[depth] = node;
        path[depth + 1] = 0;
        for (int i = 0; adt_get_reg(adt, path, "reg", i, &b, &sz) == 0; i++)
            if (sz && page_down(b) < hi && page_up(b + sz) > lo)
                return adt_get_name(adt, node);
    }
    return NULL;
}

/* Every reg of /arm-io/<name>: reported, then unmapped. False when the node is missing or a page could not be unmapped. */
static bool unmap_node(struct el2_s2 *s, const void *adt, const int *io_path, const char *name, el2_s2_ans_report_fn report,
                       void *ctx, u32 *pages, int max_reg)
{
    char full[48] = "/arm-io/";
    int path[PATH_MAX_NODES] = {0};
    int self;
    u64 b, sz;
    u32 len = 8;

    for (u32 i = 0; name[i] && len < sizeof full - 1; i++)
        full[len++] = name[i];
    full[len] = 0;
    self = adt_path_offset_trace(adt, full, path);
    if (self < 0)
        return false;
    for (int i = 0; (max_reg < 0 || i < max_reg) && adt_get_reg(adt, path, "reg", i, &b, &sz) == 0; i++) {
        u64 lo = page_down(b), hi = page_up(b + sz);

        if (!sz)
            continue;
        if (report)
            report(ctx, lo, hi - lo, shared_with(adt, io_path, self, lo, hi));
        for (u64 ipa = lo; ipa < hi; ipa += PAGE_BYTES) {
            int r = el2_s2_unmap_page(s, ipa);

            if (r < 0)
                return false;
            *pages += (u32)r;
        }
    }
    return true;
}

u32 el2_s2_unmap_ans_report(struct el2_s2 *s, const void *adt, el2_s2_ans_report_fn report, void *ctx)
{
    int io_path[PATH_MAX_NODES] = {0};
    u32 pages = 0;

    if (adt_path_offset_trace(adt, "/arm-io", io_path) < 0 || !unmap_node(s, adt, io_path, "ans", report, ctx, &pages, -1) ||
        !unmap_node(s, adt, io_path, "sart-ans", report, ctx, &pages, -1))
        return EL2_S2_ANS_FAILED;
    return pages;
}

u32 el2_s2_unmap_ans(struct el2_s2 *s, const void *adt)
{
    return el2_s2_unmap_ans_report(s, adt, NULL, NULL);
}

/* "dart-usb<N>" into buf (N below 8) */
static void usbpt_dart_name(char *buf, u32 drd)
{
    const char *p = "dart-usb";
    u32 i = 0;

    for (; p[i]; i++)
        buf[i] = p[i];
    buf[i++] = (char)('0' + drd);
    buf[i] = 0;
}

u32 el2_s2_unmap_usbpt_dart(struct el2_s2 *s, const void *adt, u32 ports)
{
    return el2_s2_unmap_usbpt_dart_report(s, adt, ports, NULL, NULL);
}

u32 el2_s2_unmap_usbpt_dart_report(struct el2_s2 *s, const void *adt, u32 ports, el2_s2_ans_report_fn report, void *ctx)
{
    int io_path[PATH_MAX_NODES] = {0};
    u32 pages = 0;

    if (adt_path_offset_trace(adt, "/arm-io", io_path) < 0)
        return EL2_S2_ANS_FAILED;
    for (u32 drd = 0; drd < 8; drd++) {
        char name[12];

        if (!(ports & (1u << drd)))
            continue;
        usbpt_dart_name(name, drd);
        /* the DART's own register blocks only: reg[0] and reg[1]; reg[2] and reg[3] are shared blocks the other DARTs live in */
        if (!unmap_node(s, adt, io_path, name, report, ctx, &pages, 2))
            return EL2_S2_ANS_FAILED;
    }
    return pages;
}

u32 el2_s2_unmap_named(struct el2_s2 *s, const void *adt, const char *name, int max_reg)
{
    int io_path[PATH_MAX_NODES] = {0};
    u32 pages = 0;

    if (adt_path_offset_trace(adt, "/arm-io", io_path) < 0 || !unmap_node(s, adt, io_path, name, NULL, NULL, &pages, max_reg))
        return EL2_S2_ANS_FAILED;
    return pages;
}

bool el2_s2_usbpt_dart_private(const void *adt, u32 drd)
{
    char full[48] = "/arm-io/";
    char name[12];
    int io_path[PATH_MAX_NODES] = {0}, path[PATH_MAX_NODES] = {0};
    int self;
    u64 b, sz;
    u32 len = 8;

    usbpt_dart_name(name, drd);
    for (u32 i = 0; name[i]; i++)
        full[len++] = name[i];
    full[len] = 0;
    if (adt_path_offset_trace(adt, "/arm-io", io_path) < 0)
        return false;
    self = adt_path_offset_trace(adt, full, path);
    if (self < 0)
        return false;
    for (int i = 0; i < 2; i++) {
        if (adt_get_reg(adt, path, "reg", i, &b, &sz) || !sz)
            return false;
        if (shared_with(adt, io_path, self, page_down(b), page_up(b + sz)))
            return false;
    }
    return true;
}
