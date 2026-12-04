// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* ob_layout.c: the early layout of a boot, resolved from the ADT before the first console write. The M5 Pro fixture must give exactly the old literals,
 * console bytes written before that are held and flushed in order, and every refusal (nothing to place against, a block in a carveout, an overlap with
 * the image or the firmware window) stops the layout with a message instead of placing the log somewhere that is not ours. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "adt.h"
#include "devlayout.h"
#include "earlybuf.h"
#include "fdpkg.h"
#include "lifeline.h"
#include "j716s_layout.h"
#include "devtable.h"
#include "ob_layout.h"
#include "el2_stage2.h"
#include "heap_holes.h"
#include "uefi_launch.h"

extern u32 adt_shim_size;
void *adt;

/* what the firmware's printf and the ring would receive */
static char said[4096];
static char ring[8192];
static size_t ring_len;

int debug_printf(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(said);

    va_start(ap, fmt);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
    return 0;
}

void lifeline_log_write(const void *buf, size_t len)
{
    if (ob_layout.state == OB_LAYOUT_PENDING) { /* the real one routes to the early buffer exactly like this */
        ob_layout_early_write(buf, len);
        return;
    }
    if (ob_layout.state != OB_LAYOUT_READY)
        return;
    memcpy(ring + ring_len, buf, len);
    ring_len += len;
}

static void fresh(void)
{
    memset(&ob_layout, 0, sizeof ob_layout);
    said[0] = 0;
    ring_len = 0;
    memset(ring, 0, sizeof ring);
}

static void load_fixture(void)
{
    const char *path = getenv("OPENBOOT_DEVLAYOUT_ADT");
    FILE *f = fopen(path ? path : "../../devices/t6050/j716s/adt-min.bin", "rb");
    static u8 *b;
    long n;

    if (!f)
        exit(2);
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    free(b);
    b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n)
        exit(2);
    fclose(f);
    adt_shim_size = (u32)n;
    adt = b;
}

/* the image sits at the bottom of the load island, as check_image_layout.sh requires */
#define IMG_BASE 0x10004004000ULL
#define IMG_SIZE 0x2000000ULL

TEST(the_m5_fixture_resolves_to_the_old_literals_and_the_early_console_is_flushed_in_order) {
    fresh();
    load_fixture();
    CHECK_EQ(ob_layout.state, OB_LAYOUT_PENDING);
    lifeline_log_write("Initializing", 12); /* before the layout: held, nothing in the ring */
    lifeline_log_write("\n", 1);
    CHECK_EQ(ring_len, 0);
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_READY);
    CHECK_EQ(ob_layout.lifeline_log_base, M5_LIFELINE_LOG_BASE);
    CHECK_EQ(ob_layout.dbg_base, M5_DBG_REGION_BASE);
    CHECK_EQ(LIFELINE_LOG_BASE, M5_LIFELINE_LOG_BASE);
    CHECK_EQ(ob_layout.source, DL_PLACE_ISLAND);
    CHECK_EQ(ob_layout.anchor, 0x10024000000ULL);
    CHECK_EQ(ob_layout.dram_base, M5_DRAM_BASE); /* A3/A4: the window the stage-2 map and the heap hole used to take from constants */
    CHECK_EQ(ob_layout.dram_end, M5_DRAM_END);
    CHECK_EQ(EL2_S2_DRAM_BASE, M5_DRAM_BASE);
    CHECK_EQ(UEFI_RAM_END, M5_DRAM_END);
    CHECK_EQ(ring_len, 13);
    CHECK_MEM(ring, "Initializing\n", 13);
    /* after it every write goes straight to the ring */
    lifeline_log_write("abc", 3);
    CHECK_EQ(ring_len, 16);
    ob_layout_enforce();
    CHECK(strstr(said, "layout: rule A, load island end 0x10024000000: lifeline log 0x10023500000, debug region 0x10023000000") != NULL);
    CHECK(strstr(said, "layout: DRAM 0x10000000000..0x10c00000000 from /chosen dram-base, dram-size") != NULL);
    CHECK(strstr(said, "REFUSED") == NULL);
}

TEST(a_dram_larger_than_the_stage2_tables_is_refused_with_a_clear_message) {
    fresh();
    load_fixture();
    /* the fixture's /chosen names the M5 window; boot_args are ignored while the ADT has one, so this is the ADT's 0xC00000000 against a smaller bound
     * only through dl_dram_check (test_devlayout.c); here the refusal path is reached with an ADT whose DRAM is unreadable and boot_args too large */
    {
        static u8 nb[256];
        u32 n = 1, z = 0;

        memset(nb, 0, sizeof nb);
        memcpy(nb, &(u32){1}, 4);
        memcpy(nb + 4, &z, 4);
        memcpy(nb + 8, "name", 4);
        memcpy(nb + 40, &n, 4);
        adt_shim_size = sizeof nb;
        adt = nb;
    }
    ob_layout_resolve(adt, 0x10004000000ULL, EL2_S2_MAX_DRAM_END, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    CHECK_EQ(ob_layout.fail_rc, DL_E_RANGE);
    ob_layout_enforce();
    CHECK(strstr(said, "mem_size_actual is not known yet") != NULL);
}

TEST(a_long_early_console_is_bounded_and_the_loss_is_reported_in_the_ring) {
    char big[EARLYBUF_SIZE + 500];

    fresh();
    load_fixture();
    memset(big, 'x', sizeof big);
    lifeline_log_write(big, sizeof big);
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_READY);
    CHECK(ring_len > EARLYBUF_SIZE);
    CHECK(ring_len < EARLYBUF_SIZE + 64);
    CHECK(strstr(ring + EARLYBUF_SIZE, "500 bytes dropped") != NULL);
}

TEST(an_image_that_reaches_the_debug_region_is_refused_with_both_names) {
    fresh();
    load_fixture();
    lifeline_log_write("held", 4);
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, M5_DBG_REGION_BASE - 0x1000, 0x2000, NULL, 0); /* reaches only the debug region */
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    CHECK_EQ(ob_layout.fail_rc, DL_E_RANGE);
    CHECK_EQ(ob_layout.fail_a, 1);
    CHECK_EQ(ob_layout.fail_b, 2);
    CHECK_EQ(ob_layout.lifeline_log_base, 0); /* nothing is published for a refused layout */
    lifeline_log_write("later", 5);
    CHECK_EQ(ring_len, 0); /* a refused layout never writes the ring */
    ob_layout_enforce();
    CHECK(strstr(said, "REFUSED") != NULL);
    CHECK(strstr(said, "overlap: the debug region and the image") != NULL);
    CHECK(strstr(said, "does not continue") != NULL);
}

TEST(an_image_with_no_address_in_dram_is_not_compared_and_does_not_refuse) {
    fresh();
    load_fixture();
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, 0xfffffe0007004000ULL, IMG_SIZE, NULL, 0); /* a virtual link address */
    CHECK_EQ(ob_layout.state, OB_LAYOUT_READY);
    CHECK_EQ(ob_layout.lifeline_log_base, M5_LIFELINE_LOG_BASE);
}

TEST(nothing_to_place_against_is_refused) {
    static u8 nb[256];
    u32 n = 1, z = 0;

    fresh();
    /* an ADT with only a root node: no /chosen, no DRAM */
    memset(nb, 0, sizeof nb);
    memcpy(nb, &(u32){1}, 4); /* one property */
    memcpy(nb + 4, &z, 4);    /* no children */
    memcpy(nb + 8, "name", 4);
    memcpy(nb + 40, &n, 4);
    adt_shim_size = sizeof nb;
    adt = nb;
    lifeline_log_write("held", 4);
    ob_layout_resolve(adt, 0, 0, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    CHECK_EQ(ob_layout.fail_rc, DL_E_NOPROP);
    ob_layout_enforce();
    CHECK(strstr(said, "REFUSED") != NULL);
    CHECK(strstr(said, "overlap:") == NULL);
}

/* ---- A5: the FD base comes from the package header ---- */
static _Alignas(8) u8 pkg[sizeof(struct fdpkg_hdr)];

static void mk_pkg(u64 base)
{
    struct fdpkg_hdr *h = (struct fdpkg_hdr *)pkg;

    memset(pkg, 0, sizeof pkg);
    memcpy(h->magic, FDPKG_MAGIC, 8);
    h->version = FDPKG_VERSION;
    h->hdr_size = FDPKG_HDR_SIZE;
    h->flags = FDPKG_HAS_FD;
    h->fd_size = FDPKG_FD_SIZE;
    h->fd_base = base;
    h->fv_off = 0x20000;
    h->fv_size = 0x7e0000;
    h->object_size = OB_OBJECT_SIZE;
    h->hdr_crc32 = fdpkg_crc32(pkg, offsetof(struct fdpkg_hdr, hdr_crc32));
}

TEST(the_fd_base_of_the_m5_package_equals_the_old_default_and_is_what_every_launch_uses) {
    fresh();
    load_fixture();
    mk_pkg(M5_FD_BASE_DEFAULT);
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, pkg, sizeof pkg);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_READY);
    CHECK_EQ(ob_layout.fd_base, UEFI_FD_BASE_DEFAULT); /* the old constant, now only the fallback and this reference */
    CHECK_EQ(OB_FD_BASE, M5_FD_BASE_DEFAULT);
    CHECK_EQ(OB_FV_BASE, UEFI_FV_BASE_DEFAULT);
    CHECK_EQ(ob_layout.fd_source, OB_FD_FROM_HEADER);
    CHECK_EQ(ob_layout.fd_rc, FDPKG_OK);
    ob_layout_enforce();
    CHECK(strstr(said, "firmware base 0x10110000000 from the package header") != NULL);
}

TEST(no_readable_header_leaves_the_m5_fallback_and_says_so) {
    u8 zeros[sizeof pkg] = {0};

    fresh();
    load_fixture();
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_READY);
    CHECK_EQ(ob_layout.fd_base, UEFI_FD_BASE_DEFAULT);
    CHECK_EQ(ob_layout.fd_source, OB_FD_FROM_DEFAULT);
    fresh();
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, zeros, sizeof zeros);
    CHECK_EQ(ob_layout.fd_source, OB_FD_FROM_DEFAULT);
    CHECK_EQ(ob_layout.fd_rc, FDPKG_ABSENT);
    fresh();
    mk_pkg(0x10200000000ULL);
    pkg[20] ^= 1; /* a flipped bit under the header CRC: not trusted, the fallback stays */
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, pkg, sizeof pkg);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_READY);
    CHECK_EQ(ob_layout.fd_base, UEFI_FD_BASE_DEFAULT);
    CHECK_EQ(ob_layout.fd_rc, FDPKG_BAD_HDR);
    ob_layout_enforce();
    CHECK(strstr(said, "the built-in default") != NULL);
}

TEST(a_package_built_for_another_base_moves_the_launch_default) {
    fresh();
    load_fixture();
    mk_pkg(0x10200000000ULL);
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, pkg, sizeof pkg);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_READY);
    CHECK_EQ(OB_FD_BASE, 0x10200000000ULL);
    CHECK_EQ(OB_FV_BASE, 0x10200020000ULL);
}

TEST(a_package_base_outside_dram_or_on_the_early_regions_is_refused) {
    fresh();
    load_fixture();
    mk_pkg(0x20000000000ULL); /* beyond the end of DRAM */
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, pkg, sizeof pkg);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    CHECK_EQ(ob_layout.fd_base, 0);
    fresh();
    mk_pkg(M5_DBG_REGION_BASE); /* the window [base, DRAM end) would swallow the lifeline region */
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, pkg, sizeof pkg);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    ob_layout_enforce();
    CHECK(strstr(said, "REFUSED") != NULL);
    CHECK(strstr(said, "overlap: the lifeline region and the firmware window") != NULL);
}

/* ---- finding 1: on the maintainer's SoC a failed derivation falls back to the M5 constants, loudly; elsewhere it stays a refusal ---- */
static void corrupt_name(const char *from, const char *to)
{
    u32 n = (u32)strlen(from);
    u8 *p = adt, *end = p + adt_shim_size;

    for (; p + n <= end; p++)
        if (!memcmp(p, from, n)) {
            memcpy(p, to, n);
            return;
        }
    exit(3);
}

TEST(the_fallback_descriptor_equals_the_independent_m5_reference) {
    const struct devtable_entry *d = devtable_find_chip(0x6050);

    CHECK(d && (d->have & DEVTABLE_HAVE_LAYOUT));
    CHECK(devtable_find_chip(0x6051) != NULL && devtable_find_chip(0x6051) != d); /* its own descriptor with the same layout */
    CHECK_EQ(devtable_find_chip(0x6051)->dram_base, d->dram_base);
    CHECK_EQ(devtable_find_chip(0x6051)->dram_end, d->dram_end);
    CHECK_EQ(devtable_find_chip(0x6051)->island_anchor, d->island_anchor);
    CHECK_EQ(devtable_find_chip(0x6051)->lifeline_log_base, d->lifeline_log_base);
    CHECK_EQ(devtable_find_chip(0x6051)->dbg_base, d->dbg_base);
    CHECK_EQ(d->lifeline_log_base, M5_LIFELINE_LOG_BASE);
    CHECK_EQ(d->dbg_base, M5_DBG_REGION_BASE);
    CHECK_EQ(d->dram_base, M5_DRAM_BASE);
    CHECK_EQ(d->dram_end, M5_DRAM_END);
    CHECK_EQ(d->island_anchor, M5_ISLAND_ANCHOR);
}

TEST(a_failed_derivation_on_the_m5_pro_uses_the_constants_and_says_so) {
    fresh();
    load_fixture();
    corrupt_name("dram-size", "dram-sizX"); /* the DRAM window cannot be read; boot_args alone are refused */
    lifeline_log_write("held", 4);
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_READY);
    CHECK_EQ(ob_layout.lifeline_log_base, M5_LIFELINE_LOG_BASE);
    CHECK_EQ(ob_layout.dbg_base, M5_DBG_REGION_BASE);
    CHECK_EQ(ob_layout.dram_base, M5_DRAM_BASE);
    CHECK_EQ(ob_layout.dram_end, M5_DRAM_END);
    CHECK(ob_layout.fallback_why != NULL);
    CHECK_EQ(ring_len, 4); /* the early console was kept and flushed */
    ob_layout_enforce();
    CHECK(strstr(said, "layout: derivation failed (") != NULL);
    CHECK(strstr(said, "), using the M5 Pro constants") != NULL);
    CHECK(strstr(said, "REFUSED") == NULL);
}

TEST(a_failed_derivation_on_another_chip_or_without_chip_id_still_refuses) {
    u32 *id;

    fresh();
    load_fixture();
    corrupt_name("dram-size", "dram-sizX");
    id = (u32 *)(uintptr_t)adt_getprop(adt, adt_path_offset(adt, "/chosen"), "chip-id", NULL);
    CHECK(id != NULL);
    *id = 0x8103;
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    CHECK(ob_layout.fallback_why == NULL);
    fresh();
    load_fixture();
    corrupt_name("dram-size", "dram-sizX");
    corrupt_name("chip-id", "chip-ix");
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    ob_layout_enforce();
    CHECK(strstr(said, "REFUSED") != NULL);
}

TEST(the_m5_constants_are_still_guarded_against_the_image) {
    fresh();
    load_fixture();
    corrupt_name("dram-size", "dram-sizX");
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, M5_DBG_REGION_BASE - 0x1000, 0x2000, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED); /* the fallback does not skip the overlap guard */
}

/* ---- finding 2: boot_args cannot give the DRAM window this early ---- */
TEST(boot_args_alone_never_give_a_dram_window_in_resolve) {
    fresh();
    load_fixture();
    corrupt_name("dram-size", "dram-sizX");
    corrupt_name("chip-id", "chip-ix");
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, IMG_BASE, IMG_SIZE, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    CHECK_EQ(ob_layout.dram_end, 0);
}

/* ---- finding 4: a physical load base is always in the overlap guard ---- */
TEST(a_physical_load_base_inside_dram_is_compared) {
    fresh();
    load_fixture();
    ob_layout_resolve(adt, 0x10004000000ULL, 0xC00000000ULL, M5_LIFELINE_LOG_BASE, 0x1000, NULL, 0);
    CHECK_EQ(ob_layout.state, OB_LAYOUT_FAILED);
    CHECK_EQ(ob_layout.fail_a, 0);
    CHECK_EQ(ob_layout.fail_b, 2);
}
