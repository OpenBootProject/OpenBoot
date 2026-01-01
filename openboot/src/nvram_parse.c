/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nvram_parse.h"

/*
 * v3 bank (K50): header 24 bytes little endian: "3VVN"@0, size@4, generation@8, state@12, flags@13,
 * version@14 (1), system_size@16, common_size@20. Then the records, each a 36 byte header, the
 * name with its NUL, the value: magic 0x55AA@0, state@2, name_size@8 (key length + 1),
 * data_size@12, GUID@16, CRC32 of the value@32.
 *
 * ASSUMED (K50 is silent, see docs/boot-macos.md questions): records follow each other with no
 * padding; the CRC is the IEEE CRC-32 (zlib); a record GUID is told by its first four bytes, in
 * text order or as a little endian first field; an unknown state byte is neither present nor
 * deleted.
 *
 * CHRP bank (K50): 16 byte header sig@0, cksum@1, size@2 (u16, 16 byte units), name@4 ("nvram"),
 * Adler32@16 over bytes 20..size, generation@20, then the "common" and "system" sections, each a
 * 16 byte header of the same shape followed by key=value NUL strings.
 * ASSUMED: the Adler32 is stored little endian; the sections start at a 16 byte aligned offset >= 16
 * (they are found by name, so 24 or 32 both work); an empty string ends a section's list.
 */

#define V3_HDR      24
#define V3_REC_HDR  36
#define V3_REC_MAGIC 0x55AA

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool same(const uint8_t *a, const char *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] != (uint8_t)b[i])
            return false;
    }
    return true;
}

/* A 12 byte CHRP name field holding exactly name, NUL padded. */
static bool chrp_name_is(const uint8_t *f, const char *name)
{
    uint32_t i = 0;

    for (; name[i]; i++) {
        if (f[i] != (uint8_t)name[i])
            return false;
    }
    for (; i < 12; i++) {
        if (f[i])
            return false;
    }
    return true;
}

uint32_t nvram_crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;

    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (unsigned bit = 0; bit < 8; bit++)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}

uint32_t nvram_adler32(const uint8_t *p, size_t n)
{
    uint32_t a = 1, b = 0;

    for (size_t i = 0; i < n; i++) {
        a = (a + p[i]) % 65521;
        b = (b + a) % 65521;
    }
    return b << 16 | a;
}

void nvram_bank_probe(const uint8_t *hdr, uint32_t bank_size, struct nvram_bank *out)
{
    *out = (struct nvram_bank){0};
    if (same(hdr, "3VVN", 4)) {
        out->fmt = NVRAM_FMT_V3;
        out->size = le32(hdr + 4);
        out->generation = le32(hdr + 8);
        out->state = hdr[12];
        out->valid = hdr[14] == 1 && out->size >= V3_HDR && out->size <= bank_size;
    } else if (chrp_name_is(hdr + 4, "nvram")) {
        out->fmt = NVRAM_FMT_CHRP;
        out->size = (uint32_t)le16(hdr + 2) * 16;
        out->generation = le32(hdr + 20);
        out->valid = out->size >= 32 && out->size <= bank_size;
    }
}

int nvram_pick_active(const struct nvram_bank *banks, uint32_t count)
{
    int best = -1;

    for (uint32_t i = 0; i < count; i++) {
        if (banks[i].valid && (best < 0 || banks[i].generation > banks[best].generation))
            best = (int)i;
    }
    return best;
}

int nvram_iter_init(struct nvram_iter *it, const uint8_t *buf, uint32_t len)
{
    struct nvram_bank b;

    *it = (struct nvram_iter){.buf = buf, .len = len};
    if (len < NVRAM_PROBE_BYTES)
        return -1;
    nvram_bank_probe(buf, len, &b);
    if (!b.valid)
        return -1;
    it->fmt = b.fmt;
    it->end = b.size;
    if (b.fmt == NVRAM_FMT_V3) {
        it->off = V3_HDR;
    } else {
        it->off = it->sec_end = it->next_sec = 16;
    }
    return 0;
}

static uint8_t v3_part(const uint8_t *g)
{
    static const uint8_t sys[2][4] = {{0x40, 0xA0, 0xDD, 0xD2}, {0xD2, 0xDD, 0xA0, 0x40}};
    static const uint8_t com[2][4] = {{0x7C, 0x43, 0x61, 0x10}, {0x10, 0x61, 0x43, 0x7C}};

    for (int i = 0; i < 2; i++) {
        if (g[0] == sys[i][0] && g[1] == sys[i][1] && g[2] == sys[i][2] && g[3] == sys[i][3])
            return NVRAM_PART_SYSTEM;
        if (g[0] == com[i][0] && g[1] == com[i][1] && g[2] == com[i][2] && g[3] == com[i][3])
            return NVRAM_PART_COMMON;
    }
    return NVRAM_PART_UNKNOWN;
}

static int v3_next(struct nvram_iter *it, struct nvram_rec *r)
{
    const uint8_t *p = it->buf + it->off;
    uint32_t avail = it->end - it->off, name_size, data_size;
    uint16_t magic;

    if (avail < 2)
        return 0;
    magic = le16(p);
    if (magic == 0xFFFF || magic == 0x0000)
        return 0; /* erased space, the records end here */
    if (magic != V3_REC_MAGIC || avail < V3_REC_HDR)
        goto bad;
    name_size = le32(p + 8);
    data_size = le32(p + 12);
    if (!name_size || (uint64_t)V3_REC_HDR + name_size + data_size > avail)
        goto bad;

    r->off = it->off;
    r->state = p[2];
    r->part = v3_part(p + 16);
    r->name = p + V3_REC_HDR;
    r->name_len = name_size;
    while (r->name_len && !r->name[r->name_len - 1])
        r->name_len--; /* name_size counts the NUL */
    r->data = p + V3_REC_HDR + name_size;
    r->data_len = data_size;
    r->has_crc = !it->skip_crc;
    r->crc_ok = r->has_crc && nvram_crc32(r->data, data_size) == le32(p + 32);
    it->off += V3_REC_HDR + name_size + data_size;
    return 1;
bad:
    it->bad_off = it->off;
    it->off = it->end;
    return -1;
}

static int chrp_next(struct nvram_iter *it, struct nvram_rec *r)
{
    for (;;) {
        if (it->off >= it->sec_end) {
            uint32_t p = it->next_sec;

            for (; p + 16 <= it->end; p += 16) {
                if (chrp_name_is(it->buf + p + 4, "common") || chrp_name_is(it->buf + p + 4, "system"))
                    break;
            }
            if (p + 16 > it->end) {
                it->off = it->sec_end = it->end;
                return 0;
            }
            uint32_t len = (uint32_t)le16(it->buf + p + 2) * 16;

            if (len < 16 || len > it->end - p) {
                it->bad_off = p;
                it->off = it->sec_end = it->end;
                it->next_sec = it->end;
                return -1;
            }
            it->sec_part = it->buf[p + 4] == 'c' ? NVRAM_PART_COMMON : NVRAM_PART_SYSTEM;
            it->off = p + 16;
            it->sec_end = it->next_sec = p + len;
            continue;
        }
        if (!it->buf[it->off]) { /* the empty string ends the list */
            it->off = it->sec_end;
            continue;
        }
        uint32_t s = it->off, e = s, eq;

        while (e < it->sec_end && it->buf[e])
            e++;
        if (e >= it->sec_end) { /* no NUL before the section ends */
            it->bad_off = s;
            it->off = it->sec_end;
            return -1;
        }
        for (eq = s; eq < e && it->buf[eq] != '='; eq++)
            ;
        r->off = s;
        r->state = NVRAM_REC_PRESENT;
        r->part = it->sec_part;
        r->name = it->buf + s;
        r->name_len = eq - s;
        r->data = it->buf + (eq < e ? eq + 1 : e);
        r->data_len = e - (eq < e ? eq + 1 : e);
        r->has_crc = r->crc_ok = false;
        it->off = e + 1;
        return 1;
    }
}

int nvram_iter_next(struct nvram_iter *it, struct nvram_rec *r)
{
    if (it->fmt == NVRAM_FMT_V3)
        return v3_next(it, r);
    if (it->fmt == NVRAM_FMT_CHRP)
        return chrp_next(it, r);
    return 0;
}

void nvram_summarize(const uint8_t *buf, uint32_t len, struct nvram_sum *s)
{
    struct nvram_iter it;
    struct nvram_rec r;
    int rc;

    *s = (struct nvram_sum){0};
    if (nvram_iter_init(&it, buf, len)) {
        s->err = -1;
        return;
    }
    if (it.fmt == NVRAM_FMT_CHRP) {
        /* the Adler32 covers bytes 20 to the end of the store */
        s->adler_bad = it.end > len || nvram_adler32(buf + 20, it.end - 20) != le32(buf + 16);
    }
    while ((rc = nvram_iter_next(&it, &r)) > 0) {
        s->total++;
        if (r.state == NVRAM_REC_PRESENT)
            s->present++;
        else if (r.state == NVRAM_REC_DELETED)
            s->deleted++;
        else if (r.state == NVRAM_REC_TRANSIT)
            s->transit++;
        if (r.state == 0x7E)
            s->st7e++;
        else if (r.state == 0x7C)
            s->st7c++;
        else if (r.state != NVRAM_REC_PRESENT)
            s->st_other++;
        if (r.has_crc && !r.crc_ok && r.state == NVRAM_REC_PRESENT)
            s->crc_bad++;
    }
    if (rc < 0) {
        s->err = rc;
        s->err_off = it.bad_off;
    }
}

bool nvram_lookup(const uint8_t *buf, uint32_t len, const char *name, struct nvram_rec *r)
{
    struct nvram_iter it;
    struct nvram_rec cur;
    uint32_t n = 0;
    bool found = false;

    while (name[n])
        n++;
    if (nvram_iter_init(&it, buf, len))
        return false;
    while (nvram_iter_next(&it, &cur) > 0) {
        if (cur.state == NVRAM_REC_PRESENT && cur.name_len == n && same(cur.name, name, n)) {
            *r = cur;
            found = true;
        }
    }
    return found;
}

#define VALUE_HEX_BYTES 16

static size_t dots(char *out, size_t o, size_t room)
{
    for (int i = 0; i < 3 && o < room; i++)
        out[o++] = '.';
    return o;
}

void nvram_value_text(const struct nvram_rec *r, char *out, size_t size)
{
    static const char hexd[] = "0123456789abcdef";
    uint32_t n = r->data_len, i;
    bool text = true;
    size_t o = 0, room;

    if (!size)
        return;
    room = size - 1;
    while (n && !r->data[n - 1])
        n--;
    for (i = 0; i < n; i++)
        text = text && r->data[i] >= 0x20 && r->data[i] < 0x7F;
    if (text) {
        size_t keep = n <= room ? n : room > 3 ? room - 3 : 0;

        for (i = 0; i < keep; i++)
            out[o++] = (char)r->data[i];
        if (keep < n)
            o = dots(out, o, room);
    } else {
        for (const char *p = "hex:"; *p && o < room; p++)
            out[o++] = *p;
        for (i = 0; i < n && i < VALUE_HEX_BYTES && o + 2 <= room; i++) {
            out[o++] = hexd[r->data[i] >> 4];
            out[o++] = hexd[r->data[i] & 15];
        }
        if (i < n)
            o = dots(out, o, room);
    }
    out[o] = 0;
}
