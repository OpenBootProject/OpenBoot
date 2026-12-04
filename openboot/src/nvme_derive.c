/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* derive_window (nvme_derive.h). The rule order is the order of tools/slot/derive.py; the fuzzer compares them. */

#include "string.h"
#include "nvme_derive.h"
#include "nvme_gpt_types.h"
#include "sha256.h"

#define REV 0x00010000u
#define HDR_SIZE 92u
#define ARRAY_LBAS 4u /* 128 entries x 128 bytes in 4096-byte LBAs */

static const u8 ZERO16[16];

static bool touches(const struct gpt_entry *e, u64 af, u64 al)
{
    return !(e->last < af || e->first > al);
}

static bool inside_area(const struct gpt_entry *e, u64 af, u64 al)
{
    return e->first >= af && e->last <= al;
}

/* revision, then size, then CRC: the order tools/slot/derive.py checks a header in */
static const char *hdr_problem(const struct gpt_hdr *h)
{
    if (h->revision != REV)
        return "gpt-rev";
    if (h->hdr_size != HDR_SIZE)
        return "gpt-hdrsize";
    if (h->err == GPT_HE_CRC)
        return "gpt-crc";
    return NULL;
}

static bool is_log(const struct obslot_view *s, const struct gpt_entry *e)
{
    return memcmp(s->log_guid, ZERO16, 16) && !memcmp(e->uniq, s->log_guid, 16);
}

static int refused(struct med_window *win, struct med_window *win2, u8 *esp, const char **why, const char *reason)
{
    memset(win, 0, sizeof(*win));
    memset(win2, 0, sizeof(*win2));
    if (esp)
        memset(esp, 0, 16);
    *why = reason;
    return -1;
}

static int derive(const struct obslot_view *s, const struct gpt_view *v, const struct nvme_geom *g, const u8 vgid[16], struct med_window *win,
                  struct med_window *win2, u8 *esp_out, const char **why, bool skip_r3, u8 *live_sha)
{
#define REFUSE(r) return refused(win, win2, esp_out, why, (r))
    const char *p;
    u64 af, al;
    u32 n_live = 0, n_esp = 0, n_log = 0;
    const struct gpt_entry *log_e = NULL, *esp_e = NULL;

    if (live_sha)
        memset(live_sha, 0, 32);
    memset(win, 0, sizeof(*win));
    memset(win2, 0, sizeof(*win2));
    if (!s)
        REFUSE("slot-empty");
    if (s->mode != OBSLOT_MODE_WINDOW && s->mode != OBSLOT_MODE_LOG)
        REFUSE("slot-readonly");
    /* R1: a missing or all-zero live volume group id binds nothing */
    if (!vgid || !memcmp(vgid, ZERO16, 16) || memcmp(s->vgid, vgid, 16))
        REFUSE("slot-vgid");
    if (!g)
        REFUSE("slot-geometry");
    if (!v)
        REFUSE("gpt-geometry");
    if (s->nsze != g->nsze || s->lba_bytes != g->lba_bytes || memcmp(s->nguid, g->nguid, 16) || memcmp(s->eui64, g->eui64, 8))
        REFUSE("slot-geometry");
    if (g->nn != 1)
        REFUSE("nn");
    if (g->nsid != 1)
        REFUSE("ns-id");
    if (v->pri.err == GPT_HE_UNREAD || v->pri.err == GPT_HE_MAGIC)
        REFUSE("gpt-geometry");
    if (memcmp(v->pri.disk_guid, s->disk_guid, 16))
        REFUSE("disk-guid");
    /* R2 */
    if (g->lba_bytes != 4096)
        REFUSE("lba-size");
    if (v->bak.err == GPT_HE_UNREAD || v->bak.err == GPT_HE_MAGIC)
        REFUSE("gpt-geometry");
    if ((p = hdr_problem(&v->pri)) || (p = hdr_problem(&v->bak)))
        REFUSE(p);
    if (v->pri.n_entries != GPT_MAX_ENTRIES || v->pri.entry_size != 128 || v->bak.n_entries != GPT_MAX_ENTRIES || v->bak.entry_size != 128)
        REFUSE("gpt-geometry");
    if (g->nsze < 3 || v->pri.my_lba != 1 || v->pri.alt_lba != g->nsze - 1 || v->pri.entries_lba != 2)
        REFUSE("gpt-geometry");
    if (v->bak.my_lba != g->nsze - 1 || v->bak.alt_lba != 1 || g->nsze < 2 + ARRAY_LBAS + 1 || v->bak.entries_lba != g->nsze - 1 - ARRAY_LBAS)
        REFUSE("gpt-geometry");
    if (!v->pri_hdr_ok || !v->bak_hdr_ok)
        REFUSE("gpt-geometry");
    if (!v->pri_arr_ok || !v->bak_arr_ok)
        REFUSE("gpt-crc");
    if (!v->match)
        REFUSE("gpt-mismatch");
    if (v->pri.first_usable < 2 + ARRAY_LBAS || v->pri.last_usable > g->nsze - 2 - ARRAY_LBAS || v->pri.first_usable > v->pri.last_usable)
        REFUSE("gpt-geometry");
    /* R4 */
    af = s->area_first;
    al = s->area_last;
    if (af > al || af < v->pri.first_usable || al > v->pri.last_usable)
        REFUSE("usable");
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        const struct gpt_entry *e = &v->e[i];
        if (gpt_entry_used(e) && (e->first > e->last || e->first < v->pri.first_usable || e->last > v->pri.last_usable))
            REFUSE("usable");
    }
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        if (gpt_entry_used(&v->e[i]) && is_log(s, &v->e[i])) {
            log_e = &v->e[i];
            n_log++;
        }
    }
    if (n_log > 1)
        REFUSE("log-dup");
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        if (!gpt_entry_used(&v->e[i]))
            continue;
        if (!memcmp(v->e[i].uniq, ZERO16, 16))
            REFUSE("dup-guid");
        for (u32 o = i + 1; o < GPT_MAX_ENTRIES; o++)
            if (gpt_entry_used(&v->e[o]) && !memcmp(v->e[i].uniq, v->e[o].uniq, 16))
                REFUSE("dup-guid");
    }
    /* R3: the live Apple set, counted, hashed, and (unless skipped) compared with the slot's */
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++)
        if (gpt_entry_used(&v->e[i]) && !touches(&v->e[i], af, al) && &v->e[i] != log_e)
            n_live++;
    if (!skip_r3 && (s->apple_count > OBSLOT_MAX_APPLE || s->apple_count != n_live))
        REFUSE("apple-count");
    {
        struct sha256_ctx h;
        u8 raw[128];
        u32 k = 0;
        bool same = true;

        sha256_init(&h);
        for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
            if (!gpt_entry_used(&v->e[i]) || touches(&v->e[i], af, al) || &v->e[i] == log_e)
                continue;
            gpt_entry_pack(raw, &v->e[i]);
            sha256_update(&h, raw, 128);
            if (!skip_r3 && memcmp(raw, s->apple_entries[k], 128))
                same = false;
            k++;
        }
        if (live_sha)
            sha256_final(&h, live_sha);
        if (!skip_r3 && !same)
            REFUSE("apple-entries");
    }
    /* R5 */
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        const struct gpt_entry *e = &v->e[i];
        if (gpt_entry_used(e) && touches(e, af, al) && e != log_e && !inside_area(e, af, al))
            REFUSE("straddle");
    }
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        const struct gpt_entry *e = &v->e[i];
        if (gpt_entry_used(e) && touches(e, af, al) && e != log_e) {
            if (!gpt_entry_win_type(e))
                REFUSE("type");
        }
    }
    /* R6 */
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        const struct gpt_entry *e = &v->e[i];
        if (gpt_entry_used(e) && e != log_e && !touches(e, af, al) && !memcmp(e->type, GPT_WIN_TYPE[0], 16))
            REFUSE("esp-outside");
    }
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        const struct gpt_entry *e = &v->e[i];
        if (gpt_entry_used(e) && e != log_e && touches(e, af, al) && !memcmp(e->type, GPT_WIN_TYPE[0], 16)) {
            if (!esp_e)
                esp_e = e;
            n_esp++;
        }
    }
    if (n_esp > 1)
        REFUSE("esp-dup");
    /* R7 */
    if (log_e) {
        if (touches(log_e, af, al))
            REFUSE("log-inside");
        if (log_e->first != s->log_first || log_e->last != s->log_last)
            REFUSE("log-overlap");
        for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
            const struct gpt_entry *e = &v->e[i];
            if (gpt_entry_used(e) && e != log_e && !touches(e, af, al) && !(e->last < log_e->first || e->first > log_e->last))
                REFUSE("log-overlap");
        }
        win2->first = log_e->first;
        win2->last = log_e->last;
        win2->enabled = true;
    }
    win->first = af;
    win->last = al;
    win->enabled = true;
    if (esp_out) {
        if (esp_e)
            memcpy(esp_out, esp_e->uniq, 16);
        else
            memset(esp_out, 0, 16);
    }
    *why = "";
    return 0;
#undef REFUSE
}

int derive_window(const struct obslot_view *s, const struct gpt_view *v, const struct nvme_geom *g, const u8 vgid[16], struct med_window *win,
                  struct med_window *win2, u8 esp_out[16], const char **why)
{
    return derive(s, v, g, vgid, win, win2, esp_out, why, false, NULL);
}

int derive_window_live_apple(const struct obslot_view *s, const struct gpt_view *v, const struct nvme_geom *g, const u8 vgid[16], struct med_window *win,
                             struct med_window *win2, u8 esp_out[16], const char **why, u8 live_sha[32])
{
    return derive(s, v, g, vgid, win, win2, esp_out, why, true, live_sha);
}

bool nvme_nslist_count(const u8 *page, u32 *nn)
{
    u32 n = 0, prev = 0;
    bool ended = false;

    *nn = 0;
    if (!page)
        return false;
    for (u32 i = 0; i < NVME_NSLIST_ENTRIES; i++) {
        u32 id = page[4 * i] | page[4 * i + 1] << 8 | page[4 * i + 2] << 16 | (u32)page[4 * i + 3] << 24;

        if (!id) {
            ended = true;
            continue;
        }
        if (ended || id <= prev)
            return false;
        prev = id;
        n++;
    }
    *nn = n;
    return true;
}
