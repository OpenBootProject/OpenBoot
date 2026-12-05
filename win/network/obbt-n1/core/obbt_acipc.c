/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt core: ACIPC 0x300 encoders and decoders, the ring map and the common buffer's layout (design 5.3-5.5, 7). */
#include "obbt_core.h"

/* id, elements, footer, rx (t2026-CentauriBeta.plist; the research notes 33, 45; the sco ids are SCO-SPEC.md 1). Order = open order:
 * receive rings, then transmit. */
const struct obbt_ring_def obbt_rings[OBBT_NRINGS] = {
    {7, 17, 260, 1},  /* hci-rx: events */
    {8, 9, 2592, 1},  /* acl-rx */
    {10, 17, 256, 1}, /* le-rx */
    {9, 9, 724, 1},   /* sco-rx */
    {1, 5, 260, 0},   /* hci-tx: commands */
    {2, 9, 2592, 0},  /* acl-tx */
    {4, 17, 256, 0},  /* le-tx */
    {3, 9, 724, 0},   /* sco-tx */
};

static void put16(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void put32(u8 *p, u32 v)
{
    put16(p, (u16)v);
    put16(p + 2, (u16)(v >> 16));
}

static void put64(u8 *p, u64 v)
{
    put32(p, (u32)v);
    put32(p + 4, (u32)(v >> 32));
}

static u16 get16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }

u32 obbt_layout(u32 off[OBBT_NRINGS])
{
    u32 a = OBBT_RING0_OFF, i;

    for (i = 0; i < OBBT_NRINGS; i++) {
        off[i] = a;
        a += (obbt_rings[i].n * obbt_esz(&obbt_rings[i]) + 0xfffu) & ~0xfffu;
    }
    return a;
}

int obbt_index_ok(u16 mod, u16 tail, u16 head, u16 n)
{
    if (mod >= n || tail >= n || head >= n)
        return 0;
    return obbt_used(mod, tail, n) <= obbt_used(head, tail, n);
}

u32 obbt_keep_check(const struct obbt_keep *k, const u8 *buf, u32 size)
{
    u32 i;

    if (k->magic != OBBT_KEEP_MAGIC || k->ver != OBBT_KEEP_VER || k->size != size)
        return 1;
    if (k->state != OBBT_KEEP_PARKED)
        return 2;
    if (k->mtrHead >= OBBT_MSG_N || k->mcrTail >= OBBT_MSG_N || get16(buf + OBBT_IDX_TR_HEAD) != k->mtrHead || get16(buf + OBBT_IDX_CR_TAIL) != k->mcrTail ||
        get16(buf + OBBT_IDX_TR_TAIL) >= OBBT_MSG_N || get16(buf + OBBT_IDX_CR_HEAD) >= OBBT_MSG_N)
        return 3;
    for (i = 0; i < OBBT_NRINGS; i++) {
        const struct obbt_ring_def *r = &obbt_rings[i];

        if (get16(buf + OBBT_IDX_TR_HEAD + 2u * r->id) != k->head[i] || !obbt_index_ok(get16(buf + OBBT_IDX_TR_TAIL + 2u * r->id), k->tail[i], k->head[i], r->n))
            return 4;
    }
    return 0;
}

void obbt_ctx_build(u8 *c, u64 dev)
{
    memset(c, 0, 0x100);
    put16(c + 0x00, 0x300);
    put16(c + 0x02, OBBT_CTX_SIZE);
    put64(c + 0x08, dev + OBBT_PERIPH_OFF);
    put64(c + 0x10, dev + OBBT_IDX_CR_HEAD);
    put64(c + 0x18, dev + OBBT_IDX_TR_TAIL);
    put64(c + 0x20, dev + OBBT_IDX_CR_TAIL);
    put64(c + 0x28, dev + OBBT_IDX_TR_HEAD);
    put16(c + 0x30, OBBT_NCR);
    put16(c + 0x32, OBBT_NTR);
    put64(c + 0x34, dev + OBBT_MCR_OFF);
    put64(c + 0x3c, dev + OBBT_MTR_OFF);
    put16(c + 0x44, OBBT_MSG_N);
    put16(c + 0x46, OBBT_MSG_N);
    put16(c + 0x48, 0);      /* message transfer ring doorbell selector */
    put16(c + 0x4a, 0xffff); /* message completion ring: none */
    put16(c + 0x4c, 0);      /* MSI vectors */
    put16(c + 0x4e, 0);
    c[0x53] = 4;             /* MCR footer 16 bytes; never scaled */
}

void obbt_size_field(u32 bytes, u8 *value, u8 *shift)
{
    u32 v = bytes / 4, sh = 0;

    while (sh < 4 && v && !(v & 1)) {
        v >>= 1;
        sh++;
    }
    *value = (u8)v;
    *shift = (u8)sh;
}

void obbt_open_msg(u8 m[OBBT_OPEN_LEN], const struct obbt_ring_def *r, u64 ring_dev)
{
    u8 v, sh;

    obbt_size_field(r->footer, &v, &sh);
    memset(m, 0, OBBT_OPEN_LEN);
    m[0] = 1;              /* transfer ring open */
    m[1] = 0;              /* header size */
    m[2] = v;              /* footer size */
    m[3] = (u8)(sh << 4);  /* header shift | footer shift << 4 */
    put16(m + 0x04, r->id);
    put16(m + 0x06, r->id); /* index slot */
    put64(m + 0x08, ring_dev);
    put64(m + 0x10, OBBT_NO_ADDR);
    put16(m + 0x18, r->n);
    put16(m + 0x1a, 0xffff); /* in-place: no completion ring */
    put16(m + 0x1c, r->id);  /* doorbell selector */
    put16(m + 0x1e, 0x0040); /* in_place */
    /* 0x20 priority 0, 0x24 MSI vector 0, 0x26.. moderation 0 */
}

void obbt_td(u8 *e, u8 flags, u32 len, u64 addr, u16 tag)
{
    put32(e, (u32)flags | (len & 0xffffffu) << 8);
    put64(e + 4, addr);
    put32(e + 12, tag);
}

void obbt_cd_decode(const u8 *cd, struct obbt_cd *d)
{
    d->flags = cd[0];
    d->status = cd[1];
    d->ring = get16(cd + 2);
    d->tag = get16(cd + 4);
    d->len = (u32)cd[6] | (u32)cd[7] << 8 | (u32)cd[8] << 16;
    d->count = get16(cd + 9);
}

int obbt_elem_payload(const u8 *e, u32 footer, const u8 **data, u32 *len, u8 *st)
{
    u32 l = (u32)e[1] | (u32)e[2] << 8 | (u32)e[3] << 16;

    *st = e[15];
    if (l > footer || !obbt_status_ok(e[15]))
        return -1;
    *data = e + 16;
    *len = l;
    return 0;
}
