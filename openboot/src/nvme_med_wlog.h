/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef NVME_MED_WLOG_H
#define NVME_MED_WLOG_H

#include "types.h"
#include "nvme_gpt.h"

/* Pure: no MMIO, no globals, no print. The rehearsal and the write build share it; the prefix is "nvme-reh:" or "nvme-wr:". */

enum wlog_class { WLC_PMBR, WLC_PGPT_H, WLC_PGPT_E, WLC_BGPT_E, WLC_BGPT_H, WLC_WIN, WLC_WIN_GAP, WLC_APPLE, WLC_OBLLLOG, WLC_FREE, WLC_N };

struct wlog_map {
    const struct gpt_view *v;
    const struct gpt_raw *raw;
    u64 nsze, win_first, win_last;
    const u8 *obl_uniq; /* 16 bytes, or NULL */
};

struct wlog_piece {
    u64 lba;
    u32 n;
    u8 cls;
    u8 slot; /* slot for WIN and APPLE, else 0xFF */
};

/* Splits the write of n blocks at lba into runs of one class, in LBA order, adjacent runs of the same class and slot joined.
 * A GPT LBA is classified by gpt_raw_index; any other by the first used entry that contains it (OBLLLOG if its uniq is obl_uniq, WIN
 * if the entry lies wholly inside the window, else APPLE); else WIN-GAP inside the window; else FREE. Returns the piece count, or
 * cap + 1 if more than cap were needed. */
u32 wlog_split(const struct wlog_map *m, u64 lba, u32 n, struct wlog_piece *out, u32 cap);

/* PMBR PGPT-H PGPT-E BGPT-E BGPT-H WIN WIN-GAP APPLE OBLLLOG FREE */
const char *wlog_class_name(u8 cls);

/* "<prefix> w lba=0x<hex> n=<n> class=<C>[:<slot>] seq=<n>"; the length, or -1 if cap is too small. */
int wlog_line(char *out, u32 cap, const char *prefix, const struct wlog_piece *p, u32 seq);

/* Compares block idx (0..10, as in struct gpt_raw) of ref with the new 4096-byte block blk and emits one line per difference:
 *   <prefix> gpt slot <n> field <type|uniq|first|last|attr|name> <old>-><new>
 *   <prefix> gpt hdr <pri|bak> field <sig|rev|size|my|alt|first|last|disk|entries|count|esize|crc|acrc> <old>-><new>
 *   <prefix> gpt hdr <pri|bak> field tail nonzero=<old>-><new>      (bytes 512-4095 of the header block; shown when they differ;
 *                                                                    bytes 20-23 and 92-511 are not diffed, as in the policy)
 *   <prefix> gpt pmbr changed bytes=<n> first=<offset>               (decimal)
 * GUIDs are lowercase text, LBAs and the other numbers 0x<hex>, names ASCII with ? for anything else. Returns the line count. */
u32 wlog_gpt_diff(const struct gpt_raw *ref, u32 idx, const u8 *blk, const char *prefix, void (*emit)(void *ctx, const char *line), void *ctx);

/* One 2 s window: written blocks and writes per class, the per-write lines let through, and the lines dropped (never reset). */
struct wlog_agg {
    u64 blocks[WLC_N];
    u32 writes[WLC_N];
    u64 last_us; /* start of the window */
    u32 lines_window, dropped;
};

void wlog_agg_add(struct wlog_agg *a, const struct wlog_piece *p);

/* 2,000,000 us since last_us; false if now_us is before last_us. */
bool wlog_agg_due(const struct wlog_agg *a, u64 now_us);

/* No write was counted in this window (an aggregate of nothing but zeros is not worth a console line). */
bool wlog_agg_idle(const struct wlog_agg *a);

/* "<prefix> agg <C>=<blocks>/<writes> ... dropped=<n>", every class in enum order; the length, or -1 if cap is too small. */
int wlog_agg_line(char *out, u32 cap, const char *prefix, const struct wlog_agg *a);

/* Starts the next window: clears blocks and writes, last_us = now, lines_window = 0. The caller emits the aggregate, then rolls, whenever
 * wlog_agg_due, whether or not any per-write line was asked for; a window that is wlog_agg_idle has no line to emit. dropped is never reset. */
void wlog_agg_roll(struct wlog_agg *a, u64 now_us);

/* At most 64 per-write lines per window (until wlog_agg_roll), else dropped++. */
bool wlog_line_allowed(struct wlog_agg *a);

#endif
