/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef EL2_OBMEDIA_H
#define EL2_OBMEDIA_H

#include "types.h"

/* OBMEDIA=1: the RAM media loader. Called from uefi_prepare with the UEFI window [win_base, win_base + *win_size): when the boot stick
 * has \OBMEDIA\, copies its chunk files and DRIVER.IMG into a 2 MiB aligned reservation at the top of the window (once per boot; a second
 * prepare reuses it) and shrinks *win_size to end below it. 0 with *win_size unchanged when there is no \OBMEDIA\ (nothing reserved);
 * a negative value when the plan or a read was refused (`vmsc: media refused <reason>`), and then nothing is reserved. */
int el2_obmedia_reserve(u64 win_base, u64 *win_size);

/* The reservation that is held: true and base/size, or false when none. It is outside the guest map (stage 2 unmaps it at launch) and
 * belongs on the mediator's resv list. */
bool el2_obmedia_range(u64 *base, u64 *size);

/* The two LUN images the loader put in RAM: LUN 0 (the media) at *base, LUN 1 (the driver disk) right behind it at *base + *lun0_bytes.
 * True when media are held. The memory is EL2's and outside the guest map: vMSC serves it read-only. */
bool el2_obmedia_luns(u64 *base, u64 *lun0_bytes, u64 *lun1_bytes);

#endif
