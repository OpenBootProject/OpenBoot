/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dcp_zc_proto.h"
#include "string.h"

/* the layouts of dcp_probe.c, proven on HW (probes 2e, 2g); see dcp_zc_proto.h */
struct afkv2_head {
    u8 ctr;
    u8 b1;
    u16 channel;
    u32 len;
} PACKED;

struct afkep_hdr {
    u64 tag;
    u8 type, cls, flags;
    u8 pad[5];
} PACKED;

struct cmd_head { /* a command: word is the rx size; a reply: the retcode */
    u8 flags, seq;
    u16 pad;
    u32 word;
} PACKED;

struct oob {
    u64 rxbuf, txbuf;
    u32 rxlen, txlen;
} PACKED;

_Static_assert(sizeof(struct afkv2_head) == 8, "AFKEPV2 head");
_Static_assert(sizeof(struct afkep_hdr) == 16, "AFKEP header");
_Static_assert(sizeof(struct cmd_head) == 8, "command and reply head");
_Static_assert(sizeof(struct oob) == 24, "OOB block");

#define AFK_CLASS_REPORT  0
#define AFK_CLASS_COMMAND 1
#define AFK_CLASS_REPLY   2
#define AFK_HFLAG_OOB     1
#define AFK_T_PUBLISH     0x11 /* the announce */
#define AFK_T_OPEN        0x12
#define AFK_T_STD_SERVICE 0xc0 /* the type of a disp0-service command and its reply */

#define OFF_HEADS   0x18 /* after the AFKEPV2 head and the AFKEP header: the command or reply head */
#define OFF_OOB     0x20
#define OFF_OOB_PAY 0x38 /* the payload of a command with an OOB block */
#define OFF_IL_PAY  0x20 /* the payload of a command without */
#define ANN_NAME    0x18 /* the announce's service name, 32 bytes */
#define ANN_NAME_LEN 32

#define IB_HDR       16     /* the iBoot-interface header {op, length, 0, 0} */
#define RX_SIZE_IL   0x1000 /* rx size of a command without an OOB block */
#define QE_HDR       16     /* the 'IOP ' header of a ring entry, written by the caller */
#define TX_ALIGN     128

/* swap_set_layer_cmd_v13_3, the form this firmware takes (dcp_probe.c's ib_set_layer) */
#define ADDR_PLANAR 1

struct ib_plane {
    u32 unk1;
    u64 addr;
    u32 tile_size, stride, unk2[4], addr_format, unk3;
} PACKED;

struct ib_layer {
    struct ib_plane planes[3];
    u32 unk, plane_cnt, width, height, surface_fmt, colorspace, eotf;
    u8 transform, padding[3];
} PACKED;

struct ib_rect {
    u32 w, h, x, y;
} PACKED;

struct ib_set_layer {
    u32 unk, layer_id;
    struct ib_layer layer;
    u32 unk3, unk4;
    struct ib_rect src, dst;
    u32 unk2;
} PACKED;

_Static_assert(sizeof(struct ib_plane) == 0x2c, "plane");
_Static_assert(sizeof(struct ib_layer) == 0xa4, "layer");
_Static_assert(sizeof(struct ib_set_layer) == 0xd8, "swap_set_layer body, 0xe8 with the iBoot header");

static void put_heads(u8 *out, u32 size, u8 ctr, u16 channel, u8 type, u8 cls, u8 flags)
{
    struct afkv2_head *h = (void *)out;
    struct afkep_hdr *e = (void *)(out + sizeof *h);

    memset(out, 0, OFF_HEADS);
    h->ctr = ctr;
    h->channel = channel;
    h->len = size - sizeof *h;
    e->type = type;
    e->cls = cls;
    e->flags = flags;
}

u32 dcpzc_frame_open(u8 *out, u32 cap, u8 ctr, u16 channel)
{
    u32 size = sizeof(struct afkv2_head) + sizeof(struct afkep_hdr);

    if (cap < size)
        return 0;
    put_heads(out, size, ctr, channel, AFK_T_OPEN, AFK_CLASS_REPORT, 1);
    return size;
}

/* the heads of a command, then the payload at off */
static u32 cmd_frame(u8 *out, u32 cap, u32 off, u8 ctr, u16 channel, u8 seq, u8 flags, u32 rx_size,
                     const void *payload, u32 plen)
{
    struct cmd_head *c = (void *)(out + OFF_HEADS);
    u32 size;

    if (cap < off || plen > cap - off)
        return 0;
    size = off + plen;
    put_heads(out, size, ctr, channel, AFK_T_STD_SERVICE, AFK_CLASS_COMMAND, 0);
    memset(out + OFF_HEADS, 0, off - OFF_HEADS);
    c->flags = flags;
    c->seq = seq;
    c->word = rx_size;
    if (plen)
        memcpy(out + off, payload, plen);
    return size;
}

u32 dcpzc_frame_cmd_oob(u8 *out, u32 cap, u8 ctr, u16 channel, u8 seq, u64 txbuf_dva, u64 rxbuf_dva, u32 txlen,
                        const void *payload, u32 plen)
{
    struct oob *o = (void *)(out + OFF_OOB);
    u32 size = cmd_frame(out, cap, OFF_OOB_PAY, ctr, channel, seq, AFK_HFLAG_OOB, DCPZC_IB_BUF, payload, plen);

    if (!size)
        return 0;
    o->rxbuf = rxbuf_dva;
    o->txbuf = txbuf_dva;
    o->rxlen = DCPZC_IB_BUF;
    o->txlen = txlen;
    return size;
}

u32 dcpzc_frame_cmd_inline(u8 *out, u32 cap, u8 ctr, u16 channel, u8 seq, const void *payload, u32 plen)
{
    return cmd_frame(out, cap, OFF_IL_PAY, ctr, channel, seq, 0, RX_SIZE_IL, payload, plen);
}

u32 dcpzc_ib_payload(u8 *out, u32 cap, u32 op, const void *body, u32 blen)
{
    u32 hdr[4] = {op, IB_HDR + blen, 0, 0};

    if (cap < IB_HDR || blen > cap - IB_HDR)
        return 0;
    memcpy(out, hdr, IB_HDR);
    if (blen)
        memcpy(out + IB_HDR, body, blen);
    return IB_HDR + blen;
}

u32 dcpzc_layer_v13_3(u8 *out, u32 cap, u64 iova, u32 w, u32 h, u32 stride, u32 fmt)
{
    struct ib_set_layer sl = {0};

    sl.layer.planes[0].addr = iova;
    sl.layer.planes[0].stride = stride;
    sl.layer.planes[0].addr_format = ADDR_PLANAR;
    sl.layer.plane_cnt = 1;
    sl.layer.width = w;
    sl.layer.height = h;
    sl.layer.surface_fmt = fmt;
    sl.layer.colorspace = 1;
    sl.layer.eotf = 1;
    sl.src = (struct ib_rect){w, h, 0, 0};
    sl.dst = sl.src;
    return dcpzc_ib_payload(out, cap, DCPZC_OP_SET_LAYER, &sl, sizeof sl);
}

/* the NUL-terminated name of an announce, or NULL if the 32 bytes are not one */
static const char *announce_name(const u8 *d, u32 size)
{
    if (size < ANN_NAME + ANN_NAME_LEN || d[ANN_NAME] < 0x20 || d[ANN_NAME] >= 0x7f)
        return NULL;
    for (u32 i = 0; i < ANN_NAME_LEN; i++)
        if (!d[ANN_NAME + i])
            return (const char *)d + ANN_NAME;
    return NULL;
}

int dcpzc_parse_entry(const u8 *d, u32 size, struct dcpzc_entry *e)
{
    if (size < OFF_HEADS)
        return -1;

    const struct afkv2_head *h = (const void *)d;
    const struct afkep_hdr *ep = (const void *)(d + sizeof *h);
    const struct cmd_head *r = (const void *)(d + OFF_HEADS);

    *e = (struct dcpzc_entry){.channel = h->channel, .type = ep->type, .class = ep->cls, .tag = ep->tag};
    if (ep->cls == AFK_CLASS_REPORT && ep->type == AFK_T_PUBLISH) {
        e->name = announce_name(d, size);
    } else if (ep->cls == AFK_CLASS_REPLY) {
        if (size < OFF_OOB)
            return -1;
        e->seq = r->seq;
        e->retcode = r->word;
        if (!(r->flags & AFK_HFLAG_OOB)) {
            e->body = d + OFF_IL_PAY;
            e->blen = size - OFF_IL_PAY;
        } else if (size < OFF_OOB_PAY) {
            return -1;
        } else {
            u32 rxlen = ((const struct oob *)(d + OFF_OOB))->rxlen;

            /* the DCP's word, bounded by the size of the rx buffer it names, as dcp_probe.c does */
            e->blen = rxlen < DCPZC_IB_BUF ? rxlen : DCPZC_IB_BUF;
        }
    }
    return 0;
}

int dcpzc_announce_channel(const u8 *d, u32 size, const char *want)
{
    struct dcpzc_entry e;
    const char *n;

    if (dcpzc_parse_entry(d, size, &e) || !e.name)
        return -1;
    for (n = e.name; *n && *n == *want; n++, want++)
        ;
    return *n == *want ? e.channel : -1;
}

u32 dcpzc_tx_advance(u32 size)
{
    return (QE_HDR + size + TX_ALIGN - 1) & ~(u32)(TX_ALIGN - 1);
}

bool dcpzc_rx_wraps(u32 rptr, u32 size, u32 bufsz)
{
    return rptr >= bufsz || size > bufsz - rptr || bufsz - rptr - size < QE_HDR;
}

u32 dcpzc_rx_next(u32 end, u32 wptr, u32 bufsz, bool m64, bool m128)
{
    u32 c64 = (end + 63u) & ~63u, c128 = (end + 127u) & ~127u;
    u32 n64 = c64 >= bufsz ? 0 : c64, n128 = c128 >= bufsz ? 0 : c128;

    if (n64 == wptr || m64)
        return n64;
    if (n128 == wptr || m128 || c128 >= bufsz)
        return n128;
    return n64;
}

#define MODE_HDR   12 /* {op, len, count} before the entries of a mode list */
#define MODE_ENTRY 24

static u32 rd32(const u8 *p)
{
    u32 v;

    memcpy(&v, p, 4);
    return v;
}

/* the entries a list reply holds: the count it states, capped by the bytes that are there */
static u32 mode_count(const u8 *l, u32 len)
{
    u32 n, room;

    if (!l || len < MODE_HDR)
        return 0;
    n = rd32(l + 8);
    room = (len - MODE_HDR) / MODE_ENTRY;
    return n < room ? n : room;
}

u32 dcpzc_pick_mode(const u8 *tm, u32 tmlen, const u8 *cm, u32 cmlen, u32 w, u32 h, u32 fps, u8 *body)
{
    u32 i, nt = mode_count(tm, tmlen), nc = mode_count(cm, cmlen);

    if (!nt)
        return DCPZC_PICK_NO_TIMING;
    if (!nc || rd32(cm + MODE_HDR) != 1) /* colour[0] must be valid: set_mode matches on it */
        return DCPZC_PICK_NO_COLOR;
    for (i = 0; i < nt; i++) {
        const u8 *e = tm + MODE_HDR + i * MODE_ENTRY;

        if (rd32(e) == 1 && rd32(e + 4) == w && rd32(e + 8) == h && rd32(e + 12) == fps) {
            memcpy(body, e, MODE_ENTRY);
            memcpy(body + MODE_ENTRY, cm + MODE_HDR, MODE_ENTRY);
            return DCPZC_PICK_OK;
        }
    }
    return DCPZC_PICK_NO_MATCH;
}
