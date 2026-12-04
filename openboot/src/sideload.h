/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Sideloading over the debug link: the host pushes bytes into the sideload window over KIS portal 0x10 (dbg_sideload.c) and the monitor
 * starts them, either as the firmware (`sideload fd`) or as a new OpenBoot image (`sideload image`). This file is the pure part: the
 * window, the checks of what was pushed, and the plan of the handover. No I/O, no hardware: tests/dbg_host/test_sideload.c runs it on
 * buffers. sideload_main.c is the main core's side.
 *
 * The window. One block of DRAM, SL_WINDOW_SIZE bytes, taken from the heap (heapblock_alloc_aligned) before the debug core starts. It is
 * free by construction while the main core sits in the debug loop and nothing has been launched: the heap hands every byte out once, and
 * skips the DBG region, the lifeline region, the legacy UEFI window and everything from the default FD base to the end of DRAM
 * (heap_holes.h), so the window overlaps the running image, the heap's other blocks, those regions, the staging of the embedded FD
 * (OB_FD_BASE, where fd_embed_stage and `sideload fd` put the FD) and the RAM a `uefi launch` gives the guest by construction,
 * not by a list kept in step. It lies above the running image (the heap starts at top_of_kernel_data). Its top page holds the relocation
 * stub of `sideload image`; the host's data must stay below it.
 */

#ifndef SIDELOAD_H
#define SIDELOAD_H

#include "fdpkg.h"
#include "types.h"

#define SL_WINDOW_SIZE  0x4000000ULL /* 64 MiB: the KC object (0x3000000) is 48 MiB, a full object (openboot-full.bin, 0x2844000) 40 MiB, the FD 8 MiB */
#define SL_WINDOW_ALIGN 0x4000ULL    /* the DART and stage-2 page */
#define SL_STUB_SIZE    0x4000ULL    /* the page at the top of the window the relocation stub runs from */
#define SL_ALIGN        64ULL        /* a staged range starts on a cache line (the stub copies 16 bytes at a time) */
#define SL_ENTRY_OFF    0x800ULL     /* a raw OpenBoot image is entered here (docs/chainload.md, chainload2.py -r) */
#define SL_TAIL_MAX     0x4000ULL    /* what a plain image over a larger object leaves of the old package header: one page, cleared */

/* The flags of the sideload commands, the DBG_SL_* bits of the mailbox */
#define SL_FULL  1u
#define SL_CHECK 2u
#define SL_CRC   4u
#define SL_KC    8u /* image: a kernel-collection-layout object (openboot-nobx-kc.macho), sl_kc_image_plan */
#define SL_NOSLOT 16u /* image: the handover leaves the next image no install slot (the empty-slot hardware gate); only ever less authority, never more */

/* The kernel-collection layout an image pushed with `sideload image kc` must have (tools/tso-kc/openboot-nobx-kc.ld): a little-endian arm64 MH_FILESET Mach-O,
 * __TEXT_EXEC at file offset SL_KC_TEXT_EXEC_OFF (iBoot locks every core's RVBAR at that page of the installed KC, and the park pad lies behind it), the
 * LC_UNIXTHREAD pc at SL_KC_ENTRY_OFF, no __TEXT_BOOT_EXEC (that would be the SPTM layout), every segment linear (vmaddr - fileoff the same) and inside the file. */
#define SL_KC_TEXT_EXEC_OFF 0x800000ULL /* layout 2 (was 0x200000): openboot-nobx-kc.ld KC_TEXT_EXEC_OFF */
#define SL_KC_ENTRY_OFF     (SL_KC_TEXT_EXEC_OFF + SL_ENTRY_OFF)
/* The size of __TEXT_EXEC in every KC build (openboot-nobx-kc.ld KC_TEXT_SIZE). iBoot makes the installed KC's __TEXT_EXEC read-only to the secondary cores (run
 * secboot-a8b-off1, 2026-11-16: an image whose .data started inside it never started the debug core), so an image sideloaded into a KC install must have its text
 * end at or above the installed one's. Every KC build has exactly this size, so the rule holds by construction; a KC with another size is refused. */
#define SL_KC_TEXT_SIZE     0x400000ULL
#define SL_KC_MAX_CMDS      16u

struct sl_window {
    u64 base, size; /* size 0: no window */
};

/* The window's verification. The debug core writes the window, so it proves every page of the block writable (dbg_sideload.h, the mailbox's sl_vstate) and
 * answers with the longest run of pages that passed. A block with a run of SL_WINDOW_MIN or more (the larger object, the KC, and the stub page) is taken as the window,
 * shrunk to that run; a shorter one is given up for another heap block, SL_WINDOW_TRIES blocks at most, and then the longest run seen is the window if it holds at
 * least the firmware package and the stub page (SL_WINDOW_FLOOR), else there is none. Pure: sideload_main.c asks, waits and takes the blocks. */
#define SL_WINDOW_MIN   (OB_MAX_OBJECT_SIZE + SL_STUB_SIZE)
#define SL_WINDOW_FLOOR (FDPKG_PKG_SIZE + SL_STUB_SIZE)
#define SL_WINDOW_TRIES 3

struct sl_verify {
    u32 tries;            /* verdicts taken so far */
    struct sl_window best; /* the longest run any of them had */
};

enum sl_vact {
    SL_V_ACCEPT,   /* the run is the window */
    SL_V_RETRY,    /* take another heap block and ask again */
    SL_V_FALLBACK, /* out of tries: *use is the longest run seen, which the debug core must be asked to prove again when it is not the last one */
    SL_V_NONE,     /* out of tries and no run is good enough: no window */
};

/* The next step after the debug core answered with `got` for the block just asked: *use is what to use for ACCEPT and FALLBACK, empty for NONE. */
enum sl_vact sl_verify_step(struct sl_verify *v, const struct sl_window *got, struct sl_window *use);

/* The stub page: the last SL_STUB_SIZE bytes of the window. */
static inline u64 sl_stub_addr(const struct sl_window *w)
{
    return w->base + w->size - SL_STUB_SIZE;
}

/* NULL, or why [addr, addr + len) may not be read as pushed data: no window, a start that is not SL_ALIGN aligned, a range that leaves
 * the window or reaches the stub page, or one that wraps. */
const char *sl_range_check(const struct sl_window *w, u64 addr, u64 len);

/* NULL, or why the bytes [addr, addr + len) fail the CRC the host named (SL_CRC in flags: want is the CRC-32, zlib, of those bytes).
 * *got is the CRC computed, whether or not it was asked for. p reads the bytes (the same range). */
const char *sl_crc_check(const u8 *p, u64 len, u32 flags, u32 want, u32 *got);

/* ---- sideload fd ---- */

struct sl_fd_plan {
    bool package;          /* an OBFDPKG1 package (16 KiB header, then the FD) rather than a bare FD */
    u64 fd_base, fd_size;  /* where the FD runs and how big it is: the copy's destination and length */
    u64 fv_base, fv_size;
    u64 entry;             /* what the FD names at FD+4 */
    u32 fd_crc;            /* CRC-32 (zlib) of the FD: the package's own when it is one, else computed (nothing to compare it with) */
    const u8 *fd;          /* the FD's bytes in the window (p, or p behind the package header) */
    char tag[32];          /* a package's fd_tag; empty for a bare FD */
};

/* The FD a `sideload fd <addr> <len>` would start: a package of exactly FDPKG_PKG_SIZE bytes (header, slot; layout 2: FDPKG_PKG_SIZE_V1, header only), CRC of the header and
 * of the FD, shape) or a bare FD of FDPKG_FD_SIZE bytes (shape only, there is no CRC in it to check), at the default FD base either way
 * (OB_FD_BASE: the base the package header of this image names, the base every FD of this firmware is built for). NULL with *plan filled, or why not. p reads the bytes at addr. */
const char *sl_fd_plan(const struct sl_window *w, const u8 *p, u64 addr, u64 len, struct sl_fd_plan *plan);

/* ---- sideload image ---- */

/* How the handover of `sideload image` runs: the relocation stub (the one chainload_image uses, chainload_asm.S) is copied to the stub page;
 * it copies copy_len bytes from src to dst, a 16-byte pair at a time with a data cache clean and an instruction cache invalidate to each,
 * with the MMU and the caches off, then branches to entry with x0 = the boot args. The registers are m1n1's chainload: x0 boot args,
 * x1 src, x2 dst, x3 length, x4 entry (docs/chainload.md). */
struct sl_image_plan {
    u64 src;      /* the image in the window */
    u64 dst;      /* where the running image lies: the new one runs at the same base, as chainload2.py --inplace places it */
    u64 len;      /* the image's own length */
    u64 tail;     /* zero bytes the stub copies behind it, where the running object was longer (a plain image over a full object) */
    u64 copy_len; /* len + tail, what the stub copies */
    u64 entry;    /* dst + SL_ENTRY_OFF */
    u64 stub;     /* the stub page */
    u64 boot_args;
    char tag[40]; /* the build tag the image carries (##openboot_ver## ...), for the reply */
};

/* The image a `sideload image <addr> <len> [full]` would start, or why not:
 *  - the range is inside the window and below the stub page, 64-byte aligned (sl_range_check), the tail included;
 *  - the length is exactly OB_IMAGE_SPAN (openboot.bin) or, with SL_FULL, OB_OBJECT_SIZE (openboot-full.bin, layout 3) or, for one release,
 *    OB_OBJECT_SIZE_L2 (layout 2): no other size is an image, and the package's version must be the one the length names;
 *  - it carries the ##openboot_ver## build tag (version_tag in main.c) and is not all one word, the vector table at 0 and the entry at
 *    SL_ENTRY_OFF are code (a non-zero, non-0xffffffff word each);
 *  - with SL_FULL the package behind the image span is a valid OBFDPKG1 package (header CRC, FD CRC, the FD's shape) for the default FD
 *    base; without it, no package is promised (the tail page is cleared);
 *  - it fits in front of what iBoot left behind the running object: len <= running_size, running_size being the distance from dst to the
 *    first iBoot blob (RTBuddySeg) the ADT names, 0 when the ADT has none (refused);
 *  - the destination [dst, dst + copy_len) overlaps neither the window, the DBG region nor the lifeline region.
 * p reads the bytes at addr. */
const char *sl_image_plan(const struct sl_window *w, const u8 *p, u64 addr, u64 len, u32 flags, u64 dst, u64 running_size,
                          u64 boot_args, struct sl_image_plan *plan);

/* The parse of a kernel-collection image's load commands (sl_kc_parse): what it found, for the plan and the reply. */
struct sl_kc_info {
    u64 va_base;      /* vmaddr - fileoff, the same for every segment */
    u64 entry_off;    /* LC_UNIXTHREAD pc - va_base */
    u64 text_off, text_size; /* __TEXT_EXEC */
    u64 file_end;     /* the highest fileoff + filesize */
    u32 nsegs;
};

/* NULL with *kc filled when the len bytes at p are the KC layout above, or why not. Reads only inside [p, p + len): every offset and size is checked before it is used
 * (a header page, ncmds <= SL_KC_MAX_CMDS, sizeofcmds inside the header page, each cmdsize 8-aligned and inside sizeofcmds, no overflow). Pure: test_sideload.c. */
const char *sl_kc_parse(const u8 *p, u64 len, struct sl_kc_info *kc);

/* The image a `sideload image kc <addr> <len>` would start, or why not. The checks of sl_image_plan, with the KC's: the length is exactly OB_KC_OBJECT_SIZE and at most
 * running_size, the segments end at the file's end, sl_kc_parse passes, __TEXT_EXEC is SL_KC_TEXT_SIZE bytes, the words at SL_KC_TEXT_EXEC_OFF (the vector table) and the entry are code, the
 * build tag is in the first OB_IMAGE_SPAN bytes, and the running image is the same layout: run_vec_off (this image's _vectors_start - _base) is SL_KC_TEXT_EXEC_OFF, so
 * iBoot's RVBAR, the park pad and the new image's vectors are the same page. Never with SL_FULL (a KC carries no FD package). entry = dst + SL_KC_ENTRY_OFF. */
const char *sl_kc_image_plan(const struct sl_window *w, const u8 *p, u64 addr, u64 len, u32 flags, u64 dst, u64 running_size, u64 boot_args,
                             u64 run_vec_off, struct sl_image_plan *plan, struct sl_kc_info *kc);

/* What the stub does, on a flat model of memory mem (mem_base is the address of mem[0]): copy copy_len bytes from src to dst, 16 bytes
 * at a time, src first then dst. Test model of chainload_asm.S's loop; the real bytes run in tests/dbg_host/check_sideload_stub.sh. Returns
 * false when a 16-byte unit lies outside mem. */
bool sl_stub_model(u8 *mem, u64 mem_base, u64 mem_len, u64 src, u64 dst, u64 copy_len);

/* How the debug core parks for a handover (sideload_main.c). rvbar = its RVBAR word (cpu-impl-reg + 0), vectors = this image's _vectors_start, base = _base,
 * pad_kept = the image that replaces this one carries this image's park pad at the same address (the give, which keeps the image, passes true).
 * PAD: the park pad in the image text (DBG_PARK_ABI 2): the only place a secondary may fetch from with the MMU off on a kernel-collection install, and fine anywhere.
 * SLOT: the routine in the DBG-region slot (ABI 1): only on a raw install (vectors at the image base), for a pushed image without the pad.
 * NOT_INSTALLED_LAYOUT: iBoot's RVBAR for the core is not this image's vectors: this image is not the layout of the installed object (a plain image on a KC install),
 * no MMU-off fetch of this image is known to be allowed, and the next image could not be entered either.
 * NO_PAD: a KC-layout image whose replacement does not keep the pad: the parked core would run whatever the copy writes there. */
enum sl_park_how { SL_PARK_PAD, SL_PARK_SLOT, SL_PARK_NOT_INSTALLED_LAYOUT, SL_PARK_NO_PAD };
enum sl_park_how sl_park_how(u64 rvbar, u64 vectors, u64 base, bool pad_kept);
const char *sl_park_how_name(enum sl_park_how h);

#endif
