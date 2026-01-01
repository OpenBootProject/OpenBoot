/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* vMSC, see vmsc.h. Pure: only memcpy, memset. */

#include "string.h"
#include "vmsc.h"

enum { ST_IDLE, ST_DATA_IN, ST_DATA_OUT, ST_IN_HALT, ST_CSW };

static const u8 dev_desc[18] = {0x12, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x09, 0x12, 0x30, 0x0B, 0x00, 0x01, 0x01, 0x02, 0x03, 0x01};
static const u8 cfg_desc[32] = {0x09, 0x02, 0x20, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32,
                                0x09, 0x04, 0x00, 0x00, 0x02, 0x08, 0x06, 0x50, 0x00,
                                0x07, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,
                                0x07, 0x05, 0x02, 0x02, 0x00, 0x02, 0x00};
static const u8 qual_desc[10] = {0x0A, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x01, 0x00};
static const char *const strings[3] = {"OpenBoot", "Install media", "OBMSC0001"};

static u32 be16(const u8 *p) { return p[0] << 8 | p[1]; }
static u32 be32(const u8 *p) { return (u32)be16(p) << 16 | be16(p + 2); }
static u64 be64(const u8 *p) { return (u64)be32(p) << 32 | be32(p + 4); }
static void put32(u8 *p, u32 v) { p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v; }
static void put64(u8 *p, u64 v) { put32(p, v >> 32), put32(p + 4, v); }

static u32 lun_blocks32(const struct vmsc_lun *l)
{
    u64 b = l->bytes / l->block;

    return b > 0xFFFFFFFFu ? 0xFFFFFFFFu : b;
}

void vmsc_init(struct vmsc *m, const struct vmsc_lun *luns, u32 n)
{
    u32 i;

    memset(m, 0, sizeof(*m));
    m->n = n > VMSC_MAX_LUNS ? VMSC_MAX_LUNS : n;
    for (i = 0; i < m->n; i++) {
        m->lun[i] = luns[i];
        if (!m->lun[i].block)
            m->lun[i].block = 512;
    }
}

void vmsc_bot_reset(struct vmsc *m)
{
    m->state = ST_IDLE;
    m->hard_stall = 0;
    m->left = m->out_left = 0;
    memset(m->sense, 0, sizeof(m->sense));
}

/* ---- control ---- */

static enum vmsc_rc reply(const struct vmsc_setup *s, u8 *data, u32 *len, const u8 *p, u32 n)
{
    *len = n < s->wLength ? n : s->wLength;
    memcpy(data, p, *len);
    return VMSC_OK;
}

static enum vmsc_rc get_descriptor(const struct vmsc_setup *s, u8 *data, u32 *len)
{
    u8 type = s->wValue >> 8, idx = s->wValue & 0xFF, str[VMSC_CTL_MAX];
    u32 i, n;

    switch (type) {
    case 1:
        return idx ? VMSC_STALL : reply(s, data, len, dev_desc, sizeof(dev_desc));
    case 2:
        return idx ? VMSC_STALL : reply(s, data, len, cfg_desc, sizeof(cfg_desc));
    case 6:
        return idx ? VMSC_STALL : reply(s, data, len, qual_desc, sizeof(qual_desc));
    case 3:
        if (idx > 3)
            return VMSC_STALL;
        if (!idx) { /* language IDs: US English */
            static const u8 lang[4] = {4, 3, 9, 4};

            return reply(s, data, len, lang, sizeof(lang));
        }
        for (n = 0; strings[idx - 1][n]; n++)
            ;
        str[0] = 2 + 2 * n;
        str[1] = 3;
        for (i = 0; i < n; i++)
            str[2 + 2 * i] = strings[idx - 1][i], str[3 + 2 * i] = 0;
        return reply(s, data, len, str, 2 + 2 * n);
    default:
        return VMSC_STALL; /* includes other-speed (7) and BOS (0x0F) */
    }
}

static enum vmsc_rc reply_u16(const struct vmsc_setup *s, u8 *data, u32 *len, u16 v)
{
    u8 b[2] = {v, v >> 8};

    return reply(s, data, len, b, 2);
}

static enum vmsc_rc reply_byte(const struct vmsc_setup *s, u8 *data, u32 *len, u8 v)
{
    return reply(s, data, len, &v, 1);
}

enum vmsc_rc vmsc_control(struct vmsc *m, const struct vmsc_setup *s, u8 *data, u32 *len)
{
    switch (s->bRequest | s->bmRequestType << 8) {
    case 0x8006:
        return get_descriptor(s, data, len);
    case 0x0009: /* SET_CONFIGURATION */
        if (s->wValue > 1)
            return VMSC_STALL;
        m->config = s->wValue;
        *len = 0;
        return VMSC_OK;
    case 0x8008:
        return reply_byte(s, data, len, m->config);
    case 0x8000:
    case 0x8100:
        return reply_u16(s, data, len, 0);
    case 0x8200: /* the halt bit of the bulk endpoint */
        if (s->wIndex == 0x81)
            return reply_u16(s, data, len, m->hard_stall || m->state == ST_IN_HALT);
        return s->wIndex == 0x02 ? reply_u16(s, data, len, m->hard_stall) : VMSC_STALL;
    case 0x0201: /* CLEAR_FEATURE(ENDPOINT_HALT): lifts a data-length stall; a bad-CBW stall stays until vmsc_bot_reset (BOT 6.6.1) */
        if (s->wValue != 0 || (s->wIndex != 0x81 && s->wIndex != 0x02))
            return VMSC_STALL;
        if (s->wIndex == 0x81 && m->state == ST_IN_HALT)
            m->state = ST_CSW;
        *len = 0;
        return VMSC_OK;
    case 0x810A: /* GET_INTERFACE */
        return s->wIndex == 0 ? reply_byte(s, data, len, 0) : VMSC_STALL;
    case 0x010B: /* SET_INTERFACE: alt 0 only */
        if (s->wValue != 0 || s->wIndex != 0)
            return VMSC_STALL;
        *len = 0;
        return VMSC_OK;
    case 0xA1FE: /* Get Max LUN */
        if (s->wValue != 0 || s->wIndex != 0 || s->wLength < 1)
            return VMSC_STALL;
        return reply_byte(s, data, len, m->n ? m->n - 1 : 0);
    case 0x21FF: /* Bulk-Only Mass Storage Reset */
        if (s->wValue != 0 || s->wIndex != 0)
            return VMSC_STALL;
        vmsc_bot_reset(m);
        *len = 0;
        return VMSC_OK;
    default:
        return VMSC_STALL;
    }
}

/* ---- SCSI ---- */

static void fail(struct vmsc *m, u32 lun, u8 key, u8 asc, u8 ascq)
{
    m->status = 1;
    if (lun < m->n)
        m->sense[lun] = (struct vmsc_sense){key, asc, ascq};
}

/* data-in of n bytes from p, cut to the CDB's allocation length */
static void give(struct vmsc *m, const u8 *p, u32 n, u32 alloc)
{
    m->src = p;
    m->left = n < alloc ? n : alloc;
}

static void inquiry_std(struct vmsc *m, const struct vmsc_lun *l, u32 alloc)
{
    u32 i;

    memset(m->buf, 0, 36);
    m->buf[0] = l ? 0x00 : 0x7F; /* disk, or qualifier 011b: no device on this LUN */
    m->buf[1] = 0x80;            /* RMB */
    m->buf[2] = 6;               /* SPC-4 */
    m->buf[3] = 2;
    m->buf[4] = 31;
    memcpy(m->buf + 8, "OpenBoot", 8);
    memset(m->buf + 16, ' ', 16);
    for (i = 0; l && l->product && l->product[i] && i < 16; i++)
        m->buf[16 + i] = l->product[i];
    memcpy(m->buf + 32, "1.00", 4);
    give(m, m->buf, 36, alloc);
}

static void inquiry(struct vmsc *m, u32 lun, const u8 *cb)
{
    u32 alloc = be16(cb + 3);

    if (!(cb[1] & 1)) {
        if (cb[2])
            fail(m, lun, 5, 0x24, 0);
        else
            inquiry_std(m, &m->lun[lun], alloc);
        return;
    }
    memset(m->buf, 0, 16);
    switch (cb[2]) {
    case 0x00: /* supported pages: 00, 80 */
        m->buf[3] = 2, m->buf[5] = 0x80;
        give(m, m->buf, 6, alloc);
        break;
    case 0x80: /* unit serial number: the device's */
        m->buf[1] = 0x80, m->buf[3] = 9;
        memcpy(m->buf + 4, strings[2], 9);
        give(m, m->buf, 13, alloc);
        break;
    default:
        fail(m, lun, 5, 0x24, 0);
    }
}

static void request_sense(struct vmsc *m, u32 lun, u32 alloc)
{
    struct vmsc_sense s = {5, 0x25, 0}; /* LUN not supported */

    if (lun < m->n) {
        s = m->sense[lun];
        m->sense[lun] = (struct vmsc_sense){0, 0, 0};
    }
    memset(m->buf, 0, 18);
    m->buf[0] = 0x70;
    m->buf[2] = s.key;
    m->buf[7] = 10;
    m->buf[12] = s.asc;
    m->buf[13] = s.ascq;
    give(m, m->buf, 18, alloc);
}

static void mode_sense(struct vmsc *m, bool ten, u32 alloc)
{
    memset(m->buf, 0, 8);
    if (ten) {
        m->buf[1] = 6;
        m->buf[3] = 0x80; /* WP */
        give(m, m->buf, 8, alloc);
    } else {
        m->buf[0] = 3;
        m->buf[2] = 0x80; /* WP */
        give(m, m->buf, 4, alloc);
    }
}

static void do_read(struct vmsc *m, u32 lun, u64 lba, u64 n)
{
    const struct vmsc_lun *l = &m->lun[lun];
    u64 blocks = l->bytes / l->block, bytes;

    if (n > blocks || lba > blocks - n) {
        fail(m, lun, 5, 0x21, 0); /* LBA out of range */
        return;
    }
    bytes = n * l->block;
    m->src = l->base + lba * l->block;
    m->left = bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : bytes;
    m->rd[lun] += n;
}

static void scsi(struct vmsc *m, u32 lun, const u8 *cb)
{
    const struct vmsc_lun *l = lun < m->n ? &m->lun[lun] : NULL;
    u8 op = cb[0];

    m->status = 0;
    m->wr = 0;
    m->left = 0;
    if (!l) {
        if (op == 0x12)
            inquiry_std(m, NULL, be16(cb + 3));
        else if (op == 0x03)
            request_sense(m, lun, cb[4]);
        else
            fail(m, lun, 5, 0x25, 0);
        return;
    }
    if (op != 0x12 && op != 0x03)
        m->sense[lun] = (struct vmsc_sense){0, 0, 0};
    switch (op) {
    case 0x00: /* TEST UNIT READY */
    case 0x1B: /* START STOP UNIT */
    case 0x1E: /* PREVENT ALLOW MEDIUM REMOVAL */
        break;
    case 0x03:
        request_sense(m, lun, cb[4]);
        break;
    case 0x12:
        inquiry(m, lun, cb);
        break;
    case 0x25: /* READ CAPACITY (10) */
        put32(m->buf, lun_blocks32(l) - 1);
        put32(m->buf + 4, l->block);
        give(m, m->buf, 8, 8);
        break;
    case 0x9E: /* SERVICE ACTION IN (16): READ CAPACITY (16) */
        if ((cb[1] & 0x1F) != 0x10) {
            fail(m, lun, 5, 0x24, 0);
            break;
        }
        memset(m->buf, 0, 32);
        put64(m->buf, l->bytes / l->block - 1);
        put32(m->buf + 8, l->block);
        give(m, m->buf, 32, be32(cb + 10));
        break;
    case 0x23: /* READ FORMAT CAPACITIES: one descriptor, formatted media */
        memset(m->buf, 0, 12);
        m->buf[3] = 8;
        put32(m->buf + 4, lun_blocks32(l));
        m->buf[8] = 2;
        m->buf[9] = l->block >> 16, m->buf[10] = l->block >> 8, m->buf[11] = l->block;
        give(m, m->buf, 12, be16(cb + 7));
        break;
    case 0x1A:
        mode_sense(m, false, cb[4]);
        break;
    case 0x5A:
        mode_sense(m, true, be16(cb + 7));
        break;
    case 0x28:
        do_read(m, lun, be32(cb + 2), be16(cb + 7));
        break;
    case 0x88:
        do_read(m, lun, be64(cb + 2), be32(cb + 10));
        break;
    case 0x0A: /* WRITE (6), (10), (16): refused, write protected */
    case 0x2A:
    case 0x8A:
        m->wr = 1;
        fail(m, lun, 7, 0x27, 0);
        break;
    default:
        fail(m, lun, 5, 0x20, 0); /* invalid command operation code */
    }
}

/* ---- Bulk-Only transport ---- */

static void bad_cbw(struct vmsc *m)
{
    m->bad_cbw++;
    m->hard_stall = 1;
}

static enum vmsc_rc cbw(struct vmsc *m, const u8 *b, u32 len)
{
    u8 cb[16];
    u32 dtl, cb_len;

    if (len != 31 || be32(b) != 0x55534243 || (b[13] & 0xF0) || !b[14] || b[14] > 16) {
        bad_cbw(m);
        return VMSC_STALL;
    }
    dtl = b[8] | b[9] << 8 | b[10] << 16 | (u32)b[11] << 24;
    m->tag = b[4] | b[5] << 8 | b[6] << 16 | (u32)b[7] << 24;
    cb_len = b[14];
    memset(cb, 0, sizeof(cb));
    memcpy(cb, b + 15, cb_len);
    scsi(m, b[13] & 0x0F, cb);
    m->residue = dtl;
    m->out_left = 0;
    if (!dtl) { /* BOT cases 1, 2, 3 */
        if (m->left)
            m->status = 2, m->left = 0;
        m->state = ST_CSW;
    } else if (b[12] & 0x80) { /* host expects data-in: device data short of it ends in a stall unless it ended with a short packet */
        if (m->left > dtl)
            m->left = dtl, m->status = 2; /* case 7 */
        m->residue = dtl - m->left;
        m->halt_after = m->residue && m->left % VMSC_BULK_MPS == 0;
        m->state = m->left ? ST_DATA_IN : ST_IN_HALT;
    } else { /* data-out: swallowed; a command that is not a WRITE has no business with it */
        if (m->left)
            m->left = 0, m->status = 2;
        else if (!m->wr && !m->status)
            m->status = 2;
        m->out_left = dtl;
        m->state = ST_DATA_OUT;
    }
    return VMSC_OK;
}

enum vmsc_rc vmsc_bulk_out(struct vmsc *m, const u8 *buf, u32 len)
{
    if (m->hard_stall)
        return VMSC_STALL;
    if (m->state == ST_DATA_OUT) {
        m->out_left -= len < m->out_left ? len : m->out_left;
        if (!m->out_left)
            m->state = ST_CSW;
        return VMSC_OK;
    }
    if (m->state != ST_IDLE)
        return VMSC_NAK;
    return cbw(m, buf, len);
}

enum vmsc_rc vmsc_bulk_in(struct vmsc *m, u32 cap, const u8 **src, u32 *len)
{
    u32 n;

    if (m->hard_stall || m->state == ST_IN_HALT)
        return VMSC_STALL;
    if (m->state == ST_DATA_IN) {
        n = cap < m->left ? cap : m->left;
        if (!n)
            return VMSC_NAK;
        *src = m->src;
        *len = n;
        m->src += n;
        m->left -= n;
        if (!m->left)
            m->state = m->halt_after ? ST_IN_HALT : ST_CSW;
        return VMSC_OK;
    }
    if (m->state == ST_CSW && cap >= VMSC_CSW_LEN) {
        memcpy(m->buf, "USBS", 4);
        m->buf[4] = m->tag, m->buf[5] = m->tag >> 8, m->buf[6] = m->tag >> 16, m->buf[7] = m->tag >> 24;
        m->buf[8] = m->residue, m->buf[9] = m->residue >> 8, m->buf[10] = m->residue >> 16, m->buf[11] = m->residue >> 24;
        m->buf[12] = m->status;
        *src = m->buf;
        *len = VMSC_CSW_LEN;
        m->state = ST_IDLE;
        return VMSC_OK;
    }
    return VMSC_NAK;
}
