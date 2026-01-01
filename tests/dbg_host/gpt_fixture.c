// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "gpt_fixture.h"
#include "dbg/dbg_util.h"

#define NSZE 0xE8F5C29ull

static void st32(u8 *p, u32 v) { memcpy(p, &v, 4); }
static void st64(u8 *p, u64 v) { memcpy(p, &v, 8); }

static int hexval(char c)
{
    return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
}

/* "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE": the first three groups are little-endian in the entry */
static void guid(u8 g[16], const char *t)
{
    static const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    int k = 0;
    for (int i = 0; i < 16; i++, k += 2) {
        if (t[k] == '-')
            k++;
        g[order[i]] = (u8)(hexval(t[k]) << 4 | hexval(t[k + 1]));
    }
}

void gfx_entry(u8 e[128], const char *type, const char *uniq, u64 first, u64 last)
{
    memset(e, 0, 128);
    guid(e, type);
    guid(e + 16, uniq);
    st64(e + 32, first);
    st64(e + 40, last);
}

static u8 *slot(struct gpt_raw *r, u32 n)
{
    return (u8 *)r->blk + 2 * 4096 + n * 128; /* blocks 2-5 are one array */
}

static void put(struct gpt_raw *r, u32 n, const char *type, const char *uniq, u64 first, u64 last)
{
    gfx_entry(slot(r, n), type, uniq, first, last);
}

static void header(u8 *h, u64 my, u64 alt, u64 arr_lba)
{
    memcpy(h, "EFI PART", 8);
    st32(h + 8, 0x00010000);
    st32(h + 12, 92);
    st64(h + 24, my);
    st64(h + 32, alt);
    st64(h + 40, 6);
    st64(h + 48, 0xE8F5C23);
    memset(h + 56, 0x77, 16);
    st64(h + 72, arr_lba);
    st32(h + 80, 128);
    st32(h + 84, 128);
}

static void seal(struct gpt_raw *r, u32 hdr_blk, u32 arr_blk)
{
    u8 *h = r->blk[hdr_blk];
    st32(h + 88, dbg_crc32(0, r->blk[arr_blk], 4 * 4096));
    st32(h + 16, 0);
    st32(h + 16, dbg_crc32(0, h, 92));
}

void gfx_recrc(struct gpt_raw *r)
{
    seal(r, 1, 2);
    seal(r, 10, 6);
}

int gfx_rd(void *ctx, u64 off, void *buf, size_t n)
{
    struct gpt_raw *r = ctx;
    for (size_t done = 0; done < n;) {
        u64 pos = off + done;
        int b = gpt_raw_index(r, pos / 4096);
        size_t chunk = 4096 - pos % 4096;
        if (b < 0)
            return -1;
        if (chunk > n - done)
            chunk = n - done;
        memcpy((u8 *)buf + done, r->blk[b] + pos % 4096, chunk);
        done += chunk;
    }
    return 0;
}

void gfx_m5(struct gpt_raw *r, struct gpt_view *v, bool with_windows)
{
    static const char apple_isc[] = "69646961-6700-11AA-AA11-00306543ECAC";
    static const char apple_apfs[] = "7C3457EF-0000-11AA-AA11-00306543ECAC";
    static const char apple_rec[] = "52637672-7900-11AA-AA11-00306543ECAC";
    memset(r, 0, sizeof(*r));
    r->bak_arr_lba = 0xE8F5C24;
    r->bak_hdr_lba = 0xE8F5C28;
    r->blk[0][446 + 4] = 0xEE; /* protective MBR: one 0xEE partition from LBA 1 to the end */
    st32(r->blk[0] + 446 + 8, 1);
    st32(r->blk[0] + 446 + 12, 0xFFFFFFFF);
    r->blk[0][510] = 0x55;
    r->blk[0][511] = 0xAA;
    put(r, 0, apple_isc, "00000000-0000-0000-0000-0000000000a0", 0x6, 0x22605);
    put(r, 1, apple_apfs, "00000000-0000-0000-0000-0000000000a1", 0x22606, 0xA0000FF);
    put(r, 2, GFX_BASIC, "66157636-63d3-40c0-b613-7d47908757f2", 0xE779900, 0xE788BFF);
    put(r, 3, apple_rec, "00000000-0000-0000-0000-0000000000a3", 0xE7B5C2F, 0xE8F5C23);
    if (with_windows) {
        put(r, 4, GFX_ESP, "00000000-0000-0000-0000-0000000000b4", 0xA000100, 0xA0200FF);
        put(r, 5, GFX_MSR, "00000000-0000-0000-0000-0000000000b5", 0xA020100, 0xA0210FF);
        put(r, 6, GFX_BASIC, "00000000-0000-0000-0000-0000000000b6", 0xA021100, 0xE7398FF);
        put(r, 7, GFX_WINRE, "00000000-0000-0000-0000-0000000000b7", 0xE739900, 0xE7798FF);
    }
    memcpy(r->blk[6], r->blk[2], 4 * 4096);
    header(r->blk[1], 1, r->bak_hdr_lba, 2);
    header(r->blk[10], r->bak_hdr_lba, 1, r->bak_arr_lba);
    gfx_recrc(r);
    u8 scratch[16384 + 4096];
    gpt_read(gfx_rd, r, 4096, NSZE, v, scratch, sizeof(scratch));
}
