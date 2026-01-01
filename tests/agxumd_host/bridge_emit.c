// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* bridge_emit.c - see bridge_emit.h */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bridge_emit.h"

static void w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void w64(uint8_t *p, uint64_t v) { w32(p, (uint32_t)v); w32(p + 4, (uint32_t)(v >> 32)); }

int bridge_emit(agx_kmt *k, const agx_gen_result *res, const uint8_t *user_block, const void *abi, size_t abi_len, uint8_t **out, size_t *out_len)
{
    const size_t hdr = 0x40, rec_off = hdr, seg_off = rec_off + AGX_USER_BLOCK_BYTES;
    const size_t rel_off = seg_off + (size_t)res->nseg * 32;
    size_t data = (rel_off + 15) & ~(size_t)15, total;
    uint32_t doff[AGX_GEN_MAX_SEGS], dlen[AGX_GEN_MAX_SEGS], dstart[AGX_GEN_MAX_SEGS];
    const uint8_t *mem[AGX_GEN_MAX_SEGS];
    uint8_t *b;

    if (!k || !res || !user_block || !abi || !out || !out_len || res->nseg == 0 || res->nseg > AGX_GEN_MAX_SEGS)
        return -1;
    for (uint32_t i = 0; i < res->nseg; i++) {
        agx_kmt_alloc a = res->seg[i].alloc;
        void *cpu = NULL;
        uint32_t first = 0, last = 0;
        const uint8_t *m;

        mem[i] = NULL;
        dlen[i] = dstart[i] = doff[i] = 0;
        if (!a.handle)
            continue;                                   /* the application's render target: a zero segment */
        if (agx_kmt_lock(k, &a, &cpu) != AGX_KMT_OK || !cpu)
            return -1;
        agx_kmt_unlock(k, &a);                          /* the fake keeps the memory; nothing else touches it meanwhile */
        m = (const uint8_t *)cpu;
        mem[i] = m;
        for (uint32_t j = 0; j < res->seg[i].size; j++)
            if (m[j]) {
                if (!last)
                    first = j;
                last = j + 1;
            }
        if (last) {                                     /* trim to the non-zero extent, 16-byte aligned ends */
            first &= ~15u;
            last = (last + 15) & ~15u;
            if (last > res->seg[i].size)
                last = res->seg[i].size;
            dstart[i] = first;
            dlen[i] = last - first;
            doff[i] = (uint32_t)data;
            data += dlen[i];
        }
    }
    data = (data + 7) & ~(size_t)7;
    total = data + abi_len;
    if (total > 0xffffffffu)
        return -1;
    b = (uint8_t *)calloc(1, total);
    if (!b)
        return -1;
    memcpy(b, "AGXRPL01", 8);
    w32(b + 8, 1);
    w32(b + 0x0c, BRIDGE_FLAG_SUBMISSION);
    w32(b + 0x10, res->nseg);
    w32(b + 0x14, 0);                                   /* nrel */
    w32(b + 0x18, (uint32_t)rec_off);
    w32(b + 0x1c, AGX_USER_BLOCK_BYTES);
    w32(b + 0x20, (uint32_t)seg_off);
    w32(b + 0x24, (uint32_t)rel_off);
    w32(b + 0x28, (uint32_t)total);
    w32(b + BRIDGE_ABI_OFF_WORD, (uint32_t)data);
    w32(b + BRIDGE_ABI_LEN_WORD, (uint32_t)abi_len);
    memcpy(b + rec_off, user_block, AGX_USER_BLOCK_BYTES);
    for (uint32_t i = 0; i < res->nseg; i++) {
        uint8_t *s = b + seg_off + 32 * (size_t)i;

        w64(s, res->seg[i].va);
        w32(s + 8, res->seg[i].size);
        w32(s + 12, doff[i]);
        w32(s + 16, dlen[i]);
        w32(s + 20, dstart[i]);
        w32(s + 24, res->seg[i].kind);
        w32(s + 28, 0);
        if (dlen[i])
            memcpy(b + doff[i], mem[i] + dstart[i], dlen[i]);
    }
    memcpy(b + data, abi, abi_len);
    *out = b;
    *out_len = total;
    return 0;
}

void bridge_crc_sidecar(const void *container, size_t len, char out[10])
{
    snprintf(out, 10, "%08x\n", agx_shc_crc32(container, len));
}
