/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "sideload_rec.h"

static const u8 magic[8] = {'O', 'B', 'H', 'A', 'N', 'D', 'O', 'V'};

static void put32(u8 *p, u32 v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static u32 get32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* zlib CRC-32, bitwise: 40 bytes once per boot */
static u32 crc(const u8 *p, u32 n)
{
    u32 c = 0xffffffffu;

    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++)
            c = c >> 1 ^ (c & 1 ? 0xedb88320u : 0);
    }
    return ~c;
}

void sl_rec_encode(u8 *p, const struct sl_rec *r)
{
    for (u32 i = 0; i < 8; i++)
        p[i] = magic[i];
    put32(p + 8, SL_REC_VERSION);
    put32(p + 12, r->mtp);
    put32(p + 16, r->dbg);
    put32(p + 20, r->xhci);
    put32(p + 24, r->dbg_ms);
    put32(p + 28, r->park_cpu);
    put32(p + 32, r->park_abi);
    put32(p + 36, r->pool_off);
    put32(p + 40, r->pool_size);
    put32(p + 44, r->mtp_st_off);
    put32(p + 48, r->mtp_st_size);
    put32(p + 52, r->mtp_abi);
    put32(p + 56, r->native);
    put32(p + 60, crc(p, 60)); /* over the 60 bytes before it */
}

bool sl_rec_decode(const u8 *p, struct sl_rec *r)
{
    u32 ver, len, native;

    for (u32 i = 0; i < 8; i++)
        if (p[i] != magic[i])
            return false;
    ver = get32(p + 8);
    if (ver == SL_REC_VERSION_V1) {
        u32 dbg = get32(p + 16);

        if (get32(p + 28) != crc(p, 28))
            return false;
        /* its debug core was stopped (powered down or not, the status low byte read 0 either way) and does not start again */
        *r = (struct sl_rec){.mtp = get32(p + 12), .dbg = dbg == SL_DBG_NONE ? SL_DBG_NONE : SL_DBG_STOPPED, .xhci = get32(p + 20), .dbg_ms = get32(p + 24)};
        return true;
    }
    if (ver == SL_REC_VERSION_V2) {
        u32 dbg = get32(p + 16);

        if (get32(p + 32) != crc(p, 32))
            return false;
        /* parked, or told to, by a routine without a go word; the burned-core mask at +28 is not used any more */
        *r = (struct sl_rec){.mtp = get32(p + 12), .dbg = dbg == SL_DBG_NONE ? SL_DBG_NONE : dbg == SL_DBG_PARKED ? SL_DBG_PARKED_FOREVER : SL_DBG_UNCONFIRMED,
                             .xhci = get32(p + 20), .dbg_ms = get32(p + 24)};
        return true;
    }
    if (ver == SL_REC_VERSION_V3) {
        if (get32(p + 36) != crc(p, 36))
            return false;
        *r = (struct sl_rec){.mtp = get32(p + 12), .dbg = get32(p + 16), .xhci = get32(p + 20), .dbg_ms = get32(p + 24), .park_cpu = get32(p + 28), .park_abi = get32(p + 32)};
        return true; /* its pool was in .bss: nothing to keep */
    }
    if (ver == SL_REC_VERSION_V4) {
        if (get32(p + 44) != crc(p, 44))
            return false;
        *r = (struct sl_rec){.mtp = get32(p + 12), .dbg = get32(p + 16), .xhci = get32(p + 20), .dbg_ms = get32(p + 24), .park_cpu = get32(p + 28), .park_abi = get32(p + 32),
                             .pool_off = get32(p + 36), .pool_size = get32(p + 40)};
        return true; /* the session was quiesced: nothing to adopt */
    }
    if (ver != SL_REC_VERSION && ver != SL_REC_VERSION_V5)
        return false;
    len = ver == SL_REC_VERSION ? SL_REC_SIZE : SL_REC_SIZE_V5;
    if (get32(p + len - 4) != crc(p, len - 4))
        return false;
    native = ver == SL_REC_VERSION ? get32(p + 56) : 0;
    if (native > 1)
        return false;
    *r = (struct sl_rec){.mtp = get32(p + 12), .dbg = get32(p + 16), .xhci = get32(p + 20), .dbg_ms = get32(p + 24), .park_cpu = get32(p + 28), .park_abi = get32(p + 32),
                         .pool_off = get32(p + 36), .pool_size = get32(p + 40), .mtp_st_off = get32(p + 44), .mtp_st_size = get32(p + 48), .mtp_abi = get32(p + 52), .native = native};
    return true;
}
