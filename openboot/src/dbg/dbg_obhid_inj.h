/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* openboot/src/dbg/dbg_obhid_inj.h: the EL2 debug core's pure side of keyboard and touch injection into the obhid page
 * (docs/obhid-debug.md section 3 and 5, design D§6.6). No MMIO, no print, no allocation, no global state: the caller passes memory
 * accessors (P:T16 passes dbg_mem_read/dbg_mem_write/dbg_dmb wrappers into cmd_inject; host tests pass a fake page).
 * Debug builds only: nothing in here is linked into a release image (the caller, cmd_inject, is debug-only). */
#ifndef DBG_OBHID_INJ_H
#define DBG_OBHID_INJ_H

#include "types.h"
#include "../../../win/input/obhid/core/obhid_dbg_page.h"   /* the one page definition (docs/obhid-debug.md section 3) */

struct obhid_inj_mem {
    void *ctx;
    int (*rd)(void *ctx, u64 addr, void *dst, u32 len);        /* 0 = ok */
    int (*wr)(void *ctx, u64 addr, const void *src, u32 len);  /* 0 = ok */
    void (*dmb)(void *ctx);
};

/* The page's rec_flags is the passthrough record's Flags (docs/obhid-debug.md section 3); bit1 is TP_LOADED, PROVEN equal to
 * OPENBOOT_USBPT_MTP_TP_LOADED (OpenBootHandoff.h, BIT1) by tests/dbg_host/test_obhid_debug.c. The `obhid` read prints it as tp_loaded. */
#define OBHID_INJ_REC_TP_LOADED 0x2u

enum { OBHID_INJ_SINK_NONE, OBHID_INJ_SINK_OBHID, OBHID_INJ_SINK_VINPUT };

/* Where an injected event goes. keys: OBHID if obhid_test != 0 and host_attached != 0; else VINPUT if vinput != 0; else NONE.
 * touch: OBHID under the same condition, else NONE (vinput has no touch). The caller still checks the page magic and version
 * through the put functions below. */
int obhid_inj_sink(u64 obhid_test, u32 host_attached, u64 vinput, bool touch);

enum {
    OBHID_INJ_OK = 0,
    OBHID_INJ_FAULT = -1,        /* a read or write failed, or a bad argument; head unchanged */
    OBHID_INJ_BAD_MAGIC = -2,    /* page magic is not OBHID_DBG_MAGIC */
    OBHID_INJ_BAD_VERSION = -3,  /* page version is not OBHID_DBG_VERSION */
    OBHID_INJ_FULL = -4          /* n > room; nothing written */
};

/* What the result line needs. head/tail/magic/version are the values read from the page (a failed read leaves the field at 0);
 * on OBHID_INJ_OK head is the head AFTER the write and room is the room left after it ("queued (head H)"); on every other result
 * room is the room that was found (0 if head - tail is larger than the ring), so FULL prints "room R (head H tail T)". */
struct obhid_inj_res { u64 head, tail, magic; u32 room, version; };

/* All or nothing. Reads magic (+0x000), version (+0x008), head, tail; checks magic, then version == OBHID_DBG_VERSION, then
 * room = size - (head - tail) (0 if head - tail > size); n > room is FULL. Then writes every slot (slot = index mod size, the
 * unused `zero` fields written as 0), one dmb, then head + n with one 8-byte write. A fault anywhere leaves head unchanged, so
 * the driver never sees a partly written batch. n == 0 writes nothing and returns OK with the room. */
int obhid_inj_put_keys(const struct obhid_inj_mem *m, u64 page, const struct obhid_dbg_ev *ev, u32 n, struct obhid_inj_res *r);
int obhid_inj_put_touch(const struct obhid_inj_mem *m, u64 page, const struct obhid_dbg_tev *op, u32 n, struct obhid_inj_res *r);

#define OBHID_INJ_STEPS_DEFAULT 8
#define OBHID_INJ_STEPS_MAX     32
#define OBHID_INJ_SCROLL_HALF   300   /* the two scroll contacts sit at X - 300 and X + 300 (design D§6.6) */

/* Touch grammar. argv[0] = tap | click | move | scroll, then decimal numbers (at most 9 digits; only dY of scroll may carry a
 * leading '-'):
 *   tap X Y                      MOVE 0, FRAME, UP 0, FRAME                                      (4 ops)
 *   click X Y                    MOVE 0, FRAME, BUTTON 1, FRAME, BUTTON 0, FRAME, UP 0, FRAME    (8 ops)
 *   move X0 Y0 X1 Y1 [steps]     MOVE 0 start, FRAME, steps x (MOVE 0 interpolated, FRAME), UP 0, FRAME   (2 * steps + 4)
 *   scroll X Y dY [steps]        MOVE 0 (X-300,Y), MOVE 1 (X+300,Y), FRAME, steps x (both slots to Y + dY*k/steps, FRAME),
 *                                UP 0, UP 1, FRAME                                               (3 * steps + 6, 102 at 32)
 * Interpolation is C integer division of a signed 64-bit product, truncating toward zero. steps 1..32, default 8. Every point
 * must lie in x 0..15380, y 0..9426 (the driver's own limits, docs/obhid-debug.md section 3). Unused fields are zero. Returns the
 * number of ops written, or -1 for any bad argument or when the ops do not fit in `cap` (the array is then unspecified). */
int obhid_inj_touch_ops(int argc, char *const *argv, struct obhid_dbg_tev *ops, u32 cap);

#endif
