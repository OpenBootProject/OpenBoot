/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "fdpkg.h"

_Static_assert(OB_OBJECT_SIZE == OB_IMAGE_SPAN + FDPKG_HDR_SIZE + FDPKG_SLOT_SIZE + FDPKG_FD_SIZE, "the full object is the image, the package header, the slot and the FD");
_Static_assert(OB_OBJECT_SIZE_L2 == OB_IMAGE_SPAN + FDPKG_HDR_SIZE + FDPKG_FD_SIZE, "the layout-2 object is the image, the package header and the FD");
_Static_assert(OB_KC_PAYLOAD_OFF == OB_KC_OBJECT_SIZE - 0x4000u - FDPKG_HDR_SIZE - FDPKG_SLOT_SIZE - FDPKG_FD_SIZE, "the KC's package ends at its __LINKEDIT page");
_Static_assert(FDPKG_SLOT_OFF == FDPKG_HDR_SIZE, "the slot follows the header");
_Static_assert(offsetof(struct fdpkg_hdr, hdr_crc32) == 120 && sizeof(struct fdpkg_hdr) <= FDPKG_HDR_SIZE, "the v2 header ends with its CRC at 120");

u32 fdpkg_crc32(const u8 *p, u64 n)
{
    static const u32 nib[16] = {0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
                                0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c};
    u32 c = 0xffffffffu;

    for (u64 i = 0; i < n; i++) {
        c ^= p[i];
        c = (c >> 4) ^ nib[c & 15];
        c = (c >> 4) ^ nib[c & 15];
    }
    return ~c;
}

/* The header fields every user of the package checks, without the base and without the FD behind it. v1 (layout 2) has its CRC over 112 bytes at
 * offset 112 and no slot; v2 has slot_off and slot_size before a CRC over 120 bytes. */
static enum fdpkg_rc check_hdr_fields(const struct fdpkg_hdr *h, u64 avail)
{
    static const char magic[8] = FDPKG_MAGIC;
    const u8 *b = (const u8 *)h;
    u32 crc_off;

    if (avail < sizeof(struct fdpkg_hdr))
        return FDPKG_ABSENT;
    for (u32 i = 0; i < 8; i++)
        if (h->magic[i] != (u8)magic[i])
            return FDPKG_ABSENT;
    if (h->version != FDPKG_VERSION && h->version != FDPKG_VERSION_1)
        return FDPKG_BAD_HDR;
    crc_off = h->version == FDPKG_VERSION ? (u32)offsetof(struct fdpkg_hdr, hdr_crc32) : 112u;
    if (fdpkg_crc32(b, crc_off) != ((u32)b[crc_off] | (u32)b[crc_off + 1] << 8 | (u32)b[crc_off + 2] << 16 | (u32)b[crc_off + 3] << 24))
        return FDPKG_BAD_HDR;
    if (h->hdr_size != FDPKG_HDR_SIZE || h->fd_size != FDPKG_FD_SIZE)
        return FDPKG_BAD_HDR;
    if (h->version == FDPKG_VERSION_1) {
        if (h->object_size != OB_OBJECT_SIZE_L2 && h->object_size != OB_KC_OBJECT_SIZE)
            return FDPKG_BAD_HDR;
        if (h->flags & FDPKG_HAS_SLOT)
            return FDPKG_BAD_HDR;
    } else {
        if (h->object_size != OB_OBJECT_SIZE && h->object_size != OB_KC_OBJECT_SIZE)
            return FDPKG_BAD_HDR;
        if (h->flags & FDPKG_HAS_SLOT ? (h->slot_off != FDPKG_SLOT_OFF || h->slot_size != FDPKG_SLOT_SIZE) : (h->slot_off || h->slot_size))
            return FDPKG_BAD_HDR;
    }
    return FDPKG_OK;
}

static bool has_slot(const struct fdpkg_hdr *h)
{
    return h->version == FDPKG_VERSION && (h->flags & FDPKG_HAS_SLOT);
}

u32 fdpkg_fd_off(const struct fdpkg_hdr *h)
{
    return h->hdr_size + (has_slot(h) ? h->slot_size : 0);
}

const u8 *fdpkg_slot(const struct fdpkg_hdr *h)
{
    return has_slot(h) ? (const u8 *)h + h->slot_off : NULL;
}

u64 fdpkg_pkg_size(const struct fdpkg_hdr *h)
{
    return (u64)fdpkg_fd_off(h) + h->fd_size;
}

enum fdpkg_rc fdpkg_peek_fd_base(const void *p, u64 avail, u64 *base)
{
    const struct fdpkg_hdr *h = p;
    enum fdpkg_rc rc = check_hdr_fields(h, avail);

    if (rc != FDPKG_OK)
        return rc;
    if (!base || !h->fd_base)
        return FDPKG_BAD_HDR;
    *base = h->fd_base;
    return FDPKG_OK;
}

enum fdpkg_rc fdpkg_check_hdr(const void *p, u64 avail, u64 want_fd_base, const struct fdpkg_hdr **out)
{
    const struct fdpkg_hdr *h = p;
    enum fdpkg_rc rc = check_hdr_fields(h, avail);

    if (rc != FDPKG_OK)
        return rc;
    if (h->fd_base != want_fd_base)
        return FDPKG_BAD_HDR;
    if (avail < fdpkg_pkg_size(h))
        return FDPKG_BAD_HDR;
    *out = h;
    return (h->flags & FDPKG_HAS_FD) ? FDPKG_OK : FDPKG_NO_FD;
}

enum fdpkg_rc fdpkg_check_fd(const struct fdpkg_hdr *h, const u8 *fd)
{
    return fdpkg_crc32(fd, h->fd_size) == h->fd_crc32 ? FDPKG_OK : FDPKG_BAD_CRC;
}
