/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nvme_gpt.h"
#include "string.h"
#include "dbg/dbg_util.h"

#define GPT_ARRAY_MAX (GPT_MAX_ENTRIES * 128)

static u32 ld32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 ld64(const u8 *p)
{
    return (u64)ld32(p) | ((u64)ld32(p + 4) << 32);
}

/* Reads LBA lba into lbuf (lba_bytes long) and checks it as a header at that LBA. 0 = read, *ok says whether it is a good
 * header (array inside the disk, behind LBA 1, n_entries > 0); -1 = reader failure or an array above 16 KiB behind a good header CRC. */
static int hdr_read(ll_gpt_read_fn rd, void *ctx, u32 lba_bytes, u64 nsze, u64 lba, u8 *lbuf, struct gpt_hdr *h, bool *ok)
{
    *ok = false;
    h->err = GPT_HE_UNREAD;
    if (rd(ctx, lba * lba_bytes, lbuf, lba_bytes))
        return -1;
    if (memcmp(lbuf, "EFI PART", 8)) {
        h->err = GPT_HE_MAGIC;
        return 0;
    }
    /* the raw fields first: the derive rules read what a refused header said */
    h->revision = ld32(lbuf + 8);
    h->hdr_size = ld32(lbuf + 12);
    h->my_lba = ld64(lbuf + 24);
    h->alt_lba = ld64(lbuf + 32);
    h->first_usable = ld64(lbuf + 40);
    h->last_usable = ld64(lbuf + 48);
    memcpy(h->disk_guid, lbuf + 56, 16);
    h->entries_lba = ld64(lbuf + 72);
    h->n_entries = ld32(lbuf + 80);
    h->entry_size = ld32(lbuf + 84);
    h->entries_crc = ld32(lbuf + 88);
    u32 hsize = h->hdr_size;
    if (hsize < 92 || hsize > lba_bytes) {
        h->err = GPT_HE_HSIZE;
        return 0;
    }
    u32 crc = ld32(lbuf + 16);
    memset(lbuf + 16, 0, 4);
    if (dbg_crc32(0, lbuf, hsize) != crc) {
        h->err = GPT_HE_CRC;
        return 0;
    }
    if (h->my_lba != lba) {
        h->err = GPT_HE_MYLBA;
        return 0;
    }
    h->err = GPT_HE_GEOM;
    if (h->entry_size < 128 || h->entry_size > GPT_ARRAY_MAX || (h->entry_size & 7))
        return 0;
    if ((u64)h->n_entries * h->entry_size > GPT_ARRAY_MAX)
        return -1;
    if (!h->n_entries)
        return 0;
    /* the array must lie inside the disk and behind the header: no wrap in entries_lba * lba_bytes, no read past nsze */
    u64 arr_lbas = ((u64)h->n_entries * h->entry_size + lba_bytes - 1) / lba_bytes;
    if (h->entries_lba < 2 || h->entries_lba > nsze || arr_lbas > nsze - h->entries_lba)
        return 0;
    h->err = GPT_HE_OK;
    *ok = true;
    return 0;
}

static bool hdr_agree(const struct gpt_hdr *a, const struct gpt_hdr *b)
{
    return a->first_usable == b->first_usable && a->last_usable == b->last_usable && a->n_entries == b->n_entries &&
           a->entry_size == b->entry_size && a->entries_crc == b->entries_crc && !memcmp(a->disk_guid, b->disk_guid, 16);
}

static void parse_array(struct gpt_view *v, const struct gpt_hdr *h, const u8 *arr)
{
    u32 n = h->n_entries < GPT_MAX_ENTRIES ? h->n_entries : GPT_MAX_ENTRIES;
    v->n_used = 0;
    for (u32 i = 0; i < n; i++) {
        const u8 *p = arr + (u64)i * h->entry_size;
        struct gpt_entry *e = &v->e[i];
        memcpy(e->type, p, 16);
        memcpy(e->uniq, p + 16, 16);
        e->first = ld64(p + 32);
        e->last = ld64(p + 40);
        e->attr = ld64(p + 48);
        memcpy(e->name, p + 56, sizeof(e->name));
        for (int k = 0; k < 16; k++) {
            if (e->type[k]) {
                v->n_used++;
                break;
            }
        }
    }
}

int gpt_read(ll_gpt_read_fn rd, void *ctx, u32 lba_bytes, u64 nsze, struct gpt_view *v, u8 *buf, u32 buf_len)
{
    if ((lba_bytes != 4096 && lba_bytes != 512) || buf_len < GPT_ARRAY_MAX + lba_bytes || nsze < 3)
        return -1;
    u8 *lbuf = buf + GPT_ARRAY_MAX; /* one LBA of scratch behind the array buffer */
    memset(v, 0, sizeof(*v));
    v->lba_bytes = lba_bytes;

    if (hdr_read(rd, ctx, lba_bytes, nsze, 1, lbuf, &v->pri, &v->pri_hdr_ok))
        return -1;
    u32 pri_len = v->pri.n_entries * v->pri.entry_size;
    if (v->pri_hdr_ok) {
        if (rd(ctx, v->pri.entries_lba * lba_bytes, buf, pri_len))
            return -1;
        v->pri_arr_ok = dbg_crc32(0, buf, pri_len) == v->pri.entries_crc;
    }

    u64 bak_lba = v->pri_hdr_ok ? v->pri.alt_lba : nsze - 1;
    if (bak_lba < nsze && bak_lba != 1) {
        if (hdr_read(rd, ctx, lba_bytes, nsze, bak_lba, lbuf, &v->bak, &v->bak_hdr_ok))
            return -1;
    }
    /* the backup array goes through the one-LBA scratch; it is compared with the primary array in buf, or, without a good primary
     * array, becomes the array in buf */
    bool same = v->pri_arr_ok;
    if (v->bak_hdr_ok) {
        u32 len = v->bak.n_entries * v->bak.entry_size;
        u32 crc = 0;
        same = same && len == pri_len;
        for (u32 off = 0; off < len; off += lba_bytes) {
            u32 n = len - off < lba_bytes ? len - off : lba_bytes;
            if (rd(ctx, v->bak.entries_lba * lba_bytes + off, lbuf, n))
                return -1;
            crc = dbg_crc32(crc, lbuf, n);
            if (v->pri_arr_ok)
                same = same && !memcmp(buf + off, lbuf, n);
            else
                memcpy(buf + off, lbuf, n);
        }
        v->bak_arr_ok = crc == v->bak.entries_crc;
    }

    v->match = v->pri_hdr_ok && v->pri_arr_ok && v->bak_hdr_ok && v->bak_arr_ok && same && hdr_agree(&v->pri, &v->bak);
    if (v->pri_hdr_ok && v->pri_arr_ok)
        parse_array(v, &v->pri, buf);
    else if (v->bak_hdr_ok && v->bak_arr_ok)
        parse_array(v, &v->bak, buf);
    return 0;
}

int gpt_raw_read(ll_gpt_read_fn rd, void *ctx, const struct gpt_view *v, struct gpt_raw *r)
{
    if (v->lba_bytes != 4096 || !v->pri_hdr_ok || !v->bak_hdr_ok || v->pri.entries_lba != 2 || v->pri.n_entries != GPT_MAX_ENTRIES ||
        v->pri.entry_size != 128 || v->bak.n_entries != GPT_MAX_ENTRIES || v->bak.entry_size != 128)
        return -2;
    /* the 4 backup array LBAs and the backup header must not collide with LBAs 0-5 or each other, or gpt_raw_index is ambiguous */
    if (v->bak.entries_lba < 6 || v->bak.entries_lba + 4 > v->bak.my_lba)
        return -2;
    r->bak_arr_lba = v->bak.entries_lba;
    r->bak_hdr_lba = v->bak.my_lba;
    for (u32 i = 0; i < GPT_RAW_LBAS; i++) {
        if (rd(ctx, gpt_raw_lba(r->bak_arr_lba, r->bak_hdr_lba, i) * 4096, r->blk[i], 4096))
            return -1;
    }
    return 0;
}

int gpt_raw_index(const struct gpt_raw *r, u64 lba)
{
    for (u32 i = 0; i < GPT_RAW_LBAS; i++) {
        if (gpt_raw_lba(r->bak_arr_lba, r->bak_hdr_lba, i) == lba)
            return (int)i;
    }
    return -1;
}

/* the view's source of entries: the primary if its header and array are ok, else the backup */
const struct gpt_hdr *gpt_src_hdr(const struct gpt_view *v)
{
    return v->pri_hdr_ok && v->pri_arr_ok ? &v->pri : &v->bak;
}

struct fmt {
    char *out;
    u32 cap, len;
    bool over;
};

static void put_c(struct fmt *f, char c)
{
    if (f->len + 1 < f->cap)
        f->out[f->len] = c;
    else
        f->over = true;
    f->len++;
}

static void put_s(struct fmt *f, const char *s)
{
    while (*s)
        put_c(f, *s++);
}

static void put_hex(struct fmt *f, u64 x)
{
    char t[16];
    int n = 0;
    do {
        t[n++] = "0123456789abcdef"[x & 15];
        x >>= 4;
    } while (x);
    while (n)
        put_c(f, t[--n]);
}

static void put_dec(struct fmt *f, u32 x)
{
    char t[10];
    int n = 0;
    do {
        t[n++] = (char)('0' + x % 10);
        x /= 10;
    } while (x);
    while (n)
        put_c(f, t[--n]);
}

static void put_byte(struct fmt *f, u8 b)
{
    put_c(f, "0123456789abcdef"[b >> 4]);
    put_c(f, "0123456789abcdef"[b & 15]);
}

/* the usual text form: the first three groups are little-endian in the entry */
static void put_guid(struct fmt *f, const u8 g[16])
{
    static const u8 order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            put_c(f, '-');
        put_byte(f, g[order[i]]);
    }
}

static int fmt_end(struct fmt *f)
{
    if (f->over)
        return -1;
    f->out[f->len] = 0;
    return (int)f->len;
}

int gpt_fmt_summary(const struct gpt_view *v, char *out, u32 cap)
{
    struct fmt f = {out, cap, 0, cap == 0};
    const struct gpt_hdr *h = gpt_src_hdr(v);
    put_s(&f, "gpt: primary crc=");
    put_s(&f, v->pri_hdr_ok && v->pri_arr_ok ? "ok" : "bad");
    put_s(&f, " backup crc=");
    put_s(&f, v->bak_hdr_ok && v->bak_arr_ok ? "ok" : "bad");
    put_s(&f, " match=");
    put_c(&f, v->match ? '1' : '0');
    put_s(&f, " alt=");
    put_hex(&f, h->alt_lba);
    put_s(&f, " last_usable=");
    put_hex(&f, h->last_usable);
    put_s(&f, " entries=");
    put_dec(&f, v->n_used);
    return fmt_end(&f);
}

int gpt_fmt_entry(const struct gpt_view *v, u32 i, char *out, u32 cap)
{
    struct fmt f = {out, cap, 0, cap == 0};
    const struct gpt_hdr *h = gpt_src_hdr(v);
    if (i >= h->n_entries || i >= GPT_MAX_ENTRIES)
        return -1;
    const struct gpt_entry *e = &v->e[i];
    u8 any = 0;
    for (int k = 0; k < 16; k++)
        any |= e->type[k];
    if (!any)
        return -1;
    put_s(&f, "gpt: part ");
    put_dec(&f, i);
    put_s(&f, " first=0x");
    put_hex(&f, e->first);
    put_s(&f, " last=0x");
    put_hex(&f, e->last);
    put_s(&f, " type=");
    put_guid(&f, e->type);
    put_s(&f, " uniq=");
    put_guid(&f, e->uniq);
    put_s(&f, " name=");
    for (int k = 0; k < 36 && e->name[k]; k++)
        put_c(&f, e->name[k] >= 0x20 && e->name[k] < 0x7f ? (char)e->name[k] : '?');
    return fmt_end(&f);
}

int gpt_fmt_guid(const u8 g[16], char *out, u32 cap)
{
    struct fmt f = {out, cap, 0, cap == 0};
    put_guid(&f, g);
    return fmt_end(&f);
}
