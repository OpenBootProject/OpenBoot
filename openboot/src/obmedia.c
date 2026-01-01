/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "obmedia.h"

const char *obm_reason(int rc)
{
    switch (rc) {
    case OBM_E_CHUNK_SIZE:
        return "chunk-size";
    case OBM_E_LUN0_CAP:
        return "lun0-cap";
    case OBM_E_LUN1_CAP:
        return "lun1-cap";
    case OBM_E_NO_DRIVER:
        return "no-driver";
    case OBM_E_NO_ROOM:
        return "no-room";
    case OBM_E_TOO_MANY:
        return "too-many";
    }
    return "unknown";
}

int obm_plan_make(bool (*exists)(void *, u32 i, u64 *bytes), void *ctx, u64 driver_bytes, u64 win_base, u64 win_size, struct obm_plan *p)
{
    u64 lun0 = 0, bytes = 0, size, top;
    u32 n = 0;

    while (exists(ctx, n, &bytes)) {
        if (n == OBM_MAX_CHUNKS)
            return OBM_E_TOO_MANY;
        if (!bytes || bytes % OBM_BLOCK || bytes >= (4ull << 30))
            return OBM_E_CHUNK_SIZE;
        lun0 += bytes;
        n++;
    }
    if (lun0 > OBM_LUN0_CAP)
        return OBM_E_LUN0_CAP;
    if (!driver_bytes)
        return OBM_E_NO_DRIVER;
    if (driver_bytes % OBM_BLOCK)
        return OBM_E_CHUNK_SIZE;
    if (driver_bytes > OBM_LUN1_CAP)
        return OBM_E_LUN1_CAP;
    size = (lun0 + driver_bytes + OBM_ALIGN - 1) & ~(OBM_ALIGN - 1);
    top = (win_base + win_size) & ~(OBM_ALIGN - 1);
    if (win_size < size || top < win_base + size || top - size - win_base < OBM_GUEST_MIN)
        return OBM_E_NO_ROOM;
    p->n_chunks = n;
    p->lun0_bytes = lun0;
    p->lun1_bytes = driver_bytes;
    p->size = size;
    p->base = top - size;
    return 0;
}
