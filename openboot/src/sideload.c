/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "sideload.h"
#include "dbg/dbg_region.h"
#include "lifeline.h"
#include "uefi_fd_check.h"
#include "uefi_launch.h"

static u32 le32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

enum sl_vact sl_verify_step(struct sl_verify *v, const struct sl_window *got, struct sl_window *use)
{
    v->tries++;
    if (got->size > v->best.size)
        v->best = *got;
    *use = (struct sl_window){0, 0};
    if (got->size >= SL_WINDOW_MIN) {
        *use = *got;
        return SL_V_ACCEPT;
    }
    if (v->tries < SL_WINDOW_TRIES)
        return SL_V_RETRY;
    if (v->best.size >= SL_WINDOW_FLOOR) {
        *use = v->best;
        return SL_V_FALLBACK;
    }
    return SL_V_NONE;
}

const char *sl_range_check(const struct sl_window *w, u64 addr, u64 len)
{
    if (!w->size || w->size <= SL_STUB_SIZE)
        return "no sideload window";
    if (!len)
        return "empty range";
    if (addr % SL_ALIGN)
        return "address is not 64-byte aligned";
    if (addr < w->base || addr - w->base > w->size - SL_STUB_SIZE || len > w->size - SL_STUB_SIZE - (addr - w->base))
        return "range is not inside the sideload window (its top page is the stub's)";
    return NULL;
}

const char *sl_crc_check(const u8 *p, u64 len, u32 flags, u32 want, u32 *got)
{
    *got = fdpkg_crc32(p, len);
    if ((flags & SL_CRC) && *got != want)
        return "crc32 of the staged bytes is not the one named";
    return NULL;
}

/* The shape check fd_embed.c makes of an embedded FD, on a package header's own fields */
static const char *fd_shape(const struct fdpkg_hdr *h, const u8 *fd, u64 *entry)
{
    return uefi_fd_check(fd, fd + h->fv_off, h->fd_base, h->fd_size, h->fd_base + h->fv_off, h->fv_size, entry);
}

const char *sl_fd_plan(const struct sl_window *w, const u8 *p, u64 addr, u64 len, struct sl_fd_plan *plan)
{
    const struct fdpkg_hdr *h = NULL;
    const char *why;
    u64 entry = 0;

    *plan = (struct sl_fd_plan){0};
    why = sl_range_check(w, addr, len);
    if (why)
        return why;
    if (len == FDPKG_PKG_SIZE || len == FDPKG_PKG_SIZE_V1) {
        switch (fdpkg_check_hdr(p, len, OB_FD_BASE, &h)) {
            case FDPKG_OK:
                break;
            case FDPKG_ABSENT:
                return "no OBFDPKG1 package header (a bare FD is exactly 8 MiB)";
            case FDPKG_NO_FD:
                return "the package carries no FD";
            default:
                return "the package header is bad (CRC, version, sizes or FD base)";
        }
        if (fdpkg_pkg_size(h) != len)
            return "the package header is bad (CRC, version, sizes or FD base)"; /* a v2 header over 0x804000 bytes, or a v1 over 0x844000 */
        if (fdpkg_check_fd(h, p + fdpkg_fd_off(h)) != FDPKG_OK)
            return "the package's FD fails its CRC";
        why = fd_shape(h, p + fdpkg_fd_off(h), &entry);
        if (why)
            return why;
        plan->package = true;
        plan->fd_base = h->fd_base;
        plan->fd_size = h->fd_size;
        plan->fv_base = h->fd_base + h->fv_off;
        plan->fv_size = h->fv_size;
        plan->fd = p + fdpkg_fd_off(h);
        plan->fd_crc = h->fd_crc32;
        for (u32 i = 0; i < sizeof plan->tag - 1 && h->fd_tag[i]; i++)
            plan->tag[i] = h->fd_tag[i];
    } else if (len == FDPKG_FD_SIZE) {
        plan->fd_base = OB_FD_BASE;
        plan->fd_size = FDPKG_FD_SIZE;
        plan->fv_base = OB_FV_BASE;
        plan->fv_size = UEFI_FV_SIZE_DEFAULT;
        plan->fd = p;
        why = uefi_fd_check(p, p + UEFI_FV_OFF_DEFAULT, plan->fd_base, plan->fd_size, plan->fv_base,
                            plan->fv_size, &entry);
        if (why)
            return why;
        plan->fd_crc = fdpkg_crc32(p, len);
    } else {
        return "an FD is a package of 0x844000 bytes (layout 2: 0x804000) or a bare FD of 0x800000";
    }
    plan->entry = entry;
    return NULL;
}

/* The marker of main.c's version_tag ("##openboot_ver##" and the build tag behind it). It is two arrays here, never the contiguous string: the marker
 * must occur in an image exactly once (tests/dbg_host/check_image_tag.sh), at the real tag, and not in the strings of this check or of the monitor's help. */
static const char ver_a[] = "##openboot_";
static const char ver_b[] = "ver##";

static bool find_tag(const u8 *p, u64 len, char *tag, u32 tag_max)
{
    const u32 la = sizeof ver_a - 1, lb = sizeof ver_b - 1, mlen = la + lb;

    if (len < mlen)
        return false;
    for (u64 i = 0; i + mlen <= len; i++) {
        u32 j = 0;

        if (p[i] != (u8)ver_a[0])
            continue;
        while (j < la && p[i + j] == (u8)ver_a[j])
            j++;
        if (j < la)
            continue;
        while (j < mlen && p[i + j] == (u8)ver_b[j - la])
            j++;
        if (j < mlen)
            continue;
        j = 0;
        while (i + mlen + j < len && j < tag_max - 1 && p[i + mlen + j] >= 0x20 && p[i + mlen + j] < 0x7f) {
            tag[j] = p[i + mlen + j];
            j++;
        }
        tag[j] = 0;
        return true;
    }
    return false;
}

static bool overlaps(u64 a, u64 alen, u64 b, u64 blen)
{
    return a < b + blen && b < a + alen;
}

const char *sl_image_plan(const struct sl_window *w, const u8 *p, u64 addr, u64 len, u32 flags, u64 dst, u64 running_size,
                          u64 boot_args, struct sl_image_plan *plan)
{
    const struct fdpkg_hdr *h = NULL;
    const char *why;
    u64 tail = 0, vec, entry_word;

    *plan = (struct sl_image_plan){0};
    if (flags & SL_KC)
        return "a KC image goes through sl_kc_image_plan";
    why = sl_range_check(w, addr, len);
    if (why)
        return why;
    if ((flags & SL_FULL) ? (len != OB_OBJECT_SIZE && len != OB_OBJECT_SIZE_L2) : len != OB_IMAGE_SPAN)
        return (flags & SL_FULL) ? "a full object (openboot-full.bin) is exactly 0x2844000 bytes (layout 3; 0x2804000 of layout 2 is accepted for one release; 0x1604000 was layout 1)"
                                 : "an image (openboot.bin) is exactly 0x2000000 bytes (layouts 2 and 3; 0xe00000 was layout 1); add `full` for an object with the FD";
    if (!running_size)
        return "the running object's size is unknown (no RTBuddySeg in the ADT memory map)";
    if (len > running_size)
        return "the image is longer than the running object: it would overwrite what iBoot left behind it";
    if (dst % SL_ALIGN)
        return "the running image is not 64-byte aligned";
    vec = le32(p);
    entry_word = le32(p + SL_ENTRY_OFF);
    if (!vec || vec == 0xffffffffu || !entry_word || entry_word == 0xffffffffu)
        return "the vector table or the entry (offset 0x800) is not code";
    if (!find_tag(p, OB_IMAGE_SPAN, plan->tag, sizeof plan->tag))
        return "no OpenBoot version tag: not an OpenBoot image";
    if (flags & SL_FULL) {
        switch (fdpkg_check_hdr(p + OB_IMAGE_SPAN, len - OB_IMAGE_SPAN, OB_FD_BASE, &h)) {
            case FDPKG_OK:
                break;
            case FDPKG_ABSENT:
                return "no OBFDPKG1 package behind the image";
            case FDPKG_NO_FD:
                return "the package behind the image carries no FD";
            default:
                return "the package header behind the image is bad (CRC, version, sizes or FD base)";
        }
        if (OB_IMAGE_SPAN + fdpkg_pkg_size(h) != len)
            return "the package header behind the image is bad (CRC, version, sizes or FD base)"; /* the package version must be the one the length names */
        if (fdpkg_check_fd(h, p + OB_IMAGE_SPAN + fdpkg_fd_off(h)) != FDPKG_OK)
            return "the package's FD fails its CRC";
        why = fd_shape(h, p + OB_IMAGE_SPAN + fdpkg_fd_off(h), &(u64){0});
        if (why)
            return why;
    } else if (running_size > len) {
        /* A plain image over a longer object: the old package header must not be found behind it by the new image */
        tail = running_size - len;
        tail = (tail < SL_TAIL_MAX ? tail : SL_TAIL_MAX) & ~15ULL;
    }
    /* The staged copy, the tail included, must also lie in the window below the stub page */
    why = sl_range_check(w, addr, len + tail);
    if (why)
        return why;
    if (overlaps(dst, len + tail, w->base, w->size) || overlaps(dst, len + tail, DBG_REGION_BASE, DBG_REGION_SIZE) ||
        overlaps(dst, len + tail, LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE))
        return "the destination overlaps the sideload window, the DBG region or the lifeline region";
    plan->src = addr;
    plan->dst = dst;
    plan->len = len;
    plan->tail = tail;
    plan->copy_len = len + tail;
    plan->entry = dst + SL_ENTRY_OFF;
    plan->stub = sl_stub_addr(w);
    plan->boot_args = boot_args;
    return NULL;
}

bool sl_stub_model(u8 *mem, u64 mem_base, u64 mem_len, u64 src, u64 dst, u64 copy_len)
{
    if (copy_len % 16)
        return false;
    for (u64 off = 0; off < copy_len; off += 16) {
        u64 s = src + off, d = dst + off;

        if (s < mem_base || s - mem_base + 16 > mem_len || d < mem_base || d - mem_base + 16 > mem_len)
            return false;
        for (u32 i = 0; i < 16; i++)
            mem[d - mem_base + i] = mem[s - mem_base + i];
    }
    return true;
}

enum sl_park_how sl_park_how(u64 rvbar, u64 vectors, u64 base, bool pad_kept)
{
    if ((rvbar & 0x0000fffffffff000ULL) != vectors)
        return SL_PARK_NOT_INSTALLED_LAYOUT;
    if (pad_kept)
        return SL_PARK_PAD;
    if (vectors == base)
        return SL_PARK_SLOT;
    return SL_PARK_NO_PAD;
}

const char *sl_park_how_name(enum sl_park_how h)
{
    return h == SL_PARK_PAD                    ? "the park pad in the image text"
           : h == SL_PARK_SLOT                 ? "the routine in the DBG-region slot (raw install)"
           : h == SL_PARK_NOT_INSTALLED_LAYOUT ? "refused: the core's RVBAR is not this image's vectors (not the installed object's layout: push an image of that layout)"
           : h == SL_PARK_NO_PAD               ? "refused: the pushed image does not carry this image's park pad at the same address (push an image of the installed layout)"
                                               : "unknown";
}

static u64 le64(const u8 *p)
{
    return (u64)le32(p) | (u64)le32(p + 4) << 32;
}

#define MH_MAGIC_64     0xfeedfacfu
#define MH_CPU_ARM64    0x0100000cu
#define MH_FILESET      0xcu
#define LC_UNIXTHREAD   0x5u
#define LC_SEGMENT_64   0x19u
#define ARM_THREAD64    6u
#define ARM_THREAD64_N  0x44u /* 32-bit words: x0..x28, fp, lr, sp, pc, cpsr + pad */
#define KC_HDR_SIZE     32u
#define KC_HDR_PAGE     0x4000u

static bool segname_is(const u8 *n, const char *want)
{
    u32 i = 0;

    for (; i < 16 && want[i]; i++)
        if (n[i] != (u8)want[i])
            return false;
    return i == 16 || n[i] == 0;
}

const char *sl_kc_parse(const u8 *p, u64 len, struct sl_kc_info *kc)
{
    u32 ncmds, sizeofcmds, threads = 0, texts = 0;
    u64 off, end, pc = 0;
    bool have_base = false;

    *kc = (struct sl_kc_info){0};
    if (len < KC_HDR_PAGE)
        return "a KC image is at least its 16 KiB header page";
    if (le32(p) != MH_MAGIC_64 || le32(p + 4) != MH_CPU_ARM64 || le32(p + 12) != MH_FILESET)
        return "not an arm64 MH_FILESET Mach-O (openboot-nobx-kc.macho)";
    ncmds = le32(p + 16);
    sizeofcmds = le32(p + 20);
    if (!ncmds || ncmds > SL_KC_MAX_CMDS || sizeofcmds > KC_HDR_PAGE - KC_HDR_SIZE)
        return "the load commands do not fit the header page";
    off = KC_HDR_SIZE;
    end = KC_HDR_SIZE + (u64)sizeofcmds;
    for (u32 i = 0; i < ncmds; i++) {
        u32 cmd, cmdsize;

        if (off + 8 > end)
            return "a load command runs past sizeofcmds";
        cmd = le32(p + off);
        cmdsize = le32(p + off + 4);
        if (cmdsize < 8 || cmdsize % 8 || cmdsize > end - off)
            return "a load command's size is bad";
        if (cmd == LC_UNIXTHREAD) {
            /* cmd, cmdsize, flavor, count, then the state: pc is register 32 */
            if (cmdsize < 16 + ARM_THREAD64_N * 4 || le32(p + off + 8) != ARM_THREAD64 || le32(p + off + 12) != ARM_THREAD64_N)
                return "LC_UNIXTHREAD is not one ARM_THREAD64 state";
            pc = le64(p + off + 16 + 32 * 8);
            threads++;
        } else if (cmd == LC_SEGMENT_64) {
            const u8 *seg = p + off;
            u64 vmaddr, vmsize, fileoff, filesize;

            if (cmdsize < 72)
                return "an LC_SEGMENT_64 is short";
            vmaddr = le64(seg + 24);
            vmsize = le64(seg + 32);
            fileoff = le64(seg + 40);
            filesize = le64(seg + 48);
            if (fileoff > len || filesize > len - fileoff)
                return "a segment lies outside the file";
            if (vmsize != filesize)
                return "a segment is not fully file-backed (vmsize != filesize)";
            if (vmaddr < fileoff)
                return "a segment's vmaddr is below its file offset";
            if (!have_base) {
                kc->va_base = vmaddr - fileoff;
                have_base = true;
            } else if (vmaddr - fileoff != kc->va_base) {
                return "the segments are not linear (vmaddr - fileoff differs)";
            }
            if (segname_is(seg + 8, "__TEXT_BOOT_EXEC"))
                return "a __TEXT_BOOT_EXEC segment (the SPTM layout) is not this KC";
            if (segname_is(seg + 8, "__TEXT_EXEC")) {
                kc->text_off = fileoff;
                kc->text_size = filesize;
                texts++;
            }
            if (fileoff + filesize > kc->file_end)
                kc->file_end = fileoff + filesize;
            kc->nsegs++;
        }
        off += cmdsize;
    }
    if (threads != 1)
        return "the KC has not exactly one LC_UNIXTHREAD";
    if (texts != 1)
        return "the KC has not exactly one __TEXT_EXEC";
    if (kc->text_off != SL_KC_TEXT_EXEC_OFF)
        return "__TEXT_EXEC is not at file offset 0x800000 (an older KC layout, 0x200000 in layout 1: its RVBAR page and park pad lie elsewhere)";
    if (pc < kc->va_base)
        return "the entry lies below the image";
    kc->entry_off = pc - kc->va_base;
    if (kc->entry_off != SL_KC_ENTRY_OFF)
        return "the entry is not __TEXT_EXEC + 0x800";
    if (kc->text_size < SL_ENTRY_OFF + 4)
        return "__TEXT_EXEC does not hold the entry";
    return NULL;
}

const char *sl_kc_image_plan(const struct sl_window *w, const u8 *p, u64 addr, u64 len, u32 flags, u64 dst, u64 running_size, u64 boot_args,
                             u64 run_vec_off, struct sl_image_plan *plan, struct sl_kc_info *kc)
{
    const char *why;
    u64 tail = 0, vec, entry_word;

    *plan = (struct sl_image_plan){0};
    *kc = (struct sl_kc_info){0};
    if (!(flags & SL_KC) || (flags & SL_FULL))
        return "a KC image is pushed with `kc` and never with `full` (it carries no FD package)";
    why = sl_range_check(w, addr, len);
    if (why)
        return why;
    if (len != OB_KC_OBJECT_SIZE)
        return "a KC image is exactly 0x3000000 bytes (OB_KC_OBJECT_SIZE, layout 2; 0x1700000 was layout 1: every KC build is padded to it)";
    if (!running_size)
        return "the running object's size is unknown (no RTBuddySeg in the ADT memory map)";
    if (len > running_size)
        return "the image is longer than the running object: it would overwrite what iBoot left behind it";
    if (dst % SL_ALIGN)
        return "the running image is not 64-byte aligned";
    if (run_vec_off != SL_KC_TEXT_EXEC_OFF)
        return "the running image is not the KC layout of this receiver (its vectors are not at +0x800000): iBoot's RVBAR would not be the new image's vectors";
    why = sl_kc_parse(p, len, kc);
    if (why)
        return why;
    if (kc->file_end != len)
        return "the segments do not cover the file to its end";
    if (kc->text_size != SL_KC_TEXT_SIZE)
        return "__TEXT_EXEC is not 0x400000 bytes (SL_KC_TEXT_SIZE): the installed KC's text is read-only to the secondaries, a shorter one would put .data there";
    vec = le32(p + SL_KC_TEXT_EXEC_OFF);
    entry_word = le32(p + SL_KC_ENTRY_OFF);
    if (!vec || vec == 0xffffffffu || !entry_word || entry_word == 0xffffffffu)
        return "the vector table or the entry (__TEXT_EXEC + 0x800) is not code";
    if (!find_tag(p, len < OB_IMAGE_SPAN ? len : OB_IMAGE_SPAN, plan->tag, sizeof plan->tag))
        return "no OpenBoot version tag: not an OpenBoot image";
    if (running_size > len) {
        tail = running_size - len;
        tail = (tail < SL_TAIL_MAX ? tail : SL_TAIL_MAX) & ~15ULL;
    }
    why = sl_range_check(w, addr, len + tail);
    if (why)
        return why;
    if (overlaps(dst, len + tail, w->base, w->size) || overlaps(dst, len + tail, DBG_REGION_BASE, DBG_REGION_SIZE) ||
        overlaps(dst, len + tail, LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE))
        return "the destination overlaps the sideload window, the DBG region or the lifeline region";
    plan->src = addr;
    plan->dst = dst;
    plan->len = len;
    plan->tail = tail;
    plan->copy_len = len + tail;
    plan->entry = dst + SL_KC_ENTRY_OFF;
    plan->stub = sl_stub_addr(w);
    plan->boot_args = boot_args;
    return NULL;
}
