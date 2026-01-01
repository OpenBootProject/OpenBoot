/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Is the memory at the default UEFI window a staged OPENBOOT.fd? Header-only and free of hardware
 * access so the host tests can run it on buffers. The checks are the ones uefi/tests/test_firmware.py
 * makes on the built FD: the OBUEFI01 magic at FD+8, the branch at FD+4 (FinalizeFirmware.py puts the
 * SEC entry displacement from the FD base there) landing in the SECFV page; plus the
 * "_FVH" signature of the main FV, which separates a staged FD from RAM that holds anything else.
 */

#ifndef OPENBOOT_UEFI_FD_CHECK_H
#define OPENBOOT_UEFI_FD_CHECK_H

#include "dbg/dbg_region.h"
#include "types.h"
#include "uefi_launch.h"

#define UEFI_FD_MAGIC_OFF      8
#define UEFI_FD_BRANCH_OFF     4
#define UEFI_FD_HEADER_BYTES   16 /* how much of the FD start uefi_fd_check reads */
#define UEFI_SECFV_OFF         0x10000ULL
#define UEFI_SECFV_END         0x20000ULL
#define UEFI_FV_LENGTH_OFF     32
#define UEFI_FV_SIG_OFF        40
#define UEFI_FV_HEADER_BYTES   48 /* how much of the FV start uefi_fd_check reads */

static inline u32 uefi_fd_le32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static inline u64 uefi_fd_le64(const u8 *p)
{
    return (u64)uefi_fd_le32(p) | (u64)uefi_fd_le32(p + 4) << 32;
}

/*
 * fd and fv are readable copies of the first UEFI_FD_HEADER_BYTES at fd_base and the first
 * UEFI_FV_HEADER_BYTES at fv_base. Returns NULL when the window holds a launchable FD and stores the
 * SEC entry the FD names in *entry; otherwise returns why it does not (a static string). The entry comes
 * from the FD, not from a constant: the SEC moves with every build (FD+0x11400, later FD+0x11800),
 * and the displacement at FD+4 is the one FinalizeFirmware.py computed for this very image.
 */
static inline const char *uefi_fd_window_check(u64 fd_base, u64 fd_size, u64 fv_base, u64 fv_size)
{
    if (fd_size < UEFI_SECFV_END || fv_base < fd_base || fv_base - fd_base > fd_size ||
        fv_size > fd_size - (fv_base - fd_base))
        return "the FD/FV window does not describe an FD";
    return NULL;
}

static inline const char *uefi_fd_check(const u8 *fd, const u8 *fv, u64 fd_base, u64 fd_size, u64 fv_base,
                                        u64 fv_size, u64 *entry)
{
    static const u8 magic[8] = {'O', 'B', 'U', 'E', 'F', 'I', '0', '1'};
    static const u8 fvh[4] = {'_', 'F', 'V', 'H'};
    u32 branch;
    u64 disp, fv_length;
    int i;

    const char *why = uefi_fd_window_check(fd_base, fd_size, fv_base, fv_size);

    if (why)
        return why;
    for (i = 0; i < 8; i++)
        if (fd[UEFI_FD_MAGIC_OFF + i] != magic[i])
            return "no OBUEFI01 at FD+8";
    branch = uefi_fd_le32(fd + UEFI_FD_BRANCH_OFF);
    if ((branch & 0xfc000000U) != 0x14000000U)
        return "FD+4 is not a branch";
    disp = (u64)(branch & 0x03ffffffU) << 2;
    if (disp < UEFI_SECFV_OFF || disp >= UEFI_SECFV_END)
        return "FD+4 branches outside the SEC FV";
    for (i = 0; i < 4; i++)
        if (fv[UEFI_FV_SIG_OFF + i] != fvh[i])
            return "no _FVH at the FV base";
    fv_length = uefi_fd_le64(fv + UEFI_FV_LENGTH_OFF);
    if (!fv_length || fv_length > fv_size)
        return "FV length does not fit the FV window";
    *entry = fd_base + disp;
    return NULL;
}

/*
 * The entry a launch uses: an explicit non-zero one as given, otherwise (0) the one the staged FD names, with
 * uefi_fd_check's validation. NULL with *entry set, or why the launch is refused (a static string). The FD and FV
 * headers are read, through read(), only after the window shape and ram_ok (uefi_window_policy accepts the base)
 * hold: a base the launch would refuse is never dereferenced. An explicit entry reads nothing.
 */
static inline const char *uefi_launch_entry(u64 requested, bool ram_ok, void (*read)(u8 *fd, u8 *fv, void *ctx),
                                            void *ctx, u64 fd_base, u64 fd_size, u64 fv_base, u64 fv_size,
                                            u64 *entry)
{
    u8 fd[UEFI_FD_HEADER_BYTES], fv[UEFI_FV_HEADER_BYTES];
    const char *why;

    if (requested) {
        *entry = requested;
        return NULL;
    }
    why = uefi_fd_window_check(fd_base, fd_size, fv_base, fv_size);
    if (why)
        return why;
    if (!ram_ok)
        return "the FD base is not in free RAM by the carveout map";
    read(fd, fv, ctx);
    return uefi_fd_check(fd, fv, fd_base, fd_size, fv_base, fv_size, entry);
}

/*
 * Whether [base, base+size) touches the memory UEFI is given, [win_base, win_base+win_size): NULL when it
 * does not, otherwise why the launch must be refused (a static string).
 */
static inline const char *uefi_window_overlap(u64 win_base, u64 win_size, u64 base, u64 size)
{
    if (!dbg_ranges_overlap(win_base, win_size, base, size))
        return NULL;
    return "lies in the UEFI window";
}

/* A DRAM range the SoC keeps for itself: one /chosen/carveout-memory-map region (observation). */
struct uefi_range {
    u64 base, size;
};

#define UEFI_WINDOW_ALIGN 0x200000ULL /* the window ends on a 2 MiB stage-2 block: the GOP buffer is cut from its top */

/*
 * The RAM UEFI can have from fd_base: up to the first carveout that starts above it, or ram_top, whichever comes
 * first, rounded down to 2 MiB. 0 when fd_base lies in a carveout, past ram_top, when nothing is left, or when the
 * map is malformed (a record wraps the address space): the caller decides what a 0 means, see uefi_window_policy.
 * The iBoot map has container regions that span others (the 47 GiB working pool, region-id-24, holds 46 of them,
 * and starts below every usable fd_base): a region that contains another is skipped in the "is fd_base inside it"
 * test only. Every region that starts above fd_base bounds the end, nested or not.
 */
static inline u64 uefi_window_size(u64 fd_base, const struct uefi_range *carve, u32 n, u64 ram_top)
{
    u64 end = ram_top & ~(UEFI_WINDOW_ALIGN - 1);

    for (u32 i = 0; i < n; i++) {
        u64 b = carve[i].base, e = b + carve[i].size;

        if (e < b)
            return 0;
        if (!carve[i].size)
            continue;
        if (b > fd_base) {
            if (b < end)
                end = b;
            continue;
        }
        if (fd_base < e) {
            bool container = false;

            for (u32 j = 0; j < n && !container; j++)
                container = j != i && carve[j].size && carve[j].base >= b && carve[j].base + carve[j].size >= carve[j].base &&
                            carve[j].base + carve[j].size <= e &&
                            (carve[j].base != b || carve[j].size != carve[i].size);
            if (!container)
                return 0;
        }
    }
    end &= ~(UEFI_WINDOW_ALIGN - 1);
    return fd_base < end ? end - fd_base : 0;
}

/*
 * The window a launch at fd_base gets, from uefi_window_size's answer (derived): 0 means the launch is refused.
 * Only the old base, which the hardware has run with a window the map does not cover, falls back to the 1 GiB;
 * at any other base a 0 (in a carveout, no map, malformed map) or a window under UEFI_WINDOW_MIN is a refusal.
 */
static inline u64 uefi_window_policy(u64 fd_base, u64 derived)
{
    if (!derived)
        return fd_base == UEFI_FD_BASE_LEGACY ? UEFI_WINDOW_SIZE : 0;
    return derived >= UEFI_WINDOW_MIN ? derived : 0;
}

#endif
