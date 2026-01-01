#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Writes reh_s1_hex.txt and the reh_*.log fixtures of check_reh_report.sh into <outdir>. The lines come from the code the rehearsal
# build runs (wlog_split, wlog_line, wlog_gpt_diff, gpt_hex_line) over the gfx_m5 fixture, in the order med_reh_note prints them, so a
# change of a line format makes check_reh_report.sh fail instead of leaving the fixtures behind.
# Usage: gen_reh_fixtures.sh <outdir>
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
dbg=$here/..
src=$dbg/../../openboot/src
out=${1:?usage: gen_reh_fixtures.sh <outdir>}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

cat > "$tmp/gen.c" <<'EOC'
#include <stdio.h>
#include <string.h>
#include "nvme_med_wlog.h"
#include "gpt_fixture.h"

#define NSZE 0xE8F5C29ull
#define PREFIX "nvme-reh:"

static struct gpt_raw s1, cur;
static struct gpt_view view;
static struct wlog_map map;
static struct wlog_agg tot;
static FILE *f;
static u32 seq, flushes, lines, used, full;

static void put(const char *line)
{
    fprintf(f, "%s\n", line);
    lines++;
}

static void emit_diff(void *ctx, const char *line)
{
    (void)ctx;
    put(line);
}

/* what med_reh_note does for one taken WRITE of n blocks at lba; data is n * 4096 bytes */
static void write_cmd(u64 lba, u32 n, const u8 *data)
{
    struct wlog_piece p[24];
    char line[160], tag[32];
    u32 np = wlog_split(&map, lba, n, p, 24);

    seq++;
    for (u32 b = 0; b < n; b++)
        for (u32 i = 0; i < 4096; i++)
            if (data[b * 4096 + i]) {
                used++;
                break;
            }
    for (u32 i = 0; i < np; i++) {
        wlog_agg_add(&tot, &p[i]);
        if (p[i].cls != WLC_WIN && wlog_line(line, sizeof(line), PREFIX, &p[i], seq) > 0)
            put(line);
        if (p[i].cls > WLC_BGPT_H)
            continue;
        for (u32 b = 0; b < p[i].n; b++) {
            u64 l = p[i].lba + b;
            const u8 *blk = data + (l - lba) * 4096;
            int idx = gpt_raw_index(&s1, l);
            snprintf(tag, sizeof(tag), PREFIX " blk %u", seq);
            for (u32 off = 0; off < 4096; off += 32) {
                gpt_hex_line(line, sizeof(line), tag, l, off, blk + off);
                put(line);
            }
            wlog_gpt_diff(&s1, (u32)idx, blk, PREFIX, emit_diff, NULL);
        }
    }
}

static void write_blk(u32 idx)
{
    write_cmd(gpt_raw_lba(s1.bak_arr_lba, s1.bak_hdr_lba, idx), 1, cur.blk[idx]);
}

static void flush_cmd(void)
{
    char line[64];
    snprintf(line, sizeof(line), PREFIX " flush seq=%u", ++flushes);
    put(line);
}

static void win_writes(void)
{
    static u8 zero[8 * 4096];
    write_cmd(GFX_WIN_FIRST + 0x2000, 8, zero);
    write_cmd(GFX_WIN_FIRST, 1, zero);
}

static void set_attr(u32 slot, u64 attr)
{
    for (u32 base = 2; base <= 6; base += 4)
        memcpy(cur.blk[base + slot / 32] + (slot % 32) * 128 + 48, &attr, 8);
    gfx_recrc(&cur);
}

static void start(const char *dir, const char *name)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "w");
    memcpy(&cur, &s1, sizeof(cur));
    memset(&tot, 0, sizeof(tot));
    seq = flushes = lines = used = full = 0;
    fputs("nowrite-proof: PASS elf=0123456789ab image=ba9876543210\n"
          "nvme: build NO_WRITE=1\n"
          "nvme-med: window first=0xa000100 last=0xe7798ff ok (not enabled: NO_WRITE build)\n"
          "nvme-reh: armed cap=262144 pages (1024 MiB) window=0..0xe8f5c28 ring=4096 KiB\n",
          f);
}

static void finish(void)
{
    fputs("nvme-reh: totals", f);
    for (u32 c = 0; c < WLC_N; c++)
        fprintf(f, " %s=%llu/%u", wlog_class_name((u8)c), (unsigned long long)tot.blocks[c], tot.writes[c]);
    fprintf(f, " flushes=%u used=%u/262144 full=%u dropped=%u lines=%u\n", flushes, used, full, 0u, lines);
    fclose(f);
}

int main(int argc, char **argv)
{
    char line[128], tag[16];
    char path[256];
    u8 blk[4096];
    const char *dir = argv[1];
    u64 attr_rc = 0x8000000000000001ull;
    (void)argc;

    gfx_m5(&s1, &view, true);
    map = (struct wlog_map){&view, &s1, NSZE, GFX_WIN_FIRST, GFX_WIN_LAST, NULL};

    snprintf(path, sizeof(path), "%s/reh_s1_hex.txt", dir);
    f = fopen(path, "w");
    for (u32 i = 0; i < GPT_RAW_LBAS; i++) {
        snprintf(tag, sizeof(tag), "gpt-hex: %u", i);
        for (u32 off = 0; off < 4096; off += 32) {
            gpt_hex_line(line, sizeof(line), tag, gpt_raw_lba(s1.bak_arr_lba, s1.bak_hdr_lba, i), off, s1.blk[i] + off);
            fprintf(f, "%s\n", line);
        }
    }
    fclose(f);

    start(dir, "reh_nogpt.log");
    win_writes();
    flush_cmd();
    finish();

    start(dir, "reh_winattr.log"); /* WinRE attributes, backup copy first, then the primary */
    win_writes();
    set_attr(7, attr_rc);
    write_blk(6);
    write_blk(10);
    write_blk(2);
    write_blk(1);
    flush_cmd();
    finish();

    start(dir, "reh_identical.log"); /* LBA 1-5 rewritten with the bytes they hold */
    write_cmd(1, 5, s1.blk[1]);
    flush_cmd();
    finish();

    start(dir, "reh_pmbr.log");
    cur.blk[0][440] ^= 0xFF;
    write_blk(0);
    finish();

    start(dir, "reh_apple.log"); /* the attributes of an Apple slot, and a block of its partition */
    memset(blk, 0, sizeof(blk));
    write_cmd(0xA0000FF, 1, blk);
    set_attr(1, attr_rc);
    write_blk(6);
    write_blk(10);
    write_blk(2);
    write_blk(1);
    finish();

    start(dir, "reh_flushsplit.log"); /* a FLUSH between the primary and the backup copy */
    set_attr(7, attr_rc);
    write_blk(2);
    write_blk(1);
    flush_cmd();
    write_blk(6);
    write_blk(10);
    finish();

    start(dir, "reh_full.log"); /* the overlay filled up: the command was refused whole */
    win_writes();
    fprintf(f, PREFIX " full lba=0x%llx n=%u\n", GFX_WIN_FIRST + 0x10000, 256u);
    lines++;
    full = 1;
    finish();
    return 0;
}
EOC
cc=${CC:-clang}
"$cc" -std=gnu11 -DDBG_HOST -I"$src" -I"$dbg/../../include" -I"$dbg" -o "$tmp/gen" "$tmp/gen.c" "$src/nvme_med_wlog.c" "$src/nvme_gpt.c" \
    "$src/dbg/dbg_util.c" "$dbg/fake_mem.c" "$dbg/gpt_fixture.c" 2>"$tmp/cc.log" || { cat "$tmp/cc.log" >&2; exit 1; }
mkdir -p "$out"
"$tmp/gen" "$out"
