/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The dart,t8110 v2.2+ range invalidate of a DART (the range command of Linux' apple-dart driver for dart,t8110; the iBoot / Glass form), pure, header only, shared by
 * the dcpx sessions (dcpx_proto.c) and the internal-panel flip service (dcp_zc.c). TLB_START (+0x98) = (first page iova >> 14) << 2,
 * TLB_END (+0xa0) = (last page iova >> 14) << 2 (the last page INCLUSIVE), TLB_CMD (+0x80) = 0xe100 | sid (V2 bit 15 | RANGE bit 14 | STT bit 13 | FLUSH_SID bit 8).
 */
#ifndef DART_RANGE_H
#define DART_RANGE_H

#include <stdint.h>

#define DART_RANGE_TLB_CMD   0x80u
#define DART_RANGE_TLB_START 0x98u
#define DART_RANGE_TLB_END   0xa0u

struct dart_range_words {
    uint32_t start, end, cmd;
};

/* 0 and *out filled; -1 and *out untouched for pages 0, an iova not 16 KiB aligned, a range that wraps, or a word that does not fit 32 bits */
static inline int dart_range_words(unsigned sid, uint64_t iova, uint32_t pages, struct dart_range_words *out)
{
    uint64_t last, st, en;

    if (!out || !pages || (iova & 0x3fffu))
        return -1;
    last = iova + ((uint64_t)pages - 1) * 0x4000u;
    if (last < iova)
        return -1;
    st = (iova >> 14) << 2;
    en = (last >> 14) << 2;
    if (en > 0xffffffffull)
        return -1;
    out->start = (uint32_t)st;
    out->end = (uint32_t)en;
    out->cmd = 0xe100u | (sid & 0xffu);
    return 0;
}

/* the register sequence of one range invalidate: barrier, START, END, barrier, CMD (the caller polls BUSY before and after); -1 with nothing written when the words are refused */
struct dart_range_io {
    void (*wr)(void *ctx, uint32_t off, uint32_t v);
    void (*barrier)(void *ctx);
    void *ctx;
};

static inline int dart_range_post(const struct dart_range_io *io, unsigned sid, uint64_t iova, uint32_t pages)
{
    struct dart_range_words w;

    if (dart_range_words(sid, iova, pages, &w))
        return -1;
    io->barrier(io->ctx);
    io->wr(io->ctx, DART_RANGE_TLB_START, w.start);
    io->wr(io->ctx, DART_RANGE_TLB_END, w.end);
    io->barrier(io->ctx);
    io->wr(io->ctx, DART_RANGE_TLB_CMD, w.cmd);
    return 0;
}

#endif
