// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Fixture for the slot-derived window tests (test_nvme_derive.c, test_apple_accept.c): the synthetic owner disk of gpt_fixture.c, a slot a correct install
 * would have written for it, and helpers to edit the raw blocks. Header-only, one translation unit each. */
#ifndef DERIVE_FX_H
#define DERIVE_FX_H

#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "nvme_derive.h"
#include "nvme_gpt_types.h"
#include "sha256.h"
#include "gpt_fixture.h"
#include "dbg/dbg_util.h"

#define NSZE 0xE8F5C29ull
#define LOG_FIRST 0xE779900ull /* slot 2 of gfx_m5: OBLLLOG, Basic Data, just behind the Windows area */
#define LOG_LAST 0xE788BFFull

struct cx {
    struct gpt_raw r;
    struct gpt_view v;
    struct obslot_view s;
    struct nvme_geom g;
    u8 vgid[16];
    struct med_window w, w2;
    u8 esp[16];
    const char *why;
};

static u8 scratch[16384 + 4096];

/* a real disk: LBAs outside the fixture's 11 blocks read as zeros */
static int zrd(void *ctx, u64 off, void *buf, size_t n)
{
    if (gfx_rd(ctx, off, buf, n))
        memset(buf, 0, n);
    return 0;
}

static u8 *E(struct cx *c, int n)
{
    return (u8 *)c->r.blk + 2 * 4096 + n * 128;
}

static void st64(u8 *p, u64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

static void reread(struct cx *c, bool mirror)
{
    if (mirror)
        memcpy(c->r.blk[6], c->r.blk[2], 4 * 4096);
    gfx_recrc(&c->r);
    CHECK_EQ(gpt_read(zrd, &c->r, 4096, NSZE, &c->v, scratch, sizeof(scratch)), 0);
}

/* the slot a correct install would have written for the disk as it is now: the used entries that touch neither the area nor the log entry */
static void reslot(struct cx *c, u64 af, u64 al, const u8 *log_guid)
{
    struct sha256_ctx h;
    struct gpt_entry *log = NULL;

    memset(&c->s, 0, sizeof(c->s));
    c->s.version = 1;
    c->s.mode = log_guid ? OBSLOT_MODE_LOG : OBSLOT_MODE_WINDOW;
    memcpy(c->s.vgid, c->vgid, 16);
    memcpy(c->s.disk_guid, c->v.pri.disk_guid, 16);
    memset(c->s.nguid, 0x11, 16);
    memset(c->s.eui64, 0x22, 8);
    c->s.nsze = NSZE;
    c->s.lba_bytes = 4096;
    c->s.area_first = af;
    c->s.area_last = al;
    sha256_init(&h);
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        struct gpt_entry *e = &c->v.e[i];
        if (!gpt_entry_used(e))
            continue;
        if (log_guid && !memcmp(e->uniq, log_guid, 16)) {
            log = e;
            continue;
        }
        if (!(e->last < af || e->first > al))
            continue;
        gpt_entry_pack(c->s.apple_entries[c->s.apple_count++], e);
        sha256_update(&h, c->s.apple_entries[c->s.apple_count - 1], 128);
    }
    sha256_final(&h, c->s.apple_sha256);
    if (log) {
        memcpy(c->s.log_guid, log_guid, 16);
        c->s.log_first = log->first;
        c->s.log_last = log->last;
    }
}

static void base(struct cx *c)
{
    memset(c, 0, sizeof(*c));
    gfx_m5(&c->r, &c->v, true);
    memset(c->vgid, 0x5a, 16);
    memset(c->g.nguid, 0x11, 16);
    memset(c->g.eui64, 0x22, 8);
    c->g.nsze = NSZE;
    c->g.lba_bytes = 4096;
    c->g.nn = 1;
    c->g.nsid = 1;
    reslot(c, GFX_WIN_FIRST, GFX_WIN_LAST, c->v.e[2].uniq);
}

static int run(struct cx *c)
{
    return derive_window(&c->s, &c->v, &c->g, c->vgid, &c->w, &c->w2, c->esp, &c->why);
}

static void refuses(struct cx *c, const char *why)
{
    CHECK_EQ(run(c), -1);
    CHECK_STR(c->why, why);
    CHECK(!c->w.enabled && !c->w2.enabled && c->w.first == 0 && c->w.last == 0);
}

static void accepts(struct cx *c)
{
    CHECK_EQ(run(c), 0);
    CHECK_STR(c->why, "");
    CHECK(c->w.enabled);
    CHECK_EQ(c->w.first, c->s.area_first);
    CHECK_EQ(c->w.last, c->s.area_last);
}

/* a new entry in slot n */
static void put(struct cx *c, int n, const char *type, const char *uniq, u64 first, u64 last)
{
    gfx_entry(E(c, n), type, uniq, first, last);
}

#endif
