/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See ob_layout.h. The first code of the boot that touches DRAM outside the image: it must not assume the M5 Pro's addresses. */

#include "ob_layout.h"
#include "devlayout.h"
#include "earlybuf.h"
#include "el2_stage2.h"
#include "fdpkg.h"
#include "lifeline.h"
#include "devtable.h"
#include "soc.h"
#include "adt.h"
#include "dbg/dbg_region.h"
#include "uefi_launch.h"
#include "utils.h"

struct ob_layout ob_layout; /* bss: state OB_LAYOUT_PENDING until ob_layout_resolve */

_Static_assert(DL_LIFELINE_REGION_SIZE == LIFELINE_REGION_SIZE, "devlayout.h and lifeline.h agree on the lifeline region");
_Static_assert(DL_DBG_SIZE == DBG_REGION_SIZE, "devlayout.h and dbg_region.h agree on the debug region");

#ifdef DBG_HOST
#define barrier() __sync_synchronize()
#else
#define barrier() __asm__ volatile("dmb sy" ::: "memory")
#endif

/* Publish ob_layout to the cores that read it with the MMU off (the debug core, the secondaries: dbg_core.c, el2_stage2.h). Resolve runs MMU-off on the
 * raw-EL2 path, so the stores already reach DRAM there and this is a no-op in effect; with caches on (an MMU-on caller, e.g. the obsolete SPTM path) the
 * line would otherwise stay dirty in this core's cache and an MMU-off reader would see stale bss zero (debug region at address 0). Clean every line of the
 * struct to the point of coherency (dc cvac + dsb sy). */
static void publish(void)
{
#ifndef DBG_HOST
    const u8 *p = (const u8 *)&ob_layout;
    u64 i;

    for (i = 0; i < sizeof ob_layout; i += 64)
        __asm__ volatile("dc cvac, %0" ::"r"(p + i) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* The device descriptor of the maintainer's SoC (chip-id of /chosen, T6050/T6051, looked up in the device table), read straight from the ADT so it does
 * not depend on the derivation that may have failed (get_device_info reads chip_id much later). NULL = chip-id unreadable, no descriptor or none
 * with a [layout]: the fallback is then NOT taken and the refusal stays. */
static const struct devtable_entry *fallback_descriptor(const void *adt)
{
    int chosen;
    u32 id, len = 0;
    const u8 *p;
    const struct devtable_entry *e;

    if (!adt)
        return NULL;
    chosen = adt_path_offset(adt, "/chosen");
    if (chosen < 0)
        return NULL;
    p = adt_getprop(adt, chosen, "chip-id", &len);
    if (!p || len != 4)
        return NULL;
    id = (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
    e = devtable_find_chip(id);
    return e && (e->have & DEVTABLE_HAVE_LAYOUT) ? e : NULL;
}

static struct earlybuf early; /* what the console wrote before the lifeline address was known */

static const char *const range_name[4] = {"the lifeline region", "the debug region", "the image", "the firmware window"};

void ob_layout_early_write(const void *buf, size_t len)
{
    if (ob_layout.state == OB_LAYOUT_PENDING)
        earlybuf_put(&early, buf, len);
}

static void flush_sink(const void *p, size_t n)
{
    lifeline_log_write(p, n);
}

static void fail(int rc, const char *what, u32 a, u32 b, u32 carveout)
{
    ob_layout.fail_carveout = carveout;
    ob_layout.fail_rc = rc;
    ob_layout.fail_what = what;
    earlybuf_init(&early); /* nothing will ever be written: drop what was held */
    ob_layout.fail_a = a;
    ob_layout.fail_b = b;
    ob_layout.state = OB_LAYOUT_FAILED;
    publish();
}

/* The derivation failed (*what says why). On a SoC whose descriptor carries a [layout] only (the maintainer's M5 Pro): install the descriptor's known-good layout (devices/t6050/j716s.toml) provided they pass the same
 * overlap guard against the image and the firmware window; the console line is printed by ob_layout_enforce. 1 = installed, 0 = not (the caller refuses). */
static int try_m5_constants(const void *adt, const char *what, u64 img_base, u64 img_size, u64 fd_base, u32 fd_source, enum fdpkg_rc fd_rc)
{
    struct dl_early e;
    u32 a, b;
    const struct devtable_entry *d = fallback_descriptor(adt);

    if (!d)
        return 0;
    e.source = DL_PLACE_ISLAND;
    e.anchor = d->island_anchor;
    e.lifeline_log_base = d->lifeline_log_base;
    e.dbg_base = d->dbg_base;
    e.dram_base = d->dram_base;
    e.dram_end = d->dram_end;
    if (img_base < e.dram_base || img_base + img_size > e.dram_end)
        img_size = 0;
    if (dl_early_validate(&e, img_base, img_size, fd_base, &a, &b) != DL_OK)
        return 0;
    ob_layout.dram_base = e.dram_base;
    ob_layout.dram_end = e.dram_end;
    ob_layout.dram_source = DL_DRAM_ADT;
    ob_layout.source = DL_PLACE_ISLAND;
    ob_layout.anchor = e.anchor;
    ob_layout.lifeline_log_base = e.lifeline_log_base;
    ob_layout.dbg_base = e.dbg_base;
    ob_layout.fd_base = fd_base;
    ob_layout.fd_source = fd_source;
    ob_layout.fd_rc = (u32)fd_rc;
    ob_layout.fallback_why = what;
    barrier();
    ob_layout.state = OB_LAYOUT_READY;
    publish();
    earlybuf_drain(&early, flush_sink);
    return 1;
}

void ob_layout_resolve(const void *adt, u64 phys_base, u64 mem_size, u64 image_base, u64 image_size, const void *pkg, u64 pkg_avail)
{
    struct dl_early e;
    u64 fd_base = UEFI_FD_BASE_DEFAULT;
    u32 fd_source = OB_FD_FROM_DEFAULT;
    enum fdpkg_rc fd_rc = FDPKG_ABSENT;
    u64 img_base = image_base, img_size = image_size;
    u32 a = 0xffffffffu, b = 0xffffffffu, id = 0;
    u64 dram_base = 0, dram_end = 0;
    int dram_source = 0;
    const char *what;
    int rc;

    /* Must run with the MMU off (raw EL2: before init_cpu): the debug core and the secondaries read ob_layout MMU-off. publish() also cleans the lines
     * for a caller with caches on. */

    /* A5: the FD of this image runs at the base its package header names; no readable header leaves the M5 Pro's fallback */
    if (pkg) {
        u64 hb = 0;

        fd_rc = fdpkg_peek_fd_base(pkg, pkg_avail, &hb);
        if (fd_rc == FDPKG_OK) {
            fd_base = hb;
            fd_source = OB_FD_FROM_HEADER;
        }
    }

    rc = dl_early_regions(adt, phys_base + mem_size, &e);
    if (rc != DL_OK) {
        what = "the ADT gives no usable load island (region-id-45) or DRAM top to place the lifeline log and the debug region against";
        if (try_m5_constants(adt, what, img_base, img_size, fd_base, fd_source, fd_rc))
            return;
        fail(rc, what, a, b, 0xffffffffu);
        return;
    }
    /* A3/A4: the DRAM window from /chosen dram-base + dram-size. boot_args are NOT a source here: their DRAM end is base + mem_size_actual, which is only
     * computed in get_device_info (after this), and mem_size is not that value; 0 makes the boot_args fallback refuse instead of mapping a short window.
     * Stage 2 holds one level-2 table per GiB up to EL2_S2_MAX_DRAM_END, so a bigger DRAM is refused here, not mapped wrongly. */
    rc = dl_dram_window(adt, phys_base, 0, &dram_base, &dram_end, &dram_source);
    if (rc != DL_OK) {
        what = "the ADT has no DRAM window (/chosen dram-base, dram-size) and boot_args alone cannot give one this early (mem_size_actual is not known yet)";
        if (try_m5_constants(adt, what, img_base, img_size, fd_base, fd_source, fd_rc))
            return;
        fail(rc, what, a, b, 0xffffffffu);
        return;
    }
    rc = dl_dram_check(dram_base, dram_end, EL2_S2_MAX_DRAM_END);
    if (rc != DL_OK) {
        what = "the DRAM window is not 1 GiB aligned or is larger than the stage-2 tables of this image hold (EL2_S2_MAX_DRAM_END)";
        if (try_m5_constants(adt, what, img_base, img_size, fd_base, fd_source, fd_rc))
            return;
        fail(rc, what, a, b, 0xffffffffu);
        return;
    }
    if (e.source == DL_PLACE_DRAM_TOP) {
        /* the fallback block is at the top of DRAM, where another device's carveouts may live: a hit means it is not free */
        rc = dl_carveout_hit(adt, e.lifeline_log_base - 0x10000, DL_LIFELINE_REGION_SIZE, &id);
        if (rc == 0)
            rc = dl_carveout_hit(adt, e.dbg_base, DL_DBG_SIZE, &id);
        if (rc == 1) {
            what = "the block at the top of DRAM lies inside a carveout of the ADT";
            if (try_m5_constants(adt, what, img_base, img_size, fd_base, fd_source, fd_rc))
                return;
            fail(DL_E_RANGE, what, a, b, id);
            return;
        }
    }
    /* the image is checked where it is an address of DRAM (raw EL2: identity mapped, image_base = the physical load base _start_c is given); a virtual
     * link address names nothing to compare */
    if (img_base < e.dram_base || img_base + img_size > e.dram_end)
        img_size = 0;
    rc = dl_early_validate(&e, img_base, img_size, fd_base, &a, &b);
    if (rc != DL_OK) {
        what = "the early regions overlap each other, the image or the firmware window";
        if (try_m5_constants(adt, what, image_base, image_size, fd_base, fd_source, fd_rc))
            return;
        fail(rc, what, a, b, 0xffffffffu);
        return;
    }
    ob_layout.dram_base = dram_base;
    ob_layout.dram_end = dram_end;
    ob_layout.dram_source = (u32)dram_source;
    ob_layout.source = (u32)e.source;
    ob_layout.anchor = e.anchor;
    ob_layout.lifeline_log_base = e.lifeline_log_base;
    ob_layout.dbg_base = e.dbg_base;
    ob_layout.fd_base = fd_base;
    ob_layout.fd_source = fd_source;
    ob_layout.fd_rc = (u32)fd_rc;
    barrier();
    ob_layout.state = OB_LAYOUT_READY;
    publish();
    earlybuf_drain(&early, flush_sink);
}

void ob_layout_enforce(void)
{
    if (ob_layout.state == OB_LAYOUT_PENDING) {
        printf("layout: not resolved\n"); /* cannot happen: _start_c resolves first */
        return;
    }
    if (ob_layout.state == OB_LAYOUT_READY && ob_layout.fallback_why) {
        printf("layout: derivation failed (%s), using the M5 Pro constants\n", ob_layout.fallback_why);
        printf("layout: lifeline log 0x%lx, debug region 0x%lx, DRAM 0x%lx..0x%lx, firmware base 0x%lx\n", ob_layout.lifeline_log_base, ob_layout.dbg_base,
               ob_layout.dram_base, ob_layout.dram_end, ob_layout.fd_base);
        return;
    }
    if (ob_layout.state == OB_LAYOUT_READY) {
        printf("layout: rule A, %s 0x%lx: lifeline log 0x%lx, debug region 0x%lx\n", ob_layout.source == DL_PLACE_ISLAND ? "load island end" : "top of DRAM",
               ob_layout.anchor, ob_layout.lifeline_log_base, ob_layout.dbg_base);
        printf("layout: DRAM 0x%lx..0x%lx from %s\n", ob_layout.dram_base, ob_layout.dram_end,
               ob_layout.dram_source == DL_DRAM_ADT ? "/chosen dram-base, dram-size" : "boot_args");
        printf("layout: firmware base 0x%lx from %s\n", ob_layout.fd_base,
               ob_layout.fd_source == OB_FD_FROM_HEADER ? "the package header" : "the built-in default (no readable package header)");
        return;
    }
    printf("\nlayout: REFUSED (%d): %s\n", ob_layout.fail_rc, ob_layout.fail_what);
    if (ob_layout.fail_a < 4 && ob_layout.fail_b < 4)
        printf("layout: overlap: %s and %s\n", range_name[ob_layout.fail_a], range_name[ob_layout.fail_b]);
    if (ob_layout.fail_carveout != 0xffffffffu)
        printf("layout: carveout region-id-%u\n", ob_layout.fail_carveout);
    printf("layout: this boot does not continue: the log and the debug region would overwrite memory that is not ours\n");
#ifdef DBG_HOST
    return; /* the host test reads the verdict; the firmware does not come back */
#else
    for (;;)
        __asm__ volatile("wfe");
#endif
}
