// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The C side of tools/slot/fuzz_derive.py: reads cases on stdin, prints one line each on stdout.
 *
 * Case (little endian): u64 nsze; u32 lba_bytes, nn, nsid; nguid[16]; eui64[8]; vgid[16]; then five sparse blobs: the slot region, the primary
 * header LBA, the primary array, the backup header LBA, the backup array. A sparse blob is u32 total_len, u32 n, n x (u32 block, 64 bytes).
 * The slot goes through obslot_parse, the GPT through gpt_read over a reader that serves exactly those blobs (zeros for any other LBA), then derive_window.
 * Line: "window <first> <last> log <first|none> <last|none> esp <hex|none>", "refused <reason>", or "readerr". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvme_derive.h"

#define BLK 64u

static int rd_exact(void *p, size_t n)
{
    return fread(p, 1, n, stdin) == n;
}

static u32 le32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* returns a calloc'd zero buffer of the blob's total length with the blocks filled in */
static u8 *rd_sparse(u32 *len_out, u32 max)
{
    u8 h[8], b[4 + BLK];
    if (!rd_exact(h, 8))
        exit(2);
    u32 len = le32(h), n = le32(h + 4);
    if (len > max)
        exit(3);
    u8 *buf = calloc(1, len ? len : 1);
    for (u32 i = 0; i < n; i++) {
        if (!rd_exact(b, sizeof(b)))
            exit(2);
        u64 off = (u64)le32(b) * BLK;
        if (off + BLK > len)
            exit(3);
        memcpy(buf + off, b + 4, BLK);
    }
    *len_out = len;
    return buf;
}

struct disk {
    u64 nsze;
    const u8 *pri_hdr, *pri_arr, *bak_hdr, *bak_arr;
    u32 pri_hdr_len, pri_arr_len, bak_hdr_len, bak_arr_len;
};

static void serve(const u8 *src, u32 srclen, u64 src_off, u8 *dst, u64 off_in_dst, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        u64 at = src_off + i;
        dst[i] = at < srclen ? src[at] : 0;
    }
    (void)off_in_dst;
}

/* a 4096-byte-LBA disk: LBA 1 primary header, 2..5 primary array, nsze-5..nsze-2 backup array, nsze-1 backup header; everything else is zero */
static int rd(void *ctx, u64 off, void *buf, size_t n)
{
    const struct disk *d = ctx;
    u8 *out = buf;
    for (size_t done = 0; done < n;) {
        u64 pos = off + done, lba = pos / 4096, in = pos % 4096;
        size_t chunk = 4096 - in < n - done ? 4096 - in : n - done;
        memset(out + done, 0, chunk);
        if (lba == 1)
            serve(d->pri_hdr, d->pri_hdr_len, in, out + done, 0, chunk);
        else if (lba >= 2 && lba < 6)
            serve(d->pri_arr, d->pri_arr_len, (lba - 2) * 4096 + in, out + done, 0, chunk);
        if (d->nsze >= 6 && lba == d->nsze - 1)
            serve(d->bak_hdr, d->bak_hdr_len, in, out + done, 0, chunk);
        else if (d->nsze >= 6 && lba >= d->nsze - 5 && lba < d->nsze - 1)
            serve(d->bak_arr, d->bak_arr_len, (lba - (d->nsze - 5)) * 4096 + in, out + done, 0, chunk);
        done += chunk;
    }
    return 0;
}

static void hex(const u8 *p, int n)
{
    for (int i = 0; i < n; i++)
        printf("%02x", p[i]);
}

int main(void)
{
    static u8 scratch[16384 + 4096];
    static struct gpt_view v;
    static struct obslot_view sv;
    u8 hdr[8 + 12 + 16 + 8 + 16];

    setvbuf(stdout, NULL, _IOLBF, 0);
    while (fread(hdr, 1, sizeof(hdr), stdin) == sizeof(hdr)) {
        struct nvme_geom g = {0};
        struct disk d = {0};
        u8 vgid[16];
        u32 slot_len;
        u8 *slot = rd_sparse(&slot_len, 0x100000);

        for (int i = 0; i < 8; i++)
            g.nsze |= (u64)hdr[i] << (8 * i);
        g.lba_bytes = le32(hdr + 8);
        g.nn = le32(hdr + 12);
        g.nsid = le32(hdr + 16);
        memcpy(g.nguid, hdr + 20, 16);
        memcpy(g.eui64, hdr + 36, 8);
        memcpy(vgid, hdr + 44, 16);
        d.nsze = g.nsze;
        u8 *ph = rd_sparse(&d.pri_hdr_len, 1 << 16), *pa = rd_sparse(&d.pri_arr_len, 1 << 16);
        u8 *bh = rd_sparse(&d.bak_hdr_len, 1 << 16), *ba = rd_sparse(&d.bak_arr_len, 1 << 16);
        d.pri_hdr = ph;
        d.pri_arr = pa;
        d.bak_hdr = bh;
        d.bak_arr = ba;

        const char *why = "";
        struct med_window w, w2;
        u8 esp[16];
        enum obslot_rc rc = obslot_parse(slot, slot_len, &sv);
        if (rc != OBSLOT_OK) {
            /* the parser's refusal is the case's verdict; empty is the derive reason slot-empty */
            printf("refused %s\n", rc == OBSLOT_EMPTY ? "slot-empty" : obslot_rc_name(rc));
        } else if (gpt_read(rd, &d, g.lba_bytes, g.nsze, &v, scratch, sizeof(scratch)) != 0) {
            printf("readerr\n");
        } else if (derive_window(&sv, &v, &g, vgid, &w, &w2, esp, &why) != 0) {
            printf("refused %s\n", why);
        } else {
            printf("window %llu %llu log ", (unsigned long long)w.first, (unsigned long long)w.last);
            if (w2.enabled)
                printf("%llu %llu", (unsigned long long)w2.first, (unsigned long long)w2.last);
            else
                printf("none none");
            printf(" esp ");
            static const u8 z[16];
            if (memcmp(esp, z, 16))
                hex(esp, 16);
            else
                printf("none");
            printf("\n");
        }
        free(slot);
        free(ph);
        free(pa);
        free(bh);
        free(ba);
    }
    return 0;
}
