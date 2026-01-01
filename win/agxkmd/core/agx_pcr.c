// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_pcr.h"

#include <string.h>

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;

    memcpy(&v, p, 4);
    return v;
}

static void wr32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static uint32_t slots_for(uint32_t bytes)
{
    return bytes < AGX_PCR_HDR + AGX_PCR_REC ? 0 : (bytes - AGX_PCR_HDR) / AGX_PCR_REC;
}

int agx_pcr_valid(const void *buf, uint32_t bytes)
{
    const uint8_t *p = buf;
    uint64_t magic;
    uint32_t ns = slots_for(bytes);

    if (p == NULL || ns == 0)
        return 0;
    memcpy(&magic, p, 8);
    return magic == AGX_PCR_MAGIC && rd32(p + 0x0c) == ns && rd32(p + 0x14) == AGX_PCR_REC;
}

int agx_pcr_adopt(struct agx_pcr *r, void *buf, uint32_t bytes)
{
    uint8_t *p = buf;
    int kept;
    uint32_t inst;

    r->buf = NULL;
    r->bytes = 0;
    r->nslots = 0;
    if (p == NULL || slots_for(bytes) == 0)
        return 0;
    kept = agx_pcr_valid(p, bytes);
    if (kept) {
        inst = rd32(p + 0x10) + 1;
    } else {
        const uint64_t magic = AGX_PCR_MAGIC;

        memset(p, 0, bytes);
        memcpy(p, &magic, 8);
        wr32(p + 0x0c, slots_for(bytes));
        wr32(p + 0x14, AGX_PCR_REC);
        inst = 1;
    }
    wr32(p + 0x10, inst);
    r->bytes = bytes;
    r->nslots = slots_for(bytes);
    r->buf = p;
    return kept;
}

uint32_t agx_pcr_append(struct agx_pcr *r, const char *text, size_t len, uint32_t ms)
{
    uint8_t *rec;
    uint32_t seq, inst;
    uint16_t inst16, len16;

    if (r == NULL || r->buf == NULL)
        return 0xffffffffu;
    if (len > 0 && text[len - 1] == '\n')
        len--;
    if (len > AGX_PCR_TEXT - 1)
        len = AGX_PCR_TEXT - 1;
    seq = rd32(r->buf + 8);
    inst = rd32(r->buf + 0x10);
    rec = r->buf + AGX_PCR_HDR + (size_t)(seq % r->nslots) * AGX_PCR_REC;
    wr32(rec, 0xffffffffu); /* the slot is invalid while it is rewritten */
    for (size_t i = 0; i < len; i++) {
        const unsigned char c = (unsigned char)text[i];

        rec[16 + i] = (c < 0x20 && c != '\t') ? '?' : c;
    }
    rec[16 + len] = 0;
    wr32(rec + 4, ms);
    inst16 = (uint16_t)inst;
    len16 = (uint16_t)len;
    memcpy(rec + 8, &inst16, 2);
    memcpy(rec + 10, &len16, 2);
    wr32(rec + 12, 0);
    wr32(rec, seq); /* published */
    wr32(r->buf + 8, seq + 1);
    return seq;
}

uint32_t agx_pcr_next_seq(const void *buf)
{
    return rd32((const uint8_t *)buf + 8);
}

uint32_t agx_pcr_inst(const void *buf)
{
    return rd32((const uint8_t *)buf + 0x10);
}

uint32_t agx_pcr_oldest_seq(const void *buf, uint32_t bytes)
{
    const uint32_t next = agx_pcr_next_seq(buf), ns = slots_for(bytes);

    return next > ns ? next - ns : 0;
}

static size_t put_dec(char *o, uint32_t v, int pad)
{
    char t[10];
    int n = 0, i;
    size_t k = 0;

    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    for (i = n; i < pad; i++)
        o[k++] = '0';
    while (n != 0)
        o[k++] = t[--n];
    return k;
}

size_t agx_pcr_format(const void *buf, uint32_t bytes, uint32_t from_seq, char *out, size_t cap, uint32_t *next)
{
    const uint8_t *p = buf;
    const uint32_t nx = agx_pcr_valid(p, bytes) ? agx_pcr_next_seq(p) : 0, oldest = nx ? agx_pcr_oldest_seq(p, bytes) : 0, ns = slots_for(bytes);
    size_t used = 0;
    uint32_t seq;

    if (next != NULL)
        *next = from_seq < oldest ? oldest : from_seq;
    if (nx == 0 || cap == 0)
        return 0;
    if (from_seq < oldest)
        from_seq = oldest;
    for (seq = from_seq; seq != nx; seq++) {
        const uint8_t *rec = p + AGX_PCR_HDR + (size_t)(seq % ns) * AGX_PCR_REC;
        uint16_t inst, len;
        uint32_t ms;
        char line[40 + AGX_PCR_TEXT];
        size_t n = 0;

        if (rd32(rec) == seq) {
            memcpy(&inst, rec + 8, 2);
            memcpy(&len, rec + 10, 2);
            ms = rd32(rec + 4);
            if (len > AGX_PCR_TEXT - 1)
                len = AGX_PCR_TEXT - 1;
            n += put_dec(line + n, seq, 6);
            line[n++] = ' ';
            line[n++] = 'i';
            n += put_dec(line + n, inst, 0);
            line[n++] = ' ';
            n += put_dec(line + n, ms / 1000, 0);
            line[n++] = '.';
            n += put_dec(line + n, ms % 1000, 3);
            line[n++] = ' ';
            memcpy(line + n, rec + 16, len);
            n += len;
            line[n++] = '\n';
            if (used + n + 1 > cap)
                break;
            memcpy(out + used, line, n);
            used += n;
        }
        if (next != NULL)
            *next = seq + 1;
    }
    out[used] = 0;
    return used;
}
