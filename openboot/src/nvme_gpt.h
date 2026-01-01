/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef NVME_GPT_H
#define NVME_GPT_H

#include "types.h"
#include "lifeline_gpt.h"

#define GPT_MAX_ENTRIES 128

struct gpt_entry {
    u8 type[16], uniq[16];
    u64 first, last, attr;
    u16 name[36];
};

/* why a header read gave no good header (gpt_hdr.err): the first rule that failed, in the order the reader tests them */
enum gpt_hdr_err { GPT_HE_UNREAD, GPT_HE_OK, GPT_HE_MAGIC, GPT_HE_HSIZE, GPT_HE_CRC, GPT_HE_MYLBA, GPT_HE_GEOM };

struct gpt_hdr {
    u64 my_lba, alt_lba, first_usable, last_usable, entries_lba;
    u32 n_entries, entry_size, entries_crc;
    u8 disk_guid[16];
    /* the header as read, whether or not it was accepted (nvme_derive.c judges them: canonical geometry, revision, header size): valid once err is past
     * GPT_HE_MAGIC (the other fields are filled from the same bytes as soon as the magic matched, before the size, CRC and placement tests) */
    u32 revision, hdr_size;
    u8 err; /* enum gpt_hdr_err */
};

struct gpt_view {
    struct gpt_hdr pri, bak;
    /* match: both arrays byte-equal and the headers agree except my_lba, alt_lba and entries_lba */
    bool pri_hdr_ok, pri_arr_ok, bak_hdr_ok, bak_arr_ok, match;
    u32 lba_bytes; /* the LBA size gpt_read was given */
    u32 n_used;
    struct gpt_entry e[GPT_MAX_ENTRIES]; /* from the primary if ok, else the backup */
};

/* Reads only. lba_bytes is 4096 or 512, nsze is the namespace size in LBAs (Identify NS). buf is scratch of at least 16 KiB +
 * lba_bytes. The backup header is read at pri.alt_lba if the primary header is ok, else at nsze - 1. Returns 0, or -1 on a reader
 * failure, a bad argument or a header whose array exceeds 16 KiB (the array is then not read). */
int gpt_read(ll_gpt_read_fn rd, void *ctx, u32 lba_bytes, u64 nsze, struct gpt_view *v, u8 *buf, u32 buf_len);

#define GPT_RAW_LBAS 11u /* blk 0 PMBR, 1 primary header, 2-5 primary array, 6-9 backup array, 10 backup header; 4096-byte LBAs */
struct gpt_raw {
    u64 bak_arr_lba, bak_hdr_lba;
    u8 blk[GPT_RAW_LBAS][4096];
};

/* Reads the 11 GPT LBAs of the disk v describes (v from gpt_read). 0; -1 reader failure; -2 the disk is not 4096-byte LBAs with
 * two good headers over 128 x 128-byte entries, the primary array at LBA 2, the backup array and header behind LBA 5 and apart. The array CRCs are not checked here. */
int gpt_raw_read(ll_gpt_read_fn rd, void *ctx, const struct gpt_view *v, struct gpt_raw *r);

/* The disk LBA of block i (0..10) of a struct gpt_raw with these backup LBAs. */
static inline u64 gpt_raw_lba(u64 bak_arr_lba, u64 bak_hdr_lba, u32 i)
{
    return i < 6 ? i : i < 10 ? bak_arr_lba + (i - 6) : bak_hdr_lba;
}

/* The block of r that holds disk LBA lba: 0..10, or -1 for an LBA that is not one of the 11. */
int gpt_raw_index(const struct gpt_raw *r, u64 lba);

/* The one hex record of this code: "<tag> lba=<hex> off=<hex4> <64 lowercase hex>", 32 bytes per line, no newline. The length, or -1 if
 * cap is too small. Inline because the debug core prints it (`monitor nvme gpt-hex`) and may link nothing outside dbg/ but headers. */
static inline int gpt_hex_line(char *out, u32 cap, const char *tag, u64 lba, u32 off, const u8 *p32)
{
    static const char hex[] = "0123456789abcdef";
    u32 n = 0;
    char num[16];
    int k = 0;

#define PUT(c)                      \
    do {                            \
        if (n + 1 >= cap)           \
            return -1;              \
        out[n++] = (c);             \
    } while (0)
    while (*tag)
        PUT(*tag++);
    for (const char *s = " lba="; *s; s++)
        PUT(*s);
    do {
        num[k++] = hex[lba & 15];
        lba >>= 4;
    } while (lba);
    while (k)
        PUT(num[--k]);
    for (const char *s = " off="; *s; s++)
        PUT(*s);
    for (int sh = 12; sh >= 0; sh -= 4)
        PUT(hex[(off >> sh) & 15]);
    PUT(' ');
    for (int i = 0; i < 32; i++) {
        PUT(hex[p32[i] >> 4]);
        PUT(hex[p32[i] & 15]);
    }
#undef PUT
    out[n] = 0;
    return (int)n;
}

/* One console line each, no newline; the length, or -1 if cap is too small or entry i is not a used slot. */
int gpt_fmt_summary(const struct gpt_view *v, char *out, u32 cap);
int gpt_fmt_entry(const struct gpt_view *v, u32 i, char *out, u32 cap);

/* The view's source of entries and disk GUID: the primary if its header and array are ok, else the backup. */
const struct gpt_hdr *gpt_src_hdr(const struct gpt_view *v);

/* The GUID g (16 bytes as stored) as text, 36 characters; the length, or -1 if cap is under 37. */
int gpt_fmt_guid(const u8 g[16], char *out, u32 cap);

#endif
