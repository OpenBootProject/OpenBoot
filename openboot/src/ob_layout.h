/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The early fixed regions of this boot, derived from the ADT and the package header instead of M5 Pro literals (device-config phase 0).
 * One global, written once by ob_layout_resolve at the very start of _start_c (before the first console write) and read-only afterwards, on
 * its own cache line so the debug core and the secondary cores read it straight from memory. Host tests start with the M5 Pro values
 * (tests/dbg_host/j716s_layout.h, dbg_test_main.c). */
#ifndef OB_LAYOUT_H
#define OB_LAYOUT_H

#include "types.h"

#define OB_LAYOUT_PENDING 0 /* not resolved yet: console output is held in the early buffer */
#define OB_LAYOUT_READY   1
#define OB_LAYOUT_FAILED  2 /* nothing could be placed safely: ob_layout_enforce stops the boot with a message */

#define OB_FD_FROM_DEFAULT 0 /* the compile-time fallback (uefi_launch.h UEFI_FD_BASE_DEFAULT) */
#define OB_FD_FROM_HEADER  1 /* the FD package header at _payload_start (fdpkg.h) */

struct ob_layout {
    u32 state;
    u32 source;            /* DL_PLACE_ISLAND or DL_PLACE_DRAM_TOP (devlayout.h) */
    u64 lifeline_log_base; /* the persistent log ring; its bounce buffer is the 64 KiB below it */
    u64 dbg_base;          /* the debug region (derived from the same anchor) */
    u64 fd_base;           /* where the firmware FD of this image runs: the base its package header names */
    u32 fd_source;         /* OB_FD_FROM_HEADER, or OB_FD_FROM_DEFAULT when the image has no readable package header */
    u32 fd_rc;             /* the fdpkg_rc of the header read (0 = FDPKG_OK) */
    u64 dram_base, dram_end; /* the DRAM window of this boot: stage 2's identity map (el2_stage2.h) and the end of the heap hole (heap_holes.h) */
    u32 dram_source;       /* DL_DRAM_ADT or DL_DRAM_BOOT_ARGS (devlayout.h) */
    u64 anchor;            /* the end of the load island, or the top of DRAM: what the block was placed against */
    int fail_rc;           /* DL_E_* of the refusal */
    u32 fail_a, fail_b;    /* the two ranges that overlap, indices into devlayout.h dl_early_validate, or 0xffffffff */
    u32 fail_carveout;     /* the region-id of the carveout the fallback block lies in, or 0xffffffff */
    const char *fail_what; /* what was refused, one line */
    const char *fallback_why; /* non-NULL: the derivation failed on the maintainer's SoC (T6050/T6051) and the descriptor layout (devtable.h, devices/) is in use; why */
} __attribute__((aligned(64)));

extern struct ob_layout ob_layout;

/* The FD base of this image: the default placement of every launch (uefi_launch.h OB_FV_BASE adds the FV offset). Not a constant expression. */
#define OB_FD_BASE ((unsigned long long)ob_layout.fd_base)

/* Derive the layout from the ADT and boot_args (phys_base + mem_size is only the DRAM top of the fallback), place the early regions by rule A, run
 * the overlap guard (against the image at image_base, image_size 0 = not comparable), take the FD base from the package header at pkg (pkg_avail bytes
 * readable; NULL or an unreadable header = the compile-time fallback), then flush what the console wrote before it. Pure inputs, no heap, no printf: callable as the first thing _start_c does. */
void ob_layout_resolve(const void *adt, u64 phys_base, u64 mem_size, u64 image_base, u64 image_size, const void *pkg, u64 pkg_avail);
/* After the UARTs are up: print what was decided (the source of each value), and on a refusal print why and stop. Never returns on a refusal. */
void ob_layout_enforce(void);
/* The console's copy of every write while the layout is not resolved: held (bounded) while PENDING, dropped when FAILED. */
void ob_layout_early_write(const void *buf, size_t len);

#endif
