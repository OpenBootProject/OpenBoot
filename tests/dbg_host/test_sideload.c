// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* sideload.c: the pure part of `sideload fd` and `sideload image` (window, FD and image checks, the handover plan) and the model of the
 * relocation stub's copy on a flat memory. The real stub's bytes run in check_sideload_stub.sh. */
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_region.h"
#include "fdpkg.h"
#include "lifeline.h"
#include "dbg/dbg_park.h"
#include "sideload.h"
#include "uefi_fd_check.h"
#include "uefi_launch.h"

#define WBASE 0x1000c000000ULL /* the window of these tests: 64 MiB above a running image at DST (above the 48 MiB layout-2 KC object behind DST) */
#define DST   0x10006200000ULL
#define BARGS 0x10006fe0000ULL
#define RUN_FULL OB_OBJECT_SIZE
#define FD_OFF (FDPKG_HDR_SIZE + FDPKG_SLOT_SIZE) /* the FD behind the header and the slot of a layout-3 package */

static const struct sl_window W = {WBASE, SL_WINDOW_SIZE};

static void put32(u8 *p, u32 v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (u8)(v >> (8 * i));
}

/* A launchable FD as FinalizeFirmware.py leaves it, 8 MiB: OBUEFI01, the branch into the SEC FV, _FVH at the FV, its length */
static void mk_fd(u8 *fd, u32 salt)
{
    memset(fd, 0, FDPKG_FD_SIZE);
    put32(fd, 0x10000001U);
    put32(fd + 4, 0x14000000U | (0x11800U >> 2));
    memcpy(fd + 8, "OBUEFI01", 8);
    put32(fd + 0x20000 + UEFI_FV_LENGTH_OFF, (u32)UEFI_FV_SIZE_DEFAULT);
    memcpy(fd + 0x20000 + UEFI_FV_SIG_OFF, "_FVH", 4);
    for (u32 i = 0x30000; i < 0x30000 + 4096; i++)
        fd[i] = (u8)(i * 13 + salt);
}

static void mk_pkg_hdr(u8 *b, const u8 *fd, const char *tag)
{
    struct fdpkg_hdr *h = (struct fdpkg_hdr *)b;

    memset(b, 0, FDPKG_HDR_SIZE);
    memcpy(h->magic, FDPKG_MAGIC, 8);
    h->version = FDPKG_VERSION;
    h->hdr_size = FDPKG_HDR_SIZE;
    h->flags = FDPKG_HAS_FD | FDPKG_HAS_SLOT;
    h->slot_off = FDPKG_SLOT_OFF;
    h->slot_size = FDPKG_SLOT_SIZE;
    h->fd_size = FDPKG_FD_SIZE;
    h->fd_base = UEFI_FD_BASE_DEFAULT;
    h->fv_off = 0x20000;
    h->fv_size = 0x7e0000;
    h->fd_crc32 = fdpkg_crc32(fd, FDPKG_FD_SIZE);
    h->object_size = OB_OBJECT_SIZE;
    strcpy(h->payload_tag, "p");
    strncpy(h->fd_tag, tag, sizeof h->fd_tag - 1);
    h->hdr_crc32 = fdpkg_crc32(b, offsetof(struct fdpkg_hdr, hdr_crc32));
}

static void reseal(u8 *b)
{
    ((struct fdpkg_hdr *)b)->hdr_crc32 = fdpkg_crc32(b, offsetof(struct fdpkg_hdr, hdr_crc32));
}

/* the buffers a test fills: the bytes at the window base. 64-byte aligned like the window. */
static u8 *win;

static u8 *buf(void)
{
    if (!win) {
        win = aligned_alloc(64, SL_WINDOW_SIZE);
        if (!win)
            abort();
    }
    return win;
}

static void mk_fd_file(u8 *p) /* a bare FD */
{
    mk_fd(p, 1);
}

static void mk_pkg_file(u8 *p, const char *tag) /* an FD package: header, then the FD */
{
    mk_fd(p + FD_OFF, 2);
    mk_pkg_hdr(p, p + FD_OFF, tag);
}

/* An OpenBoot image: the vector table's first word, code at the entry, the version tag in the rodata, the span's zeros */
static void mk_image(u8 *p, bool full, const char *tag)
{
    memset(p, 0, OB_IMAGE_SPAN);
    put32(p, 0xd2800609);
    put32(p + SL_ENTRY_OFF, 0xaa0003f3);
    strcpy((char *)p + 0x3a4000, "##openboot_ver##");
    strcpy((char *)p + 0x3a4000 + 16, tag);
    for (u32 i = 0x10000; i < 0x10000 + 4096; i++)
        p[i] = (u8)(i * 29 + 5);
    if (full)
        mk_pkg_file(p + OB_IMAGE_SPAN, "fd-tag-1");
}

/* ---- the window ---- */

TEST(sideload_range_check_inside_edges_and_the_stub_page) {
    u64 top = SL_WINDOW_SIZE - SL_STUB_SIZE;

    CHECK(sl_range_check(&W, WBASE, 64) == NULL);
    CHECK(sl_range_check(&W, WBASE, top) == NULL);               /* everything below the stub page */
    CHECK(sl_range_check(&W, WBASE + top - 64, 64) == NULL);     /* the last 64 bytes below it */
    CHECK(sl_range_check(&W, WBASE, top + 1) != NULL);           /* one byte into the stub page */
    CHECK(sl_range_check(&W, WBASE + top, 64) != NULL);          /* the stub page itself */
    CHECK(sl_range_check(&W, WBASE + SL_WINDOW_SIZE, 64) != NULL);
    CHECK(sl_range_check(&W, WBASE - 64, 64) != NULL);           /* below the base */
    CHECK(sl_range_check(&W, WBASE - 64, 128) != NULL);          /* straddling the base */
    CHECK(sl_range_check(&W, WBASE + 32, 64) != NULL);           /* not 64-byte aligned */
    CHECK(sl_range_check(&W, WBASE, 0) != NULL);                 /* nothing */
    CHECK(sl_range_check(&W, 0, 64) != NULL);
    CHECK(sl_range_check(&W, ~0ULL - 63, 64) != NULL);           /* the top of the address space */
    CHECK(sl_range_check(&W, WBASE, ~0ULL) != NULL);             /* a length that wraps */
    CHECK(sl_range_check(&(struct sl_window){0, 0}, WBASE, 64) != NULL); /* no window */
    CHECK(sl_range_check(&(struct sl_window){WBASE, SL_STUB_SIZE}, WBASE, 64) != NULL); /* a window that is only the stub page */
    CHECK_EQ(sl_stub_addr(&W), WBASE + SL_WINDOW_SIZE - SL_STUB_SIZE);
}

TEST(sideload_crc_check_names_the_mismatch) {
    static const u8 d[] = "123456789";
    u32 got;

    CHECK(sl_crc_check(d, 9, 0, 0, &got) == NULL); /* no crc asked for: always fine, and it is computed */
    CHECK_EQ(got, 0xcbf43926); /* zlib.crc32(b"123456789") */
    CHECK(sl_crc_check(d, 9, SL_CRC, 0xcbf43926, &got) == NULL);
    CHECK(sl_crc_check(d, 9, SL_CRC, 0xcbf43927, &got) != NULL);
    CHECK_EQ(got, 0xcbf43926);
    CHECK(sl_crc_check(d, 9, SL_CRC, 0, &got) != NULL); /* an explicit 0 is a value */
}

/* ---- sideload fd ---- */

TEST(sideload_fd_accepts_a_bare_fd_and_a_package) {
    struct sl_fd_plan p;
    u8 *b = buf();

    mk_fd_file(b);
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE, &p) == NULL);
    CHECK(!p.package);
    CHECK_EQ(p.fd_base, UEFI_FD_BASE_DEFAULT);
    CHECK_EQ(p.fd_size, FDPKG_FD_SIZE);
    CHECK_EQ(p.fv_base, UEFI_FV_BASE_DEFAULT);
    CHECK_EQ(p.fv_size, UEFI_FV_SIZE_DEFAULT);
    CHECK_EQ(p.entry, UEFI_FD_BASE_DEFAULT + 0x11800);
    CHECK(p.fd == b);
    CHECK_EQ(p.fd_crc, fdpkg_crc32(b, FDPKG_FD_SIZE));
    CHECK_EQ(p.tag[0], 0);

    mk_pkg_file(b, "fd-twin-1");
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p) == NULL);
    CHECK(p.package);
    CHECK_EQ(p.fd_base, UEFI_FD_BASE_DEFAULT);
    CHECK(p.fd == b + FD_OFF);
    CHECK_EQ(p.entry, UEFI_FD_BASE_DEFAULT + 0x11800);
    CHECK_EQ(p.fd_crc, fdpkg_crc32(b + FD_OFF, FDPKG_FD_SIZE));
    CHECK_STR(p.tag, "fd-twin-1");
    CHECK_EQ(p.fv_base, UEFI_FD_BASE_DEFAULT + 0x20000);
}

TEST(sideload_fd_refusals) {
    struct sl_fd_plan p;
    u8 *b = buf();
    const char *why;

    /* the size is the first test of what it is */
    mk_fd_file(b);
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE - 64, &p) != NULL);
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE + 64, &p) != NULL);
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_HDR_SIZE, &p) != NULL);
    /* outside the window, unaligned, in the stub page, empty */
    CHECK(sl_fd_plan(&W, b, WBASE - 64, FDPKG_FD_SIZE, &p) != NULL);
    CHECK(sl_fd_plan(&W, b, WBASE + 16, FDPKG_FD_SIZE, &p) != NULL);
    CHECK(sl_fd_plan(&W, b, WBASE + SL_WINDOW_SIZE - SL_STUB_SIZE - 0x1000, FDPKG_FD_SIZE, &p) != NULL);
    CHECK(sl_fd_plan(&W, b, WBASE, 0, &p) != NULL);
    CHECK(sl_fd_plan(&(struct sl_window){0, 0}, b, WBASE, FDPKG_FD_SIZE, &p) != NULL);
    /* a bare FD that is not one: no magic, no branch, a branch out of the SEC FV, no _FVH, an FV that is too long */
    mk_fd_file(b);
    memcpy(b + 8, "OBUEFI02", 8);
    CHECK_STR(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE, &p), "no OBUEFI01 at FD+8");
    mk_fd_file(b);
    put32(b + 4, 0xd503201f);
    CHECK_STR(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE, &p), "FD+4 is not a branch");
    mk_fd_file(b);
    put32(b + 4, 0x14000000U | (0x30000U >> 2));
    CHECK_STR(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE, &p), "FD+4 branches outside the SEC FV");
    mk_fd_file(b);
    memcpy(b + 0x20000 + UEFI_FV_SIG_OFF, "_FVX", 4);
    CHECK_STR(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE, &p), "no _FVH at the FV base");
    mk_fd_file(b);
    put32(b + 0x20000 + UEFI_FV_LENGTH_OFF, (u32)UEFI_FV_SIZE_DEFAULT + 1);
    CHECK_STR(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE, &p), "FV length does not fit the FV window");
    memset(b, 0, FDPKG_FD_SIZE); /* zeroed RAM */
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE, &p) != NULL);
    memset(b, 0xff, FDPKG_FD_SIZE); /* erased flash */
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_FD_SIZE, &p) != NULL);
    /* a package: no magic, a bad header CRC, a field wrong under a good CRC, a bad FD CRC, no FD, a wrong FD base, a shape that is not an FD */
    mk_pkg_file(b, "t");
    b[0] = 'X';
    CHECK(strstr(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p), "no OBFDPKG1"));
    mk_pkg_file(b, "t");
    ((struct fdpkg_hdr *)b)->hdr_crc32 ^= 1;
    CHECK(strstr(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p), "header is bad"));
    mk_pkg_file(b, "t");
    ((struct fdpkg_hdr *)b)->version = 3;
    reseal(b);
    CHECK(strstr(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p), "header is bad"));
    mk_pkg_file(b, "t");
    ((struct fdpkg_hdr *)b)->fd_base = UEFI_FD_BASE_LEGACY;
    reseal(b);
    CHECK(strstr(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p), "header is bad"));
    mk_pkg_file(b, "t");
    b[FD_OFF + 0x30010] ^= 1; /* one bit in the FD */
    CHECK(strstr(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p), "fails its CRC"));
    mk_pkg_file(b, "t");
    ((struct fdpkg_hdr *)b)->flags = FDPKG_HAS_SLOT;
    reseal(b);
    CHECK(strstr(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p), "no FD"));
    mk_pkg_file(b, "t");
    memcpy(b + FD_OFF + 8, "OBUEFI02", 8); /* the FD CRC in the header is of the new bytes: only the shape is wrong */
    ((struct fdpkg_hdr *)b)->fd_crc32 = fdpkg_crc32(b + FD_OFF, FDPKG_FD_SIZE);
    reseal(b);
    why = sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p);
    CHECK_STR(why, "no OBUEFI01 at FD+8");
    /* a refusal leaves the plan empty */
    CHECK_EQ(p.fd_base, 0);
    CHECK(!p.fd);
}

/* a layout-2 (v1) package: header, FD, CRC over 112 bytes at offset 112, no slot */
static void mk_pkg_file_v1(u8 *p, const char *tag)
{
    struct fdpkg_hdr *h = (struct fdpkg_hdr *)p;
    u32 crc;

    memmove(p + FDPKG_HDR_SIZE, p + FD_OFF, FDPKG_FD_SIZE); /* mk_pkg_file wrote the FD behind the slot: close the gap */
    memset(p + FDPKG_HDR_SIZE + FDPKG_FD_SIZE, 0, FDPKG_SLOT_SIZE);
    h->version = FDPKG_VERSION_1;
    h->flags = FDPKG_HAS_FD;
    h->slot_off = h->slot_size = 0;
    h->object_size = OB_OBJECT_SIZE_L2;
    (void)tag;
    crc = fdpkg_crc32(p, 112);
    memcpy(p + 112, &crc, 4);
    memset(p + 116, 0, 8);
}

TEST(sideload_fd_accepts_a_layout_2_package_too) {
    struct sl_fd_plan p;
    u8 *b = buf();

    mk_pkg_file(b, "twin-v1");
    mk_pkg_file_v1(b, "twin-v1");
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE_V1, &p) == NULL);
    CHECK(p.package);
    CHECK(p.fd == b + FDPKG_HDR_SIZE);
    CHECK_STR(p.tag, "twin-v1");
    /* the length must be the one the version names */
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE, &p) != NULL);
    mk_pkg_file(b, "t");
    CHECK(sl_fd_plan(&W, b, WBASE, FDPKG_PKG_SIZE_V1, &p) != NULL);
}

/* ---- sideload image ---- */

static const char *plan(u32 flags, u64 len, u64 running, struct sl_image_plan *p)
{
    return sl_image_plan(&W, buf(), WBASE, len, flags, DST, running, BARGS, p);
}

TEST(sideload_image_plain_over_a_plain_object) {
    struct sl_image_plan p;

    mk_image(buf(), false, "kis-sideload-abc");
    CHECK(plan(0, OB_IMAGE_SPAN, OB_IMAGE_SPAN, &p) == NULL);
    CHECK_EQ(p.src, WBASE);
    CHECK_EQ(p.dst, DST);
    CHECK_EQ(p.len, OB_IMAGE_SPAN);
    CHECK_EQ(p.tail, 0);
    CHECK_EQ(p.copy_len, OB_IMAGE_SPAN);
    CHECK_EQ(p.entry, DST + 0x800);
    CHECK_EQ(p.stub, WBASE + SL_WINDOW_SIZE - SL_STUB_SIZE);
    CHECK_EQ(p.boot_args, BARGS);
    CHECK_STR(p.tag, "kis-sideload-abc");
}

TEST(sideload_image_plain_over_a_longer_object_clears_the_old_package_header) {
    struct sl_image_plan p;

    mk_image(buf(), false, "t1");
    /* the running object is a full one: the page behind the image, where the old header sits, is part of the copy, as zeros */
    CHECK(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p) == NULL);
    CHECK_EQ(p.tail, SL_TAIL_MAX);
    CHECK_EQ(p.copy_len, OB_IMAGE_SPAN + SL_TAIL_MAX);
    /* a non-inplace chainload leaves 0x4000 and a bit: the tail is what is there, a multiple of 16 */
    CHECK(plan(0, OB_IMAGE_SPAN, OB_IMAGE_SPAN + 0x4000, &p) == NULL);
    CHECK_EQ(p.tail, 0x4000);
    CHECK(plan(0, OB_IMAGE_SPAN, OB_IMAGE_SPAN + 0x1234, &p) == NULL);
    CHECK_EQ(p.tail, 0x1230);
    CHECK_EQ(p.copy_len % 16, 0);
    CHECK(plan(0, OB_IMAGE_SPAN, OB_IMAGE_SPAN + 8, &p) == NULL);
    CHECK_EQ(p.tail, 0);
}

TEST(sideload_image_full_with_its_package) {
    struct sl_image_plan p;

    mk_image(buf(), true, "full-1");
    CHECK(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p) == NULL);
    CHECK_EQ(p.len, OB_OBJECT_SIZE);
    CHECK_EQ(p.tail, 0);
    CHECK_EQ(p.copy_len, OB_OBJECT_SIZE);
    CHECK_STR(p.tag, "full-1");
    /* a running object longer than the new one is fine too (the full one copies what it has) */
    CHECK(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL + 0x10000, &p) == NULL);
    CHECK_EQ(p.tail, 0);
}

TEST(sideload_image_full_layout_3_and_layout_2_objects) {
    struct sl_image_plan p;
    u8 *b = buf();

    /* layout 3: FD behind the slot */
    mk_image(b, true, "l3");
    CHECK(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p) == NULL);
    CHECK_EQ(p.copy_len, 0x2844000);
    /* a flipped bit inside the slot region changes nothing the header or the FD CRC covers */
    b[OB_IMAGE_SPAN + FDPKG_SLOT_OFF + 5] = 0x77;
    CHECK(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p) == NULL);
    /* layout 2 (transition): v1 header, FD right behind it, length 0x2804000 */
    mk_image(b, true, "l2");
    mk_pkg_file_v1(b + OB_IMAGE_SPAN, "l2");
    CHECK(plan(SL_FULL, OB_OBJECT_SIZE_L2, RUN_FULL, &p) == NULL);
    CHECK_EQ(p.len, 0x2804000);
    CHECK_EQ(p.copy_len, 0x2804000);
    CHECK_STR(p.tag, "l2");
    CHECK(plan(SL_FULL, OB_OBJECT_SIZE_L2, OB_OBJECT_SIZE_L2, &p) == NULL);
    /* a layout-2 object over a layout-2 running object of its own size, and layout 3 over layout 2 is too long */
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE, OB_OBJECT_SIZE_L2, &p), "longer than the running object"));
    /* the length names the version: a v1 header under the layout-3 length, a v2 header under the layout-2 length */
    mk_image(b, true, "x");
    mk_pkg_file_v1(b + OB_IMAGE_SPAN, "x");
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p), "header behind the image is bad"));
    mk_image(b, true, "y");
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE_L2, RUN_FULL, &p), "header behind the image is bad"));
    /* the layout-1 size and the plain image's are not full objects */
    CHECK(plan(SL_FULL, 0x1604000, RUN_FULL, &p) != NULL);
    CHECK(plan(SL_FULL, OB_IMAGE_SPAN, RUN_FULL, &p) != NULL);
}

TEST(sideload_image_length_and_fit_refusals) {
    struct sl_image_plan p;

    mk_image(buf(), true, "t");
    CHECK(plan(0, OB_OBJECT_SIZE, RUN_FULL, &p) != NULL);           /* a full object without `full` */
    CHECK(plan(0, OB_IMAGE_SPAN + 0x4000, RUN_FULL, &p) != NULL);
    CHECK(plan(0, OB_IMAGE_SPAN - 0x4000, RUN_FULL, &p) != NULL);
    CHECK(plan(SL_FULL, OB_IMAGE_SPAN, RUN_FULL, &p) != NULL);      /* `full` with a plain image's length */
    CHECK(plan(SL_FULL, OB_OBJECT_SIZE + 0x4000, RUN_FULL, &p) != NULL);
    CHECK(plan(0, 0, RUN_FULL, &p) != NULL);
    /* it must fit in front of what iBoot left behind the running object */
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE, OB_OBJECT_SIZE - 0x4000, &p), "longer than the running object"));
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE, OB_IMAGE_SPAN, &p), "longer than the running object")); /* a plain object running */
    CHECK(strstr(plan(0, OB_IMAGE_SPAN, OB_IMAGE_SPAN - 0x4000, &p), "longer than the running object"));
    CHECK(strstr(plan(0, OB_IMAGE_SPAN, 0, &p), "unknown"));       /* no RTBuddySeg in the ADT */
    CHECK_EQ(p.copy_len, 0);                                        /* a refusal leaves the plan empty */
}

TEST(sideload_image_header_refusals) {
    struct sl_image_plan p;
    u8 *b = buf();

    /* nothing like an image: zeros, erased, a text file */
    memset(b, 0, OB_OBJECT_SIZE);
    CHECK(strstr(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p), "not code"));
    memset(b, 0xff, OB_OBJECT_SIZE);
    CHECK(strstr(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p), "not code"));
    /* code words in place but no build tag: another aarch64 binary of the right size */
    mk_image(b, false, "t");
    memset(b + 0x3a4000, 0, 32);
    CHECK(strstr(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p), "no OpenBoot version tag"));
    /* only half of the marker (the check's own strings, the monitor's help) is not the tag */
    mk_image(b, false, "t");
    memset(b + 0x3a4000, 0, 32);
    memcpy(b + 0x3a4000, "##openboot_", 11);
    memcpy(b + 0x3a5000, "ver##", 5);
    CHECK(strstr(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p), "no OpenBoot version tag"));
    /* the tag but no code at the vector table or at the entry */
    mk_image(b, false, "t");
    put32(b, 0);
    CHECK(strstr(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p), "not code"));
    mk_image(b, false, "t");
    put32(b + SL_ENTRY_OFF, 0xffffffff);
    CHECK(strstr(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p), "not code"));
    /* a tag that ends the image: the marker with no room for a tag is still the marker, and the tag is empty */
    mk_image(b, false, "t");
    memset(b + 0x3a4000, 0, 32);
    memcpy(b + OB_IMAGE_SPAN - 16, "##openboot_ver##", 16);
    CHECK(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p) == NULL);
    CHECK_STR(p.tag, "");
    /* a tag stops at a byte that is not text */
    mk_image(b, false, "abc");
    b[0x3a4000 + 16 + 3] = 0x80;
    memcpy(b + 0x3a4000 + 16 + 4, "xyz", 3);
    CHECK(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p) == NULL);
    CHECK_STR(p.tag, "abc");
}

TEST(sideload_image_full_package_refusals) {
    struct sl_image_plan p;
    u8 *b = buf();
    u8 *pkg;

    mk_image(b, true, "t");
    pkg = b + OB_IMAGE_SPAN;
    pkg[0] = 'X';
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p), "no OBFDPKG1"));
    mk_image(b, true, "t");
    ((struct fdpkg_hdr *)pkg)->hdr_crc32 ^= 1;
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p), "header behind the image is bad"));
    mk_image(b, true, "t");
    pkg[FD_OFF + 0x30010] ^= 1;
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p), "fails its CRC"));
    mk_image(b, true, "t");
    ((struct fdpkg_hdr *)pkg)->flags = FDPKG_HAS_SLOT;
    reseal(pkg);
    CHECK(strstr(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p), "no FD"));
    mk_image(b, true, "t");
    memcpy(pkg + FD_OFF + 8, "OBUEFI02", 8);
    ((struct fdpkg_hdr *)pkg)->fd_crc32 = fdpkg_crc32(pkg + FD_OFF, FDPKG_FD_SIZE);
    reseal(pkg);
    CHECK_STR(plan(SL_FULL, OB_OBJECT_SIZE, RUN_FULL, &p), "no OBUEFI01 at FD+8");
    /* the plain image does not look behind itself: a junk package there is not its business, the stub clears the page */
    mk_image(b, true, "t");
    pkg[0] = 'X';
    CHECK(plan(0, OB_IMAGE_SPAN, RUN_FULL, &p) == NULL);
}

TEST(sideload_image_placement_refusals) {
    struct sl_image_plan p;
    u8 *b = buf();

    mk_image(b, false, "t");
    /* the staged range and the tail must lie in the window below the stub page */
    CHECK(sl_image_plan(&W, b, WBASE + 64, OB_IMAGE_SPAN, 0, DST, OB_IMAGE_SPAN, BARGS, &p) == NULL);
    CHECK(sl_image_plan(&W, b, WBASE + 32, OB_IMAGE_SPAN, 0, DST, OB_IMAGE_SPAN, BARGS, &p) != NULL);   /* unaligned */
    CHECK(sl_image_plan(&W, b, WBASE - 0x4000, OB_IMAGE_SPAN, 0, DST, OB_IMAGE_SPAN, BARGS, &p) != NULL);
    {
        u64 last = SL_WINDOW_SIZE - SL_STUB_SIZE - OB_IMAGE_SPAN; /* the highest start whose image ends at the stub page */
        const char *w1 = sl_image_plan(&W, b, WBASE + last, OB_IMAGE_SPAN, 0, DST, OB_IMAGE_SPAN, BARGS, &p);
        const char *w2 = sl_image_plan(&W, b, WBASE + last + 64, OB_IMAGE_SPAN, 0, DST, OB_IMAGE_SPAN, BARGS, &p);

        CHECK(w1 == NULL); /* no tail here: the object is exactly the image's size */
        CHECK(w2 != NULL); /* one cache line into the stub page */
        /* the zeroed tail counts too: a plain image over a longer object needs its tail inside the window */
        CHECK(sl_image_plan(&W, b, WBASE + last, OB_IMAGE_SPAN, 0, DST, RUN_FULL, BARGS, &p) != NULL);
        CHECK(sl_image_plan(&W, b, WBASE + last - SL_TAIL_MAX, OB_IMAGE_SPAN, 0, DST, RUN_FULL, BARGS, &p) == NULL);
    }
    /* the running image is where it is: 64-byte aligned, and the copy may not overlap the window, the DBG region or the lifeline region */
    CHECK(sl_image_plan(&W, b, WBASE, OB_IMAGE_SPAN, 0, DST + 16, OB_IMAGE_SPAN, BARGS, &p) != NULL);
    CHECK(strstr(sl_image_plan(&W, b, WBASE, OB_IMAGE_SPAN, 0, WBASE - 0x1000, OB_IMAGE_SPAN, BARGS, &p), "overlaps"));
    CHECK(strstr(sl_image_plan(&W, b, WBASE, OB_IMAGE_SPAN, 0, WBASE + 0x1000000, OB_IMAGE_SPAN, BARGS, &p), "overlaps"));
    CHECK(strstr(sl_image_plan(&W, b, WBASE, OB_IMAGE_SPAN, 0, DBG_REGION_BASE - 0x100000, OB_IMAGE_SPAN, BARGS, &p), "overlaps"));
    CHECK(strstr(sl_image_plan(&W, b, WBASE, OB_IMAGE_SPAN, 0, LIFELINE_REGION_BASE - 0x1000, OB_IMAGE_SPAN, BARGS, &p), "overlaps"));
    CHECK(sl_image_plan(&W, b, WBASE, OB_IMAGE_SPAN, 0, LIFELINE_REGION_BASE + LIFELINE_REGION_SIZE, OB_IMAGE_SPAN, BARGS, &p) == NULL);
    /* no window */
    CHECK(sl_image_plan(&(struct sl_window){0, 0}, b, WBASE, OB_IMAGE_SPAN, 0, DST, OB_IMAGE_SPAN, BARGS, &p) != NULL);
}

/* ---- the stub's copy, on a flat memory ---- */

#define MBASE DST
#define MEND  (WBASE + SL_WINDOW_SIZE)
#define MLEN  (MEND - MBASE)

static u8 *mem;

/* The running object at DST (a recognisable old pattern, the old package at its end), iBoot's data behind it, a sentinel, and the window above */
static void mk_memory(u64 object_len)
{
    if (!mem) {
        mem = malloc(MLEN);
        if (!mem)
            abort();
    }
    for (u64 i = 0; i < MLEN; i++)
        mem[i] = (u8)(0x5a ^ (i * 3));
    (void)object_len;
}

static u8 *at(u64 addr)
{
    return mem + (addr - MBASE);
}

TEST(sideload_stub_model_full_over_full_leaves_everything_else_alone) {
    struct sl_image_plan p;
    u8 *ref = malloc(MLEN), *img = buf();

    mk_memory(RUN_FULL);
    mk_image(img, true, "new");
    memcpy(at(WBASE), img, OB_OBJECT_SIZE); /* the image as the host pushed it */
    memcpy(ref, mem, MLEN);
    CHECK(sl_image_plan(&W, at(WBASE), WBASE, OB_OBJECT_SIZE, SL_FULL, DST, RUN_FULL, BARGS, &p) == NULL);
    CHECK(sl_stub_model(mem, MBASE, MLEN, p.src, p.dst, p.copy_len));
    CHECK_MEM(at(DST), img, OB_OBJECT_SIZE);                                     /* the object landed at the running image's base */
    CHECK_MEM(at(WBASE), img, OB_OBJECT_SIZE);                                   /* the source is as it was */
    CHECK_MEM(at(DST + RUN_FULL), ref + RUN_FULL, MLEN - RUN_FULL);              /* nothing from the end of the object up changed: iBoot's data, the window */
    free(ref);
}

TEST(sideload_stub_model_plain_over_full_zeroes_the_old_header_page) {
    struct sl_image_plan p;
    u8 *ref = malloc(MLEN), *img = buf();
    static u8 zeros[SL_TAIL_MAX];

    mk_memory(RUN_FULL);
    mk_image(img, false, "plain");
    memcpy(at(WBASE), img, OB_IMAGE_SPAN);
    memcpy(ref, mem, MLEN);
    /* the old object's package header is at DST + the image span: what the new image must not find */
    memcpy(at(DST + OB_IMAGE_SPAN), FDPKG_MAGIC, 8);
    CHECK(sl_image_plan(&W, at(WBASE), WBASE, OB_IMAGE_SPAN, 0, DST, RUN_FULL, BARGS, &p) == NULL);
    /* what sideload_image_stage does before the jump: the tail behind the staged image is zeros */
    memset(at(WBASE + p.len), 0, p.tail);
    memset(ref + (WBASE - MBASE) + p.len, 0, p.tail); /* the staged tail is part of what the reference says is there */
    CHECK(sl_stub_model(mem, MBASE, MLEN, p.src, p.dst, p.copy_len));
    CHECK_MEM(at(DST), img, OB_IMAGE_SPAN);
    CHECK_MEM(at(DST + OB_IMAGE_SPAN), zeros, SL_TAIL_MAX); /* the old header is gone */
    CHECK_MEM(at(DST + OB_IMAGE_SPAN + SL_TAIL_MAX), ref + OB_IMAGE_SPAN + SL_TAIL_MAX, MLEN - OB_IMAGE_SPAN - SL_TAIL_MAX); /* the old FD and what lies behind it stay */
    free(ref);
}

TEST(sideload_stub_model_edges) {
    static u8 small[256];

    for (u32 i = 0; i < sizeof small; i++)
        small[i] = (u8)i;
    mk_memory(0);
    memcpy(at(WBASE), small, sizeof small);
    CHECK(sl_stub_model(mem, MBASE, MLEN, WBASE, DST, 0)); /* nothing to copy */
    CHECK(!sl_stub_model(mem, MBASE, MLEN, WBASE, DST, 8)); /* the stub moves 16 bytes at a time: a length that is not a multiple would run past */
    CHECK(!sl_stub_model(mem, MBASE, MLEN, WBASE + MLEN, DST, 16)); /* a source outside the memory model */
    CHECK(!sl_stub_model(mem, MBASE, MLEN, WBASE, DST - 16, 16));   /* a destination outside it */
    CHECK(!sl_stub_model(mem, MBASE, MLEN, WBASE + SL_WINDOW_SIZE - 16, DST, 32)); /* a source that runs off the end */
    CHECK(sl_stub_model(mem, MBASE, MLEN, WBASE, DST, sizeof small));
    CHECK_MEM(at(DST), small, sizeof small);
}

/* The park slots: one per core in the last page of the DBG region, which the clear in dbg_prepare skips and nothing else uses. */
TEST(park_slots_lie_in_the_last_region_page_one_per_core) {
    u64 page = DBG_REGION_BASE + DBG_PARK_OFF;

    CHECK_EQ(dbg_park_slot(0), page);
    CHECK_EQ(dbg_park_slot(17), page + 17 * DBG_PARK_SLOT);
    CHECK(dbg_park_slot(17) + DBG_PARK_SLOT <= DBG_REGION_BASE + DBG_REGION_SIZE);
    CHECK_EQ(dbg_park_slot(DBG_PARK_MAX_CPUS - 1) + DBG_PARK_SLOT, DBG_REGION_BASE + DBG_REGION_SIZE);
    CHECK_EQ(dbg_park_slot(DBG_PARK_MAX_CPUS), 0); /* no slot: the main core never starts a handover for such a core */
    CHECK_EQ(dbg_park_slot(-1), 0);
    CHECK_EQ(dbg_park_slot(16) % DBG_PARK_SLOT, 0);
    CHECK(DBG_PARK_OFF >= DBG_FBSHOT_OFF + DBG_FBSHOT_SIZE); /* past the last user of the region */
    CHECK(DBG_PARK_MAX_CPUS >= 32);                           /* MAX_CPUS */
    /* the region clear stops below the MTP pool, which lies below the park page, and covers every other part of the region: a parked core keeps its slot and the IOP its buffers,
     * nothing else is left uncleared */
    CHECK_EQ(DBG_REGION_CLEAR_SIZE, DBG_MTP_OFF);
    CHECK(DBG_MTP_OFF + DBG_MTP_SIZE <= DBG_PARK_OFF && DBG_MTP_OFF % 0x4000 == 0 && DBG_MTP_SIZE == 16 * 0x4000);
    CHECK(DBG_REGION_CLEAR_SIZE <= dbg_park_slot(0) - DBG_REGION_BASE);
    CHECK(DBG_REGION_CLEAR_SIZE >= DBG_FBSHOT_OFF + DBG_FBSHOT_SIZE && DBG_REGION_CLEAR_SIZE >= DBG_STACK_OFF + DBG_STACK_SIZE && DBG_REGION_CLEAR_SIZE >= DBG_LINK_END);
    CHECK_EQ(DBG_PARK_GO_OFF % 8, 0);
    CHECK(DBG_PARK_GO_OFF < DBG_PARK_CODE_OFF && DBG_PARK_CODE_OFF < DBG_PARK_SLOT); /* magic, go word, then the code */
}

/* ---- the window's verification (sideload.h): what to do with the longest writable run the debug core found in a block ---- */
TEST(verify_a_block_with_a_full_objects_run_is_taken_as_it_is_or_shrunk_to_the_run) {
    struct sl_verify v = {0};
    struct sl_window got = {0x10006b48000ULL, SL_WINDOW_SIZE}, use;

    CHECK_EQ(SL_WINDOW_MIN, 0x3004000); /* layout 2: the KC object (0x3000000), the larger one, and the stub page (layout 1: the full object, 0x1608000) */
    CHECK_EQ(SL_WINDOW_FLOOR, 0x848000); /* layout 3: the package with its slot (0x844000) and the stub page; layout 2: 0x808000 */
    CHECK_EQ(sl_verify_step(&v, &got, &use), SL_V_ACCEPT);
    CHECK_EQ(use.base, got.base);
    CHECK_EQ(use.size, SL_WINDOW_SIZE);
    /* the tadfu-p1 block: everything below 0x10008000000 bad, what is above it fine: a run of 0x2b48000 held layout 1's objects, not layout 2's KC */
    v = (struct sl_verify){0};
    got = (struct sl_window){0x10008000000ULL, 0x1000ab48000ULL - 0x10008000000ULL};
    CHECK(got.size < SL_WINDOW_MIN);
    CHECK_EQ(sl_verify_step(&v, &got, &use), SL_V_RETRY);
    /* the same block with the bad part one 16 MiB step shorter: the run is shorter than the block and long enough */
    v = (struct sl_verify){0};
    got = (struct sl_window){0x10007000000ULL, 0x1000ab48000ULL - 0x10007000000ULL};
    CHECK(got.size >= SL_WINDOW_MIN);
    CHECK_EQ(sl_verify_step(&v, &got, &use), SL_V_ACCEPT);
    CHECK_EQ(use.base, 0x10007000000ULL);
    CHECK_EQ(use.size, got.size);
    /* the exact minimum is accepted, one page less is not */
    v = (struct sl_verify){0};
    got = (struct sl_window){0x10008000000ULL, SL_WINDOW_MIN};
    CHECK_EQ(sl_verify_step(&v, &got, &use), SL_V_ACCEPT);
    v = (struct sl_verify){0};
    got.size = SL_WINDOW_MIN - 0x4000;
    CHECK_EQ(sl_verify_step(&v, &got, &use), SL_V_RETRY);
    CHECK_EQ(use.size, 0);
}

TEST(verify_a_short_run_asks_for_another_block_until_the_tries_are_out_then_takes_the_longest) {
    struct sl_verify v = {0};
    struct sl_window a = {0x1000, 0x900000}, b = {0x2000, 0xa00000}, c = {0x3000, 0x880000}, use;

    CHECK_EQ(sl_verify_step(&v, &a, &use), SL_V_RETRY);
    CHECK_EQ(v.tries, 1);
    CHECK_EQ(sl_verify_step(&v, &b, &use), SL_V_RETRY);
    CHECK_EQ(v.tries, 2);
    CHECK_EQ(SL_WINDOW_TRIES, 3);
    CHECK_EQ(sl_verify_step(&v, &c, &use), SL_V_FALLBACK); /* the third is the last: b was the longest, and it is not the one the core holds */
    CHECK_EQ(use.base, 0x2000);
    CHECK_EQ(use.size, 0xa00000);
    CHECK_EQ(v.best.base, 0x2000);
}

TEST(verify_a_good_block_after_short_ones_is_accepted_and_nothing_usable_is_no_window) {
    struct sl_verify v = {0};
    struct sl_window s = {0x1000, 0x900000}, good = {0x5000, SL_WINDOW_SIZE}, use;

    CHECK_EQ(sl_verify_step(&v, &s, &use), SL_V_RETRY);
    CHECK_EQ(sl_verify_step(&v, &good, &use), SL_V_ACCEPT);
    CHECK_EQ(use.base, 0x5000);
    /* three blocks with nothing that holds the firmware package and the stub page */
    v = (struct sl_verify){0};
    struct sl_window t1 = {0x1000, 0x100000}, t2 = {0x2000, 0}, t3 = {0x3000, SL_WINDOW_FLOOR - 0x4000};

    CHECK_EQ(sl_verify_step(&v, &t1, &use), SL_V_RETRY);
    CHECK_EQ(sl_verify_step(&v, &t2, &use), SL_V_RETRY);
    CHECK_EQ(sl_verify_step(&v, &t3, &use), SL_V_NONE);
    CHECK_EQ(use.size, 0);
    /* the floor itself is a window: the package and the stub page fit, a full object does not */
    v = (struct sl_verify){0};
    struct sl_window f = {0x1000, SL_WINDOW_FLOOR};

    CHECK_EQ(sl_verify_step(&v, &f, &use), SL_V_RETRY);
    CHECK_EQ(sl_verify_step(&v, &f, &use), SL_V_RETRY);
    CHECK_EQ(sl_verify_step(&v, &f, &use), SL_V_FALLBACK);
    CHECK_EQ(use.size, SL_WINDOW_FLOOR);
    /* and the range check on such a window leaves room for the stub page */
    struct sl_window w = {0x1000, SL_WINDOW_FLOOR};

    CHECK(sl_range_check(&w, 0x1000, FDPKG_PKG_SIZE) == NULL);
    CHECK(sl_range_check(&w, 0x1000, FDPKG_PKG_SIZE + 64) != NULL);
}

/* sl_park_how: the KC install of run kcfix-sl (base 0x10006270000, RVBAR 0x210010006408001 = vectors base + 0x198000, locked) and a raw install. */
TEST(sideload_park_how_needs_the_installed_layout_and_a_kept_pad) {
    u64 kb = 0x10006270000ULL, kv = kb + 0x198000, rvk = 0x0210000000000000ULL | kv | 1, rb = 0x100055b0000ULL, rvr = rb | 1;

    CHECK_EQ(sl_park_how(rvk, kv, kb, true), SL_PARK_PAD);                   /* KC image, KC-layout image pushed */
    CHECK_EQ(sl_park_how(rvk, kv, kb, false), SL_PARK_NO_PAD);               /* KC image, plain image pushed: the copy would overwrite the pad */
    CHECK_EQ(sl_park_how(rvk, kb, kb, true), SL_PARK_NOT_INSTALLED_LAYOUT); /* a plain image running on the KC install */
    CHECK_EQ(sl_park_how(rvr, rb, rb, true), SL_PARK_PAD);                   /* raw install, an image with the pad */
    CHECK_EQ(sl_park_how(rvr, rb, rb, false), SL_PARK_SLOT);                 /* raw install, an older image: the slot routine works there */
    CHECK(strstr(sl_park_how_name(SL_PARK_NO_PAD), "refused"));
    CHECK(strstr(sl_park_how_name(SL_PARK_NOT_INSTALLED_LAYOUT), "refused"));
}

/* ---- sideload image kc ---- */

#define KC_VA   0xfffffe0007004000ULL
#define KC_LEN  ((u64)OB_KC_OBJECT_SIZE)
#define TO      SL_KC_TEXT_EXEC_OFF /* __TEXT_EXEC of the pinned layout */

static void put64(u8 *p, u64 v)
{
    put32(p, (u32)v);
    put32(p + 4, (u32)(v >> 32));
}

/* One LC_SEGMENT_64 at p, linear at KC_VA */
static u32 kc_seg(u8 *p, const char *name, u64 off, u64 size)
{
    memset(p, 0, 72);
    put32(p, 0x19);
    put32(p + 4, 72);
    strncpy((char *)p + 8, name, 16);
    put64(p + 24, KC_VA + off);
    put64(p + 32, size);
    put64(p + 40, off);
    put64(p + 48, size);
    return 72;
}

/* A KC image as tools/tso-kc/openboot-nobx-kc.ld lays it out (7 commands: LC_UNIXTHREAD, then __TEXT, __DATA_SPTM, __TEXT_EXEC, __PRELINK_INFO, __DATA,
 * __LINKEDIT), with the vector word, the entry word and the version tag. pc_off is the entry's file offset (TO + 0x800 for a good one). */
static void mk_kc(u8 *p, u64 text_off, u64 pc_off)
{
    u32 o = 32;

    memset(p, 0, KC_LEN);
    put32(p, 0xfeedfacf);
    put32(p + 4, 0x0100000c);
    put32(p + 8, 2);
    put32(p + 12, 0xc);
    put32(p + 16, 7);
    put32(p + 28, 0);
    put32(p + o, 5);
    put32(p + o + 4, 0x120);
    put32(p + o + 8, 6);
    put32(p + o + 12, 0x44);
    put64(p + o + 16 + 32 * 8, KC_VA + pc_off);
    o += 0x120;
    o += kc_seg(p + o, "__TEXT", 0, 0x124000);
    o += kc_seg(p + o, "__DATA_SPTM", 0x124000, text_off - 0x124000);
    o += kc_seg(p + o, "__TEXT_EXEC", text_off, SL_KC_TEXT_SIZE);
    o += kc_seg(p + o, "__PRELINK_INFO", text_off + SL_KC_TEXT_SIZE, 0x4000);
    o += kc_seg(p + o, "__DATA", text_off + SL_KC_TEXT_SIZE + 0x4000, KC_LEN - 0x4000 - (text_off + SL_KC_TEXT_SIZE + 0x4000));
    o += kc_seg(p + o, "__LINKEDIT", KC_LEN - 0x4000, 0x4000);
    put32(p + 20, o - 32);
    put32(p + text_off, 0xd2800609);
    put32(p + text_off + 0x800, 0xaa0003f3);
    strcpy((char *)p + 0x40000, "##openboot_ver##");
    strcpy((char *)p + 0x40000 + 16, "kc-tag");
}

static const char *kcplan(u32 flags, u64 len, u64 running, u64 run_vec, struct sl_image_plan *p, struct sl_kc_info *kc)
{
    return sl_kc_image_plan(&W, buf(), WBASE, len, flags, DST, running, BARGS, run_vec, p, kc);
}

TEST(sideload_kc_image_of_the_pinned_layout_is_planned) {
    struct sl_image_plan p;
    struct sl_kc_info kc;

    mk_kc(buf(), TO, TO + 0x800);
    CHECK(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc) == NULL);
    CHECK_EQ(kc.va_base, KC_VA);
    CHECK_EQ(kc.text_off, TO);
    CHECK_EQ(kc.entry_off, TO + 0x800);
    CHECK_EQ(kc.nsegs, 6);
    CHECK_EQ(kc.file_end, KC_LEN);
    CHECK_EQ(p.entry, DST + TO + 0x800);
    CHECK_EQ(p.len, KC_LEN);
    CHECK_EQ(p.tail, 0);
    CHECK_EQ(p.copy_len, KC_LEN);
    CHECK_STR(p.tag, "kc-tag");
    /* behind a longer running object: one cleared page, as for a plain image */
    CHECK(kcplan(SL_KC, KC_LEN, KC_LEN + 0x10000, TO, &p, &kc) == NULL);
    CHECK_EQ(p.tail, SL_TAIL_MAX);
}

TEST(sideload_kc_image_refusals) {
    struct sl_image_plan p;
    struct sl_kc_info kc;
    u8 *b = buf();

    mk_kc(b, TO, TO + 0x800);
    CHECK(kcplan(0, KC_LEN, KC_LEN, TO, &p, &kc) != NULL);                 /* not asked as kc */
    CHECK(kcplan(SL_KC | SL_FULL, KC_LEN, KC_LEN, TO, &p, &kc) != NULL);   /* no FD package in a KC */
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN - 0x4000, TO, &p, &kc), "longer than the running object"));
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, 0, &p, &kc), "not the KC layout"));  /* a raw-layout receiver: RVBAR at +0 */
    CHECK(strstr(kcplan(SL_KC, KC_LEN - 0x4000, KC_LEN, TO, &p, &kc), "exactly 0x3000000"));
    {
        u8 *le = b + 32 + 0x120 + 72 * 5;           /* __LINKEDIT shortened: the segments stop before the file's end */
        put64(le + 32, 0x2000);
        put64(le + 48, 0x2000);
    }
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc), "end"));
    mk_kc(b, TO, TO + 0x800);
    CHECK_EQ(p.entry, 0); /* a refusal leaves the plan empty */
    /* the plain plan never takes a kc request */
    CHECK(sl_image_plan(&W, b, WBASE, KC_LEN, SL_KC, DST, KC_LEN, BARGS, &p) != NULL);
    /* an older layout: __TEXT_EXEC at 0x194000, and layout 1's 0x200000 */
    mk_kc(b, 0x194000, 0x194800);
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc), "0x800000"));
    mk_kc(b, 0x200000, 0x200800);
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc), "0x800000"));
    /* a text of another size than SL_KC_TEXT_SIZE (layout 1 padded to at least 0x100000): its .data could start inside the installed KC's read-only text */
    mk_kc(b, TO, TO + 0x800);
    put64(b + 32 + 0x120 + 72 * 2 + 32, 0x100000);
    put64(b + 32 + 0x120 + 72 * 2 + 48, 0x100000);
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc), "0x400000"));
    /* the entry elsewhere */
    mk_kc(b, TO, TO);
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc), "entry"));
    /* a plain image is not a Mach-O */
    mk_image(b, false, "plain");
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc), "MH_FILESET"));
    /* no code at the vectors */
    mk_kc(b, TO, TO + 0x800);
    put32(b + TO, 0);
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc), "not code"));
    /* no tag */
    mk_kc(b, TO, TO + 0x800);
    memset(b + 0x40000, 0, 32);
    CHECK(strstr(kcplan(SL_KC, KC_LEN, KC_LEN, TO, &p, &kc), "version tag"));
}

/* The load-command walk reads only inside the header page and the file, whatever the counts and sizes say. */
TEST(sideload_kc_parse_bounds) {
    struct sl_kc_info kc;
    u8 *b = buf();

    mk_kc(b, TO, TO + 0x800);
    CHECK(sl_kc_parse(b, KC_LEN, &kc) == NULL);
    CHECK(sl_kc_parse(b, 0x3ff0, &kc) != NULL);         /* shorter than the header page */
    put32(b + 16, 17);                                  /* ncmds above the bound */
    CHECK(sl_kc_parse(b, KC_LEN, &kc) != NULL);
    put32(b + 16, 7);
    put32(b + 20, 0x4000);                              /* sizeofcmds past the page */
    CHECK(sl_kc_parse(b, KC_LEN, &kc) != NULL);
    mk_kc(b, TO, TO + 0x800);
    put32(b + 32 + 4, 0x10000);                         /* a cmdsize past sizeofcmds */
    CHECK(sl_kc_parse(b, KC_LEN, &kc) != NULL);
    mk_kc(b, TO, TO + 0x800);
    put32(b + 32 + 4, 0);                               /* a zero cmdsize (would loop) */
    CHECK(sl_kc_parse(b, KC_LEN, &kc) != NULL);
    mk_kc(b, TO, TO + 0x800);
    put32(b + 32 + 4, 0x11c);                           /* not 8-aligned */
    CHECK(sl_kc_parse(b, KC_LEN, &kc) != NULL);
    mk_kc(b, TO, TO + 0x800);
    {
        u8 *seg = b + 32 + 0x120 + 72 * 5;              /* __DATA: filesize huge (fileoff + filesize would wrap) */
        put64(seg + 48, ~0ULL - 0x1000);
        put64(seg + 32, ~0ULL - 0x1000);
    }
    CHECK(strstr(sl_kc_parse(b, KC_LEN, &kc), "outside the file"));
    mk_kc(b, TO, TO + 0x800);
    put64(b + 32 + 0x120 + 72 * 5 + 24, KC_VA + 0x400000); /* __DATA not linear */
    CHECK(strstr(sl_kc_parse(b, KC_LEN, &kc), "linear"));
    mk_kc(b, TO, TO + 0x800);
    put64(b + 32 + 0x120 + 72 * 5 + 32, 0x10);         /* vmsize != filesize */
    CHECK(strstr(sl_kc_parse(b, KC_LEN, &kc), "file-backed"));
    mk_kc(b, TO, TO + 0x800);
    strncpy((char *)b + 32 + 0x120 + 72 + 8, "__TEXT_BOOT_EXEC", 16); /* the SPTM layout */
    CHECK(strstr(sl_kc_parse(b, KC_LEN, &kc), "SPTM"));
    mk_kc(b, TO, TO + 0x800);
    put32(b + 32, 0x19);                                /* no LC_UNIXTHREAD (it reads as a short segment) */
    CHECK(sl_kc_parse(b, KC_LEN, &kc) != NULL);
}
