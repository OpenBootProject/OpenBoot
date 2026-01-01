/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt core: HCI packets on the in-place rings, the BthX buffer rules and the LE/BR-EDR ACL router (design 5.4, 10). */
#include "obbt_core.h"

static u32 get32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

u32 obbt_cmd_elem(u8 *e, u32 footer, u16 tag, u16 opcode, const u8 *params, u8 plen)
{
    u32 len = 3u + plen;

    if (len > footer)
        return 0;
    memset(e, 0, 16 + footer);
    obbt_td(e, OBBT_TD_INLINE, len, OBBT_NO_ADDR, tag);
    e[16] = (u8)opcode;
    e[17] = (u8)(opcode >> 8);
    e[18] = plen;
    if (plen)
        memcpy(e + 19, params, plen);
    return len;
}

u32 obbt_pkt_elem(u8 *e, u32 footer, u16 tag, const u8 *pkt, u32 len)
{
    if (len > footer)
        return 0;
    obbt_td(e, OBBT_TD_INLINE, len, OBBT_NO_ADDR, tag);
    memcpy(e + 16, pkt, len);
    return len;
}

int obbt_cmd_done(const u8 *evt, u32 len, u16 opcode, u8 *status)
{
    if (!obbt_evt_ok(evt, len))
        return 0;
    if (evt[0] == 0x0e && len >= 6 && (evt[3] | evt[4] << 8) == opcode) {
        *status = evt[5];
        return 1;
    }
    if (evt[0] == 0x0f && len >= 6 && (evt[4] | evt[5] << 8) == opcode) {
        *status = evt[2];
        return 2;
    }
    return 0;
}

int obbt_evt_notable(const u8 *e, u32 len, u32 *show)
{
    *show = len;
    if (!obbt_evt_ok(e, len))
        return 0;
    switch (e[0]) {
    case 0x03: /* Connection Complete */
    case 0x04: /* Connection Request */
    case 0x05: /* Disconnection Complete */
    case 0x06: /* Authentication Complete */
    case 0x07: /* Remote Name Request Complete: the status and the address */
        if (e[0] == 0x07)
            *show = 9;
        return 1;
    case 0x08: /* Encryption Change */
    case 0x0b: /* Read Remote Supported Features Complete */
    case 0x10: /* Hardware Error */
    case 0x12: /* Role Change */
    case 0x16: /* PIN Code Request */
    case 0x17: /* Link Key Request */
    case 0x31: /* IO Capability Request */
    case 0x32: /* IO Capability Response */
    case 0x33: /* User Confirmation Request */
    case 0x36: /* Simple Pairing Complete */
        return 1;
    case 0x18: /* Link Key Notification: the address only */
        *show = 8;
        return 1;
    case 0x0e: /* Command Complete with a status that is not success (the status is the first return parameter of nearly every command) */
        return len >= 6 && e[5] != 0;
    case 0x0f: /* Command Status that is not "pending" */
        return len >= 3 && e[2] != 0;
    case 0x3e: /* LE Connection Complete, Enhanced Connection Complete (v1), Connection Update Complete; a long term key request shows its handle only */
        if (len >= 3 && e[2] == 0x05) {
            *show = 5;
            return 1;
        }
        return len >= 3 && (e[2] == 0x01 || e[2] == 0x0a || e[2] == 0x03);
    default:
        return 0;
    }
}

int obbt_evt_ok(const u8 *evt, u32 len)
{
    return evt && len >= 2 && len == 2u + evt[1];
}

int obbt_acl_ok(const u8 *acl, u32 len)
{
    return acl && len >= 4 && len == 4u + (u32)(acl[2] | acl[3] << 8);
}

int obbt_bthx_write(const void *in, u32 insize, u32 outsize, u32 max_acl, u8 *type, const u8 **data, u32 *len)
{
    const u8 *b = (const u8 *)in;
    u32 l;

    if (!b || insize < OBBT_BTHX_HDR || outsize != 4)
        return -1;
    l = get32(b);
    if (l > insize - OBBT_BTHX_HDR)
        return -1;
    if (b[4] == OBBT_PKT_CMD) {
        if (l < 3 || l != 3u + b[OBBT_BTHX_HDR + 2])
            return -1;
    } else if (b[4] == OBBT_PKT_ACL) {
        if (!obbt_acl_ok(b + OBBT_BTHX_HDR, l) || l > max_acl)
            return -1;
    } else
        return -1;
    *type = b[4];
    *data = b + OBBT_BTHX_HDR;
    *len = l;
    return 0;
}

int obbt_bthx_read(const void *in, u32 insize, u32 outsize, u8 *type)
{
    u32 t;

    if (!in || insize != 4 || outsize < OBBT_BTHX_HDR)
        return -1;
    t = get32((const u8 *)in);
    if (t != OBBT_PKT_EVT && t != OBBT_PKT_ACL)
        return -1;
    *type = (u8)t;
    return 0;
}

int obbt_bthx_fill(void *out, u32 outsize, u8 type, const u8 *data, u32 len, u32 *written)
{
    u8 *b = (u8 *)out;

    if (outsize < OBBT_BTHX_HDR || len > outsize - OBBT_BTHX_HDR)
        return -1;
    b[0] = (u8)len;
    b[1] = (u8)(len >> 8);
    b[2] = (u8)(len >> 16);
    b[3] = (u8)(len >> 24);
    b[4] = type;
    memcpy(b + OBBT_BTHX_HDR, data, len);
    *written = OBBT_BTHX_HDR + len;
    return 0;
}

static void set_le(struct obbt_router *r, u16 h, int le)
{
    h &= 0x0fff;
    if (le)
        r->le[h >> 3] |= (u8)(1u << (h & 7));
    else
        r->le[h >> 3] &= (u8)~(1u << (h & 7));
}

void obbt_router_event(struct obbt_router *r, const u8 *e, u32 len)
{
    if (!obbt_evt_ok(e, len))
        return;
    if (e[0] == 0x3e && len >= 6 && (e[2] == 0x01 || e[2] == 0x0a) && e[3] == 0)
        set_le(r, (u16)(e[4] | e[5] << 8), 1); /* LE (Enhanced) Connection Complete, success */
    else if (e[0] == 0x03 && len >= 5 && e[2] == 0)
        set_le(r, (u16)(e[3] | e[4] << 8), 0); /* Connection Complete (BR/EDR) */
    else if (e[0] == 0x05 && len >= 5 && e[2] == 0)
        set_le(r, (u16)(e[3] | e[4] << 8), 0); /* Disconnection Complete */
}

enum obbt_ring_ix obbt_router_acl(const struct obbt_router *r, const u8 *acl, u32 len)
{
    u16 h;

    if (!acl || len < 2)
        return OBBT_ACL_TX;
    h = (u16)((acl[0] | acl[1] << 8) & 0x0fff);
    return (r->le[h >> 3] >> (h & 7)) & 1 ? OBBT_LE_TX : OBBT_ACL_TX;
}
