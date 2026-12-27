// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The real dcp_zc.c on the host, for its flip service: the session as the boot's swap leaves it, on rings in host memory (test_dcpflip_irq). */
#ifndef DCP_HOST_ZC_H
#define DCP_HOST_ZC_H
#include "types.h"

struct zc_ring {
    u8 hdr[0x180];
    u8 buf[0x1e80];
};
/* a new boot: the guest's PROBE has opened the service, slots 0..2 are mapped (w x h, 4 bytes a pixel) */
void zc_host_open(struct zc_ring *tx, struct zc_ring *rx, u8 *txb, u8 *rxb, u8 *bltx, u8 *blrx, u32 w, u32 h);
#endif
