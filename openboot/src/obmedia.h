/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef OBMEDIA_H
#define OBMEDIA_H

#include "types.h"

/* The RAM media loader (OBMEDIA=1): EL2 copies \OBMEDIA\MEDIA.000 .. MEDIA.nnn (LUN 0, in order) and \OBMEDIA\DRIVER.IMG (LUN 1) from the
 * boot stick into one reservation at the top of the UEFI window. This unit is the plan only: pure, no I/O. */
#define OBM_LUN0_CAP   (8ull << 30)
#define OBM_LUN1_CAP   (64ull << 20)
#define OBM_MAX_CHUNKS 64
#define OBM_BLOCK      512ull          /* both LUNs have 512-byte blocks: every chunk and the driver image are whole blocks */
#define OBM_ALIGN      (2ull << 20)    /* the stage 2 block the reservation is unmapped in */
#define OBM_GUEST_MIN  (4ull << 30)    /* the window the guest keeps */

struct obm_chunk {
    u64 bytes; /* MEDIA.000 .. MEDIA.nnn in order */
};

struct obm_plan {
    u32 n_chunks;
    u64 lun0_bytes, lun1_bytes;
    u64 base, size; /* base 2 MiB aligned, at the top of the UEFI window; LUN 0 first, LUN 1 right behind it; size a whole number of 2 MiB */
};

enum { OBM_E_CHUNK_SIZE = -1, OBM_E_LUN0_CAP = -2, OBM_E_LUN1_CAP = -3, OBM_E_NO_DRIVER = -4, OBM_E_NO_ROOM = -5, OBM_E_TOO_MANY = -6 };

/* The console reason of a refusal: "vmsc: media refused <reason>". */
const char *obm_reason(int rc);

#define OBM_NONE_LINE "vmsc: none\n"
#define OBM_REFUSED_FMT "vmsc: media refused %s\n"
#define OBM_PROGRESS_FMT "vmsc: loading %llu/%llu MiB %llu MiB/s\n"
#define OBM_LUN0_FMT "vmsc: lun0 %lluMiB %llu.%02llus crc=0x%x\n"
#define OBM_LUN1_FMT "vmsc: lun1 %lluKiB %llu.%02llus crc=0x%x\n"
#define OBM_LOAD_FMT "vmsc: load %lluMiB %llu.%02llus %u commands, crc %llu.%02llus\n"
#define OBM_RESERVED_FMT "vmsc: reserved 0x%llx size 0x%llx\n"

/* exists(i) tells whether MEDIA.<i> (3 decimal digits) exists and its size; the list stops at the first gap. driver_bytes is the size of
 * DRIVER.IMG, 0 when there is none. Returns 0 or an OBM_E_*; *p is written only on 0. The window [win_base, win_base + win_size) minus
 * the plan must leave the guest OBM_GUEST_MIN. */
int obm_plan_make(bool (*exists)(void *, u32 i, u64 *bytes), void *ctx, u64 driver_bytes, u64 win_base, u64 win_size, struct obm_plan *p);

#endif
