// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r1_replay.h"

static u32 le32(const u8 *p) { return p[0] | p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u64 le64(const u8 *p) { return le32(p) | (u64)le32(p + 4) << 32; }

static struct gpt_raw disk;
static struct med_gpt gpt;
static struct gpt_view view;
static u8 scratch[16384 + 4096];

static int disk_rd(void *ctx, u64 off, void *buf, size_t n)
{
    const struct gpt_raw *r = ctx;
    u8 *out = buf;
    while (n) {
        u64 lba = off / 4096;
        size_t o = off % 4096, c = 4096 - o < n ? 4096 - o : n;
        int i = gpt_raw_index(r, lba);
        if (i < 0)
            return -1;
        memcpy(out, r->blk[i] + o, c);
        out += c, off += c, n -= c;
    }
    return 0;
}

/* the commit runs on the fake disk: a write lands, a read-back compares, a FLUSH is nothing */
static void run_commit(void)
{
    struct med_gpt_step s;
    while (med_gpt_commit_next(&gpt, &s)) {
        bool ok = true;
        for (u32 k = 0; !s.flush && k < s.n; k++) {
            int i = gpt_raw_index(&disk, s.lba + k);
            if (i < 0 || (s.verify && memcmp(disk.blk[i], s.src + (u64)k * 4096, 4096)))
                ok = false;
            else if (!s.verify)
                memcpy(disk.blk[i], s.src + (u64)k * 4096, 4096);
        }
        med_gpt_commit_done(&gpt, ok);
        if (!ok)
            break;
    }
}

static void after_last_commit(const struct gpt_raw *s1, struct gpt_win win, const struct r1_window_chk *chk, struct r1_result *out)
{
    struct med_window w = {0}, w2 = {0};
    const char *why;
    u64 nsze = s1->bak_hdr_lba + 1;
    bool ok = gpt_read(disk_rd, &disk, 4096, nsze, &view, scratch, sizeof(scratch)) == 0;

    out->tables_valid = ok && view.pri_hdr_ok && view.pri_arr_ok && view.bak_hdr_ok && view.bak_arr_ok && view.match;
    out->apple_same = true;
    for (u32 slot = 0; slot < GPT_MAX_ENTRIES; slot++)
        if (gpt_slot_apple(s1, slot, win)) {
            u32 blk = 2 + slot / 32, off = slot % 32 * 128;
            if (memcmp(s1->blk[blk] + off, disk.blk[blk] + off, 128))
                out->apple_same = false;
        }
    out->window_ok = !chk || (ok && derive_window(chk->slot, &view, &chk->geo, chk->vgid, &w, &w2, NULL, &why) == 0 && w.first == win.first && w.last == win.last);
}

int r1_replay(const struct gpt_raw *s1, struct gpt_win win, const struct r1_window_chk *chk, const u8 *rec, size_t rec_len, const char *order, struct r1_result *out)
{
    struct med_window guard = {.first = win.first, .last = win.last, .enabled = true};
    size_t pos = 0;
    u64 now = 1000000;
    char why[64];

    memset(out, 0, sizeof(*out));
    if (rec_len % R1_REC_BYTES)
        return -1;
    disk = *s1;
    med_gpt_init(&gpt, s1, win);
    for (const char *p = order; *p;) {
        char kind[24];
        unsigned long long seq, lba = 0;
        int n = 0;
        if (sscanf(p, "seq %llu %23s%n", &seq, kind, &n) < 2)
            return -1;
        p += n;
        while (*p == '\n' || *p == ' ')
            p++;
        now += 1000;
        if (!strcmp(kind, "flush")) {
            u32 before = med_gpt_stats(&gpt)->reverts_flush;
            out->flushes++;
            med_gpt_flush(&gpt);
            out->reverts += med_gpt_stats(&gpt)->reverts_flush - before;
            continue;
        }
        lba = strtoull(kind, NULL, 0);
        if (pos + R1_REC_BYTES > rec_len || le32(rec + pos) != seq || le64(rec + pos + 4) != lba)
            return -1;
        out->writes++;
        if (!med_guard_write(&guard, 1, lba, 0, 4096, 1u << 20))
            out->refuse_refused++;
        switch (med_gpt_write(&gpt, lba, 1, rec + pos + 12, now, why, sizeof(why))) {
        case MGW_COMMIT:
            out->commits++;
            run_commit();
            break;
        case MGW_NOOP:
            out->noops++;
            break;
        case MGW_REFUSED:
            if (!out->refused++)
                snprintf(out->why, sizeof(out->why), "%s", why);
            break;
        case MGW_STAGED:
            break;
        }
        pos += R1_REC_BYTES;
    }
    if (pos != rec_len)
        return -1;
    after_last_commit(s1, win, chk, out);
    out->outcome = !out->writes ? "refuse" : out->refused || out->reverts ? "owner" : "validate";
    return 0;
}
