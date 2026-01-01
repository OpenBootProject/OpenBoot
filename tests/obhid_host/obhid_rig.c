// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "obhid_rig.h"

static uint32_t rig_rd32(void *ctx, unsigned win, uint32_t off)
{
    struct rig *r = ctx;

    if (win == OBHID_WIN_MBOX && off == OBHID_MB_I2A_CTRL)
        return r->in_head == r->in_tail ? 1u << 17 : 0;
    if (win == OBHID_WIN_DC && off == OBHID_DC_RX_COUNT)
        return r->dc_wr - r->dc_rd;
    if (win == OBHID_WIN_DC && off == OBHID_DC_RX_32) {
        uint32_t w = 0;
        if (r->dc_wr - r->dc_rd >= 4) {
            memcpy(&w, r->dc + r->dc_rd, 4);
            r->dc_rd += 4;
        }
        return w;
    }
    return 0;  /* A2I_CTRL: FULL is never set */
}

static void rig_wr32(void *ctx, unsigned win, uint32_t off, uint32_t v)
{
    struct rig *r = ctx;
    if (win == OBHID_WIN_DC)
        r->dc_tx_writes++;
}

static uint64_t rig_rd64(void *ctx, unsigned win, uint32_t off)
{
    struct rig *r = ctx;

    if (win != OBHID_WIN_MBOX || r->in_head == r->in_tail)
        return 0;
    struct rig_msg *m = &r->in[r->in_head % RIG_MB_MAX];
    if (off == OBHID_MB_I2A_RECV0)
        return m->msg;
    if (off == OBHID_MB_I2A_RECV1) {  /* the second word of a message completes the read */
        r->in_head++;
        return m->ep;
    }
    return 0;
}

static void rig_wr64(void *ctx, unsigned win, uint32_t off, uint64_t v)
{
    struct rig *r = ctx;

    if (win == OBHID_WIN_DC) {
        r->dc_tx_writes++;
    } else if (off == OBHID_MB_A2I_SEND0) {
        r->send0 = v;
    } else if (off == OBHID_MB_A2I_SEND1 && r->nsent < RIG_MB_MAX) {
        r->sent[r->nsent].msg = r->send0;
        r->sent[r->nsent++].ep = (uint32_t)v;
    }
}

void rig_io(struct rig *r, struct obhid_io *io)
{
    io->ctx = r;
    io->rd32 = rig_rd32;
    io->wr32 = rig_wr32;
    io->rd64 = rig_rd64;
    io->wr64 = rig_wr64;
}

void rig_mb_push(struct rig *r, uint32_t ep, uint64_t msg)
{
    r->in[r->in_tail++ % RIG_MB_MAX] = (struct rig_msg){ msg, ep };
}

void rig_dc_push_raw(struct rig *r, const uint8_t *p, uint32_t n)
{
    memcpy(r->dc + r->dc_wr, p, n);
    r->dc_wr += n;
}

/* header (8, 0x12, size, seq 0, iface), payload padded to 4, checksum */
void rig_dc_push_frame(struct rig *r, uint8_t iface, const uint8_t *payload, uint32_t n)
{
    uint8_t f[8 + OBHID_MAX_PAYLOAD + 4];
    uint32_t total = 8 + ((n + 3) & ~3u);

    memset(f, 0, sizeof f);
    f[0] = 8; f[1] = 0x12; f[2] = (uint8_t)n; f[3] = (uint8_t)(n >> 8); f[5] = iface;
    memcpy(f + 8, payload, n);
    uint32_t c = obhid_csum(f, total);
    memcpy(f + total, &c, 4);
    rig_dc_push_raw(r, f, total + 4);
}
