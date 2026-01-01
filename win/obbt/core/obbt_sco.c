/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt core, v1.1.0: the SCO half of the HFP data path (SCO-SPEC.md, DESIGN.md of 2026-11-17-bt-mic). Pure:
 * HCI SCO packet framing (one packet per ACIPC element, 3-byte header + payload, never trusting a length field),
 * the passive tracker that learns the sync handle and the negotiated parameters from events 0x2C/0x2D and a
 * Disconnection_Comlete while every event still goes up to bthport, the CPU-only eight-entry software FIFOs and
 * the rules of the private direct-interface query. No globals, no MMIO. */
#include "obbt_core.h"

int obbt_sco_ok(const u8 *pkt, u32 len, u32 max)
{
    return pkt && len >= 3 && len == 3u + pkt[2] && len <= max;
}

u32 obbt_sco_build(u8 *pkt, u32 max, u16 handle, u8 flags, const u8 *payload, u8 plen)
{
    if (!pkt || 3u + plen > max)
        return 0;
    pkt[0] = (u8)handle;
    pkt[1] = (u8)(handle >> 8 | (flags & 3u) << 4);
    pkt[2] = plen;
    if (plen)
        memcpy(pkt + 3, payload, plen);
    return 3u + plen;
}

int obbt_sco_conn_evt(const u8 *evt, u32 len, struct obbt_sco_conn *c)
{
    if (!obbt_evt_ok(evt, len) || (evt[0] != 0x2c && evt[0] != 0x2d) || !c)
        return 0;
    if (evt[0] == 0x2c) {
        if (evt[1] != 17)
            return 0;
        c->linkType = evt[11];
        c->rxLen = (u16)(evt[14] | evt[15] << 8);
        c->txLen = (u16)(evt[16] | evt[17] << 8);
        c->airMode = evt[18];
    } else {
        if (evt[1] != 9) /* plen 9: status, handle, tx interval, retrans window, rx/tx length; NO Air_Mode
                          * (include/net/bluetooth/hci.h, evt_sync_conn_changed): never read evt[11] */
            return 0;
        c->linkType = 0;           /* the changed event carries no link type either */
        c->rxLen = (u16)(evt[7] | evt[8] << 8);
        c->txLen = (u16)(evt[9] | evt[10] << 8);
        c->airMode = OBBT_SCO_AIR_NONE;
    }
    c->code = evt[0];
    c->status = evt[2];
    c->handle = (u16)(evt[3] | evt[4] << 8);
    return 1;
}

void obbt_sco_reset(struct obbt_sco_state *s)
{
    memset(s, 0, sizeof *s);
}

int obbt_sco_track(struct obbt_sco_state *s, const u8 *evt, u32 len, int *chg)
{
    struct obbt_sco_conn c;

    if (!s || !chg)
        return 0;
    *chg = 0;
    if (!obbt_evt_ok(evt, len))
        return 0;
    if (evt[0] == 0x2c || evt[0] == 0x2d) {
        if (!obbt_sco_conn_evt(evt, len, &c))
            return 0;
        if (c.status == 0) { /* a successful complete/change: the live handle and the negotiated parameters */
            s->handle = c.handle;
            s->txLen = c.txLen;
            s->rxLen = c.rxLen;
            if (c.code == 0x2c) /* 0x2D has no air mode: the successful 0x2C's value stays valid */
                s->airMode = c.airMode;
            s->active = 1;
            *chg = 1;
        }
        return 1;
    }
    if (evt[0] == 0x05 && len >= 6 && s->active && (u16)(evt[3] | evt[4] << 8) == s->handle) {
        obbt_sco_reset(s);
        *chg = 1;
        return 2;
    }
    return 0;
}

void obbt_sco_fifo_reset(struct obbt_sco_fifo *q)
{
    q->head = q->tail = 0;
}

u16 obbt_sco_fifo_used(const struct obbt_sco_fifo *q)
{
    return (u16)(q->head - q->tail);
}

int obbt_sco_push(struct obbt_sco_fifo *q, const u8 *pkt, u32 len)
{
    int dropped = 0;

    if (!q || !pkt || len > OBBT_SCO_PKT_MAX)
        return -1;
    if (obbt_sco_fifo_used(q) == OBBT_SCO_FIFO_N) {
        q->tail++; /* full: the oldest packet is dropped (the caller counts the overrun; latency stays bounded) */
        dropped = 1;
    }
    memcpy(q->pkt[q->head % OBBT_SCO_FIFO_N], pkt, len);
    q->len[q->head % OBBT_SCO_FIFO_N] = (u16)len;
    q->head++;
    return dropped;
}

/* the TX side (DESIGN 4): a full FIFO refuses — nothing is dropped or replaced, the caller answers
 * STATUS_DEVICE_BUSY. 0 queued, -1 full, -2 a bad length (not a full queue). */
int obbt_sco_put(struct obbt_sco_fifo *q, const u8 *pkt, u32 len)
{
    if (!q || !pkt || len > OBBT_SCO_PKT_MAX)
        return -2;
    if (obbt_sco_fifo_used(q) == OBBT_SCO_FIFO_N)
        return -1;
    memcpy(q->pkt[q->head % OBBT_SCO_FIFO_N], pkt, len);
    q->len[q->head % OBBT_SCO_FIFO_N] = (u16)len;
    q->head++;
    return 0;
}

int obbt_sco_pop(struct obbt_sco_fifo *q, u8 *out, u32 cap, u32 *len)
{
    if (!q || !len || obbt_sco_fifo_used(q) == 0)
        return 1;
    if (!out || q->len[q->tail % OBBT_SCO_FIFO_N] > cap) {
        q->tail++; /* the caller's buffer is too small: the packet is lost rather than stuck */
        *len = 0;
        return -1;
    }
    *len = q->len[q->tail % OBBT_SCO_FIFO_N];
    memcpy(out, q->pkt[q->tail % OBBT_SCO_FIFO_N], *len);
    q->tail++;
    return 0;
}

int obbt_sco_peek(const struct obbt_sco_fifo *q, const u8 **pkt, u32 *len)
{
    if (!q || !pkt || !len || obbt_sco_fifo_used(q) == 0)
        return 1;
    *pkt = q->pkt[q->tail % OBBT_SCO_FIFO_N];
    *len = q->len[q->tail % OBBT_SCO_FIFO_N];
    return 0;
}

void obbt_sco_drop(struct obbt_sco_fifo *q)
{
    if (q && obbt_sco_fifo_used(q) != 0)
        q->tail++;
}

int obbt_sco_query_ok(int kernelMode, u32 inSize, u32 outSize, u32 ifSize)
{
    return kernelMode && inSize == 0 && outSize == ifSize && ifSize != 0;
}

/* the codec the audio side asks for must match the negotiated air coding (HCI air mode: 0 u-law, 1 A-law,
 * 2 CVSD, 3 transparent; include/net/bluetooth/hci.h): codec 1 (8-kHz CVSD) requires air mode 2, codec 2
 * (16-kHz mSBC) rides transparent, air mode 3. OBBT_SCO_AIR_NONE (before any 0x2C) matches nothing. */
int obbt_sco_codec_ok(u32 codecId, u8 airMode)
{
    return (codecId == 1 && airMode == 2) || (codecId == 2 && airMode == 3);
}
