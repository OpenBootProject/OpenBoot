/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt core: what the transport reads of an audio link (bt12): latency buckets, the AVDTP channel request that marks a handle as an audio link, AVDTP start /
 * suspend, the SBC frames of a media packet, and the link policy the controller is given for such a link. */
#include "obbt_core.h"

void obbt_hist_add(struct obbt_hist *h, u64 us)
{
    u32 k = 0;
    u64 lim = 1000;

    while (k < OBBT_HIST_N - 1u && us >= lim) {
        k++;
        lim <<= 1;
    }
    h->b[k]++;
    if (us > h->max)
        h->max = us > 0xffffffffull ? 0xffffffffu : (u32)us;
}

static u16 handle_of(const u8 *acl) { return (u16)((acl[0] | acl[1] << 8) & 0x0fff); }

int obbt_handle_get(const u8 *map, u16 h)
{
    h &= 0x0fff;
    return (map[h >> 3] >> (h & 7)) & 1;
}

void obbt_handle_set(u8 *map, u16 h, int on)
{
    h &= 0x0fff;
    if (on)
        map[h >> 3] |= (u8)(1u << (h & 7));
    else
        map[h >> 3] &= (u8)~(1u << (h & 7));
}

int obbt_acl_avdtp_conn(const u8 *acl, u32 len)
{
    /* ACL header 4, L2CAP length 2, channel 0x0001 (signalling), then code 0x02 Connection Request, id, length 4, PSM, source channel */
    if (!obbt_acl_ok(acl, len) || len < 16 || (acl[1] >> 4 & 3) == 1) /* a continuing fragment has no L2CAP header */
        return 0;
    return acl[6] == 0x01 && acl[7] == 0x00 && acl[8] == 0x02 && acl[12] == 0x19 && acl[13] == 0x00;
}

int obbt_acl_avdtp_sig(const u8 *acl, u32 len)
{
    u32 l;
    u8 id;

    if (!obbt_acl_ok(acl, len) || len < 10 || (acl[1] >> 4 & 3) == 1)
        return 0;
    l = (u32)(acl[4] | acl[5] << 8);
    if (l + 8u != len || (acl[8] & 0x0c) != 0) /* one whole L2CAP frame, an AVDTP single packet */
        return 0;
    id = acl[9] & 0x3f;
    if (id != 7 && id != 9)
        return 0;
    if ((acl[8] & 3) == 0 && l == 3)
        return id; /* command with one stream end point */
    if ((acl[8] & 3) == 2 && l == 2)
        return 0x100 | id; /* response accept */
    if ((acl[8] & 3) == 3)
        return 0x200 | id; /* response reject */
    return 0;
}

int obbt_acl_sbc(const u8 *acl, u32 len, u32 *frames, u32 *loud, u32 *first, u32 *last)
{
    u32 l, n, i, off, flen, sb, ch, blocks, bitpool, mode, bits, sfbit, j;

    *frames = *loud = *first = *last = 0;
    if (!obbt_acl_ok(acl, len) || len < 8u + 12u + 1u + 4u || (acl[1] >> 4 & 3) == 1)
        return -1;
    l = (u32)(acl[4] | acl[5] << 8);
    if (l + 8u != len || (acl[8] & 0xc0) != 0x80 || (acl[8] & 0x2f) != 0) /* RTP version 2, no padding, no extension, no contributing sources */
        return -1;
    n = acl[20] & 0x0f; /* the A2DP SBC media payload header: frames in this packet (no fragmentation) */
    if (!n || (acl[20] & 0xe0))
        return -1;
    off = 21;
    for (i = 0; i < n; i++) {
        u32 mx = 0;

        if (off + 4u > len || acl[off] != 0x9c)
            return -1;
        blocks = 4u * (1u + (acl[off + 1] >> 4 & 3));
        mode = acl[off + 1] >> 2 & 3; /* 0 mono, 1 dual, 2 stereo, 3 joint stereo */
        ch = mode == 0 ? 1u : 2u;
        sb = acl[off + 1] & 1 ? 8u : 4u;
        bitpool = acl[off + 2];
        bits = mode == 0 || mode == 1 ? blocks * ch * bitpool : (mode == 3 ? sb : 0u) + blocks * bitpool;
        flen = 4u + 4u * sb * ch / 8u + (bits + 7u) / 8u;
        if (off + flen > len)
            return -1;
        sfbit = 32u + (mode == 3 ? sb : 0u); /* the scale factors, 4 bits each, follow the header (and the join bits) */
        for (j = 0; j < sb * ch; j++) {
            u32 b = sfbit + 4u * j;
            u32 v = (b & 4u) ? (acl[off + (b >> 3)] & 0x0fu) : (u32)(acl[off + (b >> 3)] >> 4);

            if (v > mx)
                mx = v;
        }
        if (mx >= OBBT_SBC_LOUD) {
            if (!*loud)
                *first = i;
            *last = i;
            (*loud)++;
        }
        off += flen;
    }
    if (off != len)
        return -1;
    *frames = n;
    return 0;
}

int obbt_cmd_nosniff(u8 *cmd, u32 len, const u8 *audio)
{
    /* HCI_Write_Link_Policy_Settings: opcode 0x080d, plen 4, handle, settings (bit 2 = sniff mode allowed) */
    if (obbt_cmd_opcode(cmd, len) != OBBT_OP_WRITE_LINK_POLICY || len != 7 || cmd[2] != 4)
        return 0;
    if (!obbt_handle_get(audio, (u16)(cmd[3] | cmd[4] << 8)) || !(cmd[5] & 0x04))
        return 0;
    cmd[5] &= (u8)~0x04;
    return 1;
}

static void put16(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

int obbt_cmd_sniff_short(u8 *cmd, u32 len, const u8 *audio, int refuse)
{
    if (obbt_cmd_opcode(cmd, len) != OBBT_OP_SNIFF_MODE || len != 13 || cmd[2] != 10)
        return 0;
    if (!obbt_handle_get(audio, (u16)(cmd[3] | cmd[4] << 8)))
        return 0;
    if (refuse) {
        put16(cmd + 5, 0);
        return 1;
    }
    if ((u32)(cmd[5] | cmd[6] << 8) <= OBBT_SNIFF_MAX)
        return 0;
    put16(cmd + 5, OBBT_SNIFF_MAX);
    put16(cmd + 7, OBBT_SNIFF_MIN);
    put16(cmd + 9, OBBT_SNIFF_ATTEMPT);
    put16(cmd + 11, OBBT_SNIFF_TIMEOUT);
    return 1;
}

u16 obbt_acl_handle(const u8 *acl, u32 len)
{
    return len >= 2 ? handle_of(acl) : 0;
}
