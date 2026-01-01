// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* fdpkg.c: the header of the FD package behind the payload. The canonical header is what tools/obpack.py writes for a zero FD; every
 * refusal is one field wrong under a correct hdr_crc32 (or the crc itself), and a wrong FD base or size is refused before the FD is used. */
#include <string.h>
#include "dbg_test.h"
#include "fdpkg.h"

#define FD_BASE 0x10110000000ull

static _Alignas(8) u8 buf[FDPKG_PKG_SIZE];
static u8 zeros_fd[FDPKG_FD_SIZE];
static u8 zeros[FDPKG_PKG_SIZE];

static void seal(u8 *b)
{
    ((struct fdpkg_hdr *)b)->hdr_crc32 = fdpkg_crc32(b, offsetof(struct fdpkg_hdr, hdr_crc32));
}

static void mk_hdr(u8 *b)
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
    h->fd_base = FD_BASE;
    h->fv_off = 0x20000;
    h->fv_size = 0x7e0000;
    h->fd_crc32 = 0x1ad2bc45;
    h->object_size = OB_OBJECT_SIZE;
    strcpy(h->payload_tag, "p");
    strcpy(h->fd_tag, "f");
    seal(b);
}

TEST(crc_matches_zlib)
{
    CHECK_EQ(fdpkg_crc32(zeros_fd, sizeof zeros_fd), 0x1ad2bc45);
    CHECK_EQ(offsetof(struct fdpkg_hdr, hdr_crc32), 120);
}

TEST(hdr_canonical_ok)
{
    const struct fdpkg_hdr *h;

    mk_hdr(buf);
    CHECK_EQ(((struct fdpkg_hdr *)buf)->hdr_crc32, 0xb30be004); /* obpack.py build_hdr of this header (v2, slot), object_size OB_OBJECT_SIZE 0x2844000 */
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE, FD_BASE, &h), FDPKG_OK);
    CHECK_EQ(h->fv_size, 0x7e0000);
}

TEST(hdr_absent_and_no_fd)
{
    const struct fdpkg_hdr *h;

    CHECK_EQ(fdpkg_check_hdr(zeros, sizeof zeros, FD_BASE, &h), FDPKG_ABSENT);
    mk_hdr(buf);
    ((struct fdpkg_hdr *)buf)->flags = FDPKG_HAS_SLOT;
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE, FD_BASE, &h), FDPKG_NO_FD);
}

TEST(hdr_refusals)
{
    const struct fdpkg_hdr *h;
    struct fdpkg_hdr *w = (struct fdpkg_hdr *)buf;
    u64 avail = FDPKG_PKG_SIZE;

    mk_hdr(buf);
    w->hdr_crc32 ^= 1;
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->version = 3;
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->slot_size = 0x1000; /* HAS_SLOT with another slot size */
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->slot_off = 0x2000;
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->flags = FDPKG_HAS_FD; /* a slot described without the flag */
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->object_size = OB_OBJECT_SIZE_L2; /* the layout-2 size under a v2 header */
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->fd_base = 0x10020000000ull;
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->object_size = 0x1600000;
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->object_size = OB_KC_OBJECT_SIZE; /* a package packed into the kernel-collection object (obpack.py pack-kc) */
    seal(buf);
    CHECK(fdpkg_check_hdr(buf, avail, FD_BASE, &h) != FDPKG_BAD_HDR);
    mk_hdr(buf);
    w->fd_size = 0x400000;
    seal(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, avail - 1, FD_BASE, &h), FDPKG_BAD_HDR);
}

TEST(fd_crc)
{
    const struct fdpkg_hdr *h;

    mk_hdr(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE, FD_BASE, &h), FDPKG_OK);
    CHECK_EQ(fdpkg_check_fd(h, zeros_fd), FDPKG_OK);
    zeros_fd[0x7fffff] = 1;
    CHECK_EQ(fdpkg_check_fd(h, zeros_fd), FDPKG_BAD_CRC);
}

TEST(peek_gives_the_base_the_header_names_and_nothing_else_is_checked)
{
    u64 base = 0;

    mk_hdr(buf);
    CHECK_EQ(fdpkg_peek_fd_base(buf, FDPKG_PKG_SIZE, &base), FDPKG_OK);
    CHECK_EQ(base, FD_BASE); /* the M5 value stage 1 used as a literal: the header says the same */
    /* a package built for another base: the base is reported, the caller decides; check_hdr with the old literal refuses it */
    ((struct fdpkg_hdr *)buf)->fd_base = 0x10200000000ull;
    seal(buf);
    base = 0;
    CHECK_EQ(fdpkg_peek_fd_base(buf, sizeof buf, &base), FDPKG_OK);
    CHECK_EQ(base, 0x10200000000ull);
    /* only the header is needed: no FD bytes behind it */
    CHECK_EQ(fdpkg_peek_fd_base(buf, sizeof(struct fdpkg_hdr), &base), FDPKG_OK);
}

TEST(peek_refuses_what_check_hdr_refuses_except_the_base)
{
    u64 base = 0x55;

    CHECK_EQ(fdpkg_peek_fd_base(zeros, sizeof zeros, &base), FDPKG_ABSENT);
    CHECK_EQ(fdpkg_peek_fd_base(buf, 8, &base), FDPKG_ABSENT);
    CHECK_EQ(base, 0x55); /* untouched on every refusal */
    mk_hdr(buf);
    ((struct fdpkg_hdr *)buf)->fd_base ^= 1; /* a flipped bit under the old CRC */
    CHECK_EQ(fdpkg_peek_fd_base(buf, sizeof buf, &base), FDPKG_BAD_HDR);
    mk_hdr(buf);
    ((struct fdpkg_hdr *)buf)->fd_size = 0x1000;
    seal(buf);
    CHECK_EQ(fdpkg_peek_fd_base(buf, sizeof buf, &base), FDPKG_BAD_HDR);
    mk_hdr(buf);
    ((struct fdpkg_hdr *)buf)->fd_base = 0;
    seal(buf);
    CHECK_EQ(fdpkg_peek_fd_base(buf, sizeof buf, &base), FDPKG_BAD_HDR); /* a zero base names nothing */
    CHECK_EQ(base, 0x55);
    CHECK_EQ(fdpkg_peek_fd_base(buf, sizeof buf, NULL), FDPKG_BAD_HDR);
}

TEST(v2_slot_is_outside_the_header_crc_and_the_fd_follows_it)
{
    const struct fdpkg_hdr *h;
    u32 crc;

    mk_hdr(buf);
    crc = ((struct fdpkg_hdr *)buf)->hdr_crc32;
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE, FD_BASE, &h), FDPKG_OK);
    CHECK_EQ(fdpkg_fd_off(h), 0x44000);
    CHECK_EQ(fdpkg_pkg_size(h), 0x844000);
    CHECK(fdpkg_slot(h) == buf + 0x4000);
    memset(buf + FDPKG_SLOT_OFF, 0xa5, FDPKG_SLOT_SIZE); /* a filled slot: the header, its CRC and the FD offset do not change */
    CHECK_EQ(((struct fdpkg_hdr *)buf)->hdr_crc32, crc);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE, FD_BASE, &h), FDPKG_OK);
    CHECK_EQ(fdpkg_fd_off(h), 0x44000);
    memset(buf + FDPKG_SLOT_OFF, 0, FDPKG_SLOT_SIZE);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE - 1, FD_BASE, &h), FDPKG_BAD_HDR); /* the whole package must be there */
}

/* a layout-2 header: version 1, CRC over 112 bytes at offset 112, no slot */
static void mk_hdr_v1(u8 *b)
{
    struct fdpkg_hdr *h = (struct fdpkg_hdr *)b;
    u32 crc;

    mk_hdr(b);
    h->version = FDPKG_VERSION_1;
    h->flags = FDPKG_HAS_FD;
    h->object_size = OB_OBJECT_SIZE_L2;
    h->slot_off = h->slot_size = 0;
    crc = fdpkg_crc32(b, 112);
    memcpy(b + 112, &crc, 4);
    memset(b + 116, 0, 8);
}

TEST(v1_header_still_parses_without_a_slot)
{
    const struct fdpkg_hdr *h;
    struct fdpkg_hdr *w = (struct fdpkg_hdr *)buf;
    u32 crc;

    mk_hdr_v1(buf);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE_V1, FD_BASE, &h), FDPKG_OK);
    CHECK_EQ(fdpkg_fd_off(h), 0x4000);
    CHECK_EQ(fdpkg_pkg_size(h), 0x804000);
    CHECK(fdpkg_slot(h) == NULL);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE_V1 - 1, FD_BASE, &h), FDPKG_BAD_HDR);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE_V1, FD_BASE + 1, &h), FDPKG_BAD_HDR);
    w->fd_crc32 ^= 1; /* a changed field under the old CRC */
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE_V1, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr_v1(buf);
    w->object_size = OB_OBJECT_SIZE; /* the layout-3 size under a v1 header */
    crc = fdpkg_crc32(buf, 112);
    memcpy(buf + 112, &crc, 4);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE_V1, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr_v1(buf);
    w->flags = FDPKG_HAS_FD | FDPKG_HAS_SLOT; /* v1 has no slot flag */
    crc = fdpkg_crc32(buf, 112);
    memcpy(buf + 112, &crc, 4);
    CHECK_EQ(fdpkg_check_hdr(buf, FDPKG_PKG_SIZE_V1, FD_BASE, &h), FDPKG_BAD_HDR);
    mk_hdr_v1(buf);
    {
        u64 base = 0;
        CHECK_EQ(fdpkg_peek_fd_base(buf, FDPKG_PKG_SIZE_V1, &base), FDPKG_OK);
        CHECK_EQ(base, FD_BASE);
    }
}
