/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "string.h"
#include "obslot.h"
#include "sha256.h"

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static u64 rd64(const u8 *p)
{
    return (u64)rd32(p) | (u64)rd32(p + 4) << 32;
}

static bool all_zero(const u8 *p, u64 n)
{
    for (u64 i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

const char *obslot_rc_name(enum obslot_rc rc)
{
    switch (rc) {
        case OBSLOT_EMPTY: return "slot-empty";
        case OBSLOT_OK: return "slot-ok";
        case OBSLOT_BAD_MAGIC: return "slot-magic";
        case OBSLOT_BAD_VERSION: return "slot-version";
        case OBSLOT_BAD_SIZE: return "slot-size";
        case OBSLOT_BAD_HASH: return "slot-hash";
        case OBSLOT_BAD_FIELD: return "slot-field";
    }
    return "slot-?";
}

/* the field rules: false = BAD_FIELD. Fills v from the buffer on the way. */
static bool fields(const u8 *p, u32 size, struct obslot_view *v)
{
    u32 n;
    u8 sha[SHA256_LEN];
    u32 rsv;

    if (v->flags != 0)
        return false;
    rsv = v->version >= 2 ? OBSLOT_OFF_RSV3 : OBSLOT_OFF_RSV2;

    if (rd32(p + OBSLOT_OFF_RSV0) || rd32(p + OBSLOT_OFF_RSV1) || !all_zero(p + rsv, OBSLOT_FIXED_SIZE - rsv))
        return false;
    if (!all_zero(p + size, OBSLOT_REGION_SIZE - size))
        return false;
    memcpy(v->install_id, p + OBSLOT_OFF_INSTALL, 16);
    memcpy(v->vgid, p + OBSLOT_OFF_VGID, 16);
    memcpy(v->disk_guid, p + OBSLOT_OFF_DISK, 16);
    memcpy(v->nguid, p + OBSLOT_OFF_NGUID, 16);
    memcpy(v->eui64, p + OBSLOT_OFF_EUI64, 8);
    v->nsze = rd64(p + OBSLOT_OFF_NSZE);
    v->lba_bytes = rd32(p + OBSLOT_OFF_LBA);
    v->mode = rd32(p + OBSLOT_OFF_MODE);
    v->area_first = rd64(p + OBSLOT_OFF_AFIRST);
    v->area_last = rd64(p + OBSLOT_OFF_ALAST);
    v->apple_count = rd32(p + OBSLOT_OFF_ACOUNT);
    if (v->lba_bytes != 4096 || v->mode > OBSLOT_MODE_LOG || v->area_first > v->area_last)
        return false;
    if (v->mode != OBSLOT_MODE_READONLY && !v->nsze)
        return false;
    /* a window slot is bound to one volume group and one disk: an all-zero binding would match a zeroed live value */
    if (v->mode != OBSLOT_MODE_READONLY && (all_zero(v->vgid, 16) || all_zero(v->disk_guid, 16)))
        return false;
    if (v->apple_count > OBSLOT_MAX_APPLE)
        return false;
    n = v->apple_count;
    memcpy(v->apple_entries, p + OBSLOT_OFF_ENTRIES, sizeof v->apple_entries);
    if (!all_zero(&v->apple_entries[0][0] + (u64)n * OBSLOT_ENTRY_SIZE, (OBSLOT_MAX_APPLE - n) * OBSLOT_ENTRY_SIZE))
        return false;
    memcpy(v->apple_sha256, p + OBSLOT_OFF_ASHA, 32);
    sha256(p + OBSLOT_OFF_ENTRIES, (u64)n * OBSLOT_ENTRY_SIZE, sha);
    if (memcmp(sha, v->apple_sha256, 32))
        return false;
    memcpy(v->log_guid, p + OBSLOT_OFF_LOGGUID, 16);
    v->log_first = rd64(p + OBSLOT_OFF_LOGFIRST);
    v->log_last = rd64(p + OBSLOT_OFF_LOGLAST);
    if (v->mode == OBSLOT_MODE_LOG) {
        if (all_zero(v->log_guid, 16) || v->log_first > v->log_last)
            return false;
    } else if (!all_zero(v->log_guid, 16) || v->log_first || v->log_last) {
        return false;
    }
    v->tp_off = rd32(p + OBSLOT_OFF_TPOFF);
    v->tp_size = rd32(p + OBSLOT_OFF_TPSIZE);
    memcpy(v->tp_sha256, p + OBSLOT_OFF_TPSHA, 32);
    v->tp = NULL;
    if (v->tp_size == 0) {
        if (v->tp_off || !all_zero(v->tp_sha256, 32))
            return false;
    } else {
        if (v->tp_size > OBSLOT_TP_MAX || v->tp_off < OBSLOT_FIXED_SIZE || (u64)v->tp_off + v->tp_size > (u64)size - SHA256_LEN)
            return false;
        sha256(p + v->tp_off, v->tp_size, sha);
        if (memcmp(sha, v->tp_sha256, 32))
            return false;
        v->tp = p + v->tp_off;
    }
    v->n1_size = 0;
    memset(v->n1_sha256, 0, 32);
    memset(v->esp_guid, 0, 16);
    if (v->version >= 2) {
        v->n1_size = rd32(p + OBSLOT_OFF_N1SIZE);
        memcpy(v->n1_sha256, p + OBSLOT_OFF_N1SHA, 32);
        memcpy(v->esp_guid, p + OBSLOT_OFF_ESPGUID, 16);
        if (v->n1_size) {
            if (all_zero(v->n1_sha256, 32) || all_zero(v->esp_guid, 16))
                return false;
        } else if (!all_zero(v->n1_sha256, 32) || !all_zero(v->esp_guid, 16)) {
            return false;
        }
    }
    memcpy(v->sealed_by, p + OBSLOT_OFF_SEALED, 32);
    if (v->sealed_by[31] != 0)
        return false;
    return true;
}

enum obslot_rc obslot_parse(const u8 *p, u64 avail, struct obslot_view *out)
{
    struct obslot_view v;
    u8 sha[SHA256_LEN];
    u32 size;

    if (!p || !avail)
        return OBSLOT_BAD_SIZE;
    if (all_zero(p, avail < OBSLOT_REGION_SIZE ? avail : OBSLOT_REGION_SIZE))
        return OBSLOT_EMPTY;
    if (avail < OBSLOT_OFF_INSTALL)
        return OBSLOT_BAD_SIZE;
    if (memcmp(p, OBSLOT_MAGIC, 8))
        return OBSLOT_BAD_MAGIC;
    v.version = rd32(p + OBSLOT_OFF_VERSION);
    if (v.version != OBSLOT_VERSION && v.version != OBSLOT_VERSION_V1)
        return OBSLOT_BAD_VERSION;
    size = rd32(p + OBSLOT_OFF_SIZE);
    if (size < OBSLOT_FIXED_SIZE + SHA256_LEN || size > OBSLOT_REGION_SIZE || size > avail)
        return OBSLOT_BAD_SIZE;
    sha256(p, size - SHA256_LEN, sha);
    if (memcmp(sha, p + size - SHA256_LEN, SHA256_LEN))
        return OBSLOT_BAD_HASH;
    if (avail < OBSLOT_REGION_SIZE)
        return OBSLOT_BAD_SIZE; /* the zero tail behind `size` is part of the region */
    memset(&v, 0, sizeof v);
    v.version = rd32(p + OBSLOT_OFF_VERSION);
    v.size = size;
    v.flags = rd32(p + OBSLOT_OFF_FLAGS);
    if (!fields(p, size, &v))
        return OBSLOT_BAD_FIELD;
    memcpy(v.sha256, p + size - SHA256_LEN, SHA256_LEN);
    *out = v;
    return OBSLOT_OK;
}
