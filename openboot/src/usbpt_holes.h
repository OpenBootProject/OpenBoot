/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The hole list of the identity DART table and the launch check over it. Pure: no MMIO, no globals, no print. The owned list is the one
 * el2_owned_ranges makes (everything EL2 runs from or keeps); the holes are that list clipped to the guest window, rounded outward to 16 KiB,
 * sorted and merged. */

#ifndef USBPT_HOLES_H
#define USBPT_HOLES_H

#include "usbpt_dart.h"

#define USBPT_HOLES_MAX 32u
/* -EL2_OVERLAP (uefi_launch.h); el2_usbpt.c asserts the two are the same number */
#define USBPT_HOLES_E_OVERLAP (-6)

/* Clips every owned range to [win_base, win_base + win_size), rounds it outward to USBPT_DART_PAGE, sorts and merges touching ranges. Returns the
 * count written to out, or -1 when more than max ranges remain (or the window is empty). A range fully outside the window is dropped. */
int usbpt_holes_build(const struct usbpt_range *owned, u32 n, u64 win_base, u64 win_size, struct usbpt_range *out, u32 max);

/* The launch check over the finished table at buf (buf_pa is its L0 page): no 16 KiB page of any owned range and none of any stage-2 hidden range may
 * be DART-mapped, and every hidden range inside the window must lie in the owned holes. 0 when clean; otherwise USBPT_HOLES_E_OVERLAP with *which
 * set to the index into owned (when below n_owned) or n_owned + the index into s2h. */
int usbpt_holes_check(const void *buf, u64 buf_size, u64 buf_pa, u64 win_base, u64 win_size, const struct usbpt_range *owned, u32 n_owned,
                      const struct usbpt_range *s2h, u32 n_s2h, u32 *which);

#endif
