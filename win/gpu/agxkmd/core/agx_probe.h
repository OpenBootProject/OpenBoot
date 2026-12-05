// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Step 1 of the bring-up ladder (design 6.1, 3): a fixed, read-only probe of the GPU window and the CHIP_INFO_0 decode. Nothing here
 * writes a register. Entry 0 is the GFX PMGR PS word; every other read is done only when its bits 7:4 are 0xf (the domain is on), so a
 * powered-off GFX domain costs exactly one read. The probe never reads the ASC mailbox data words (a read pops the FIFO), any AIC
 * register, 0xd14000 (Q-A2, OpenBoot monitor only) or the FTAB fabric registers 0x2883740xx (A2, outside the window). */
#ifndef AGX_PROBE_H
#define AGX_PROBE_H

#include "agx.h"
#include "agx_probe_table.h"
#include "agx_fwinit.h" /* AGX_FW_CHIP_*, AGX_FW_SUB_* */

struct agx_probe_result {
    uint64_t value[AGX_PROBE_NREADS];
    uint32_t skipped; /* bit i set: read i was not done (its value is 0) */
    _Bool gfx_on;     /* PS word bits 7:4 == 0xf */
};

/* Reads only. AGX_EINVAL on NULL. Needs dev->os and dev->gfx_base. */
agx_status agx_probe_run(agx_dev *dev, struct agx_probe_result *r);

/* The step-1 pass line: "agx: probe done armed=0 ps=0x<w> chip=0x<w> uat=0x<w>/0x<w> asc=0x<w>/0x<w> rvbar=0x<q>". When the GFX domain is
 * off the line says "gfx off" instead of the skipped values. */
void agx_probe_log(agx_dev *dev, const struct agx_probe_result *r);

/* AGXAccelerator::readChipInfo: chip id = CHIP_INFO_0 bits 23:16 when bits 31:24 == 0x0b; sub-variant from bits 15:12 and 11:8.
 * [PROVEN]. AGX_EIO (outputs untouched) for a
 * non-G17X family, an unknown variant byte or unknown revision nibbles; AGX_EINVAL on a NULL output. Pure: no log, no register access. */
agx_status agx_chip_decode(uint32_t chip_info_0, uint32_t *chip_id, uint32_t *subvariant);

#endif
