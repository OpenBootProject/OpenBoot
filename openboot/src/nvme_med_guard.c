/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* vANS mediator LBA window (B5). med_window_check decides from both GPT copies whether the window may exist; med_guard_write is
 * the per-WRITE test against it. Pure: only memcmp, memset and dbg_crc32. med_guard_write is compiled in host tests and write builds only, so a
 * NO_WRITE image does not link it (check_nvme_nowrite rule 1). */

#include "string.h"
#include "nvme_med_guard.h"
#include "nvme_gpt_types.h"
#include "dbg/dbg_util.h"
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* NVME_NO_WRITE comes from build/dbg_cfg.h in the firmware: the #if below must see it (same rule as nvme_med.c) */
#endif

/* "<word> <n>" into w->why (n below 1000), and the failure return */
static int refuse(struct med_window *w, const char **reason, const char *word, u32 n)
{
    char *p = w->why, *end = w->why + sizeof(w->why) - 1;
    for (; *word && p < end; word++)
        *p++ = *word;
    if (n != ~0u) {
        char d[3];
        int nd = 0;
        if (p < end)
            *p++ = ' ';
        do {
            d[nd++] = (char)('0' + n % 10);
            n /= 10;
        } while (n && nd < 3);
        while (nd && p < end)
            *p++ = d[--nd];
    }
    *p = 0;
    w->first = w->last = 0; /* a refused window is the all-zero disabled state, whatever a caller copies out of it */
    w->enabled = false;
    *reason = w->why;
    return -1;
}

#define entry_used gpt_entry_used
#define inside gpt_entry_inside
#define win_type gpt_entry_win_type
#define WIN_TYPE GPT_WIN_TYPE

u32 med_apple_digest(const struct gpt_view *v, u64 first, u64 last, u32 *count)
{
    u32 crc = 0;

    *count = 0;
    for (u32 s = 0; s < GPT_MAX_ENTRIES; s++) {
        if (!entry_used(&v->e[s]) || inside(&v->e[s], first, last))
            continue;
        crc = dbg_crc32(crc, &s, 4); /* little endian, like the entry */
        crc = dbg_crc32(crc, &v->e[s], 128);
        (*count)++;
    }
    return crc;
}

/* the window is the ESP's first LBA to the WinRE's last LBA, not a rounded range: a used entry inside the window with this unique GUID
 * starts (last = false) or ends (last = true) on it. A NULL guid names any entry, so "ends on last" holds for the last entry of the window. */
static bool edge_is_window(const struct gpt_view *v, const struct med_window_cfg *c, const u8 *guid, bool last)
{
    for (u32 s = 0; s < GPT_MAX_ENTRIES; s++)
        if (entry_used(&v->e[s]) && inside(&v->e[s], c->first, c->last) && (!guid || !memcmp(v->e[s].uniq, guid, 16)) &&
            (last ? v->e[s].last == c->last : v->e[s].first == c->first))
            return true;
    return false;
}

/* every used entry wholly inside the window that carries this unique GUID has this type; an unset (all-zero) GUID names nothing */
static bool guid_has_type(const struct gpt_view *v, const struct med_window_cfg *c, const u8 guid[16], const u8 type[16])
{
    static const u8 zero[16];

    if (!memcmp(guid, zero, 16))
        return true;
    for (u32 s = 0; s < GPT_MAX_ENTRIES; s++)
        if (entry_used(&v->e[s]) && inside(&v->e[s], c->first, c->last) && !memcmp(v->e[s].uniq, guid, 16) && memcmp(v->e[s].type, type, 16))
            return false;
    return true;
}

/* used entries wholly inside the window that carry this unique GUID; an unset (all-zero) GUID names nothing */
static u32 guid_hits(const struct gpt_view *v, const struct med_window_cfg *c, const u8 guid[16])
{
    static const u8 zero[16];
    u32 hits = 0;

    if (!memcmp(guid, zero, 16))
        return 0;
    for (u32 s = 0; s < GPT_MAX_ENTRIES; s++)
        if (entry_used(&v->e[s]) && inside(&v->e[s], c->first, c->last) && !memcmp(v->e[s].uniq, guid, 16))
            hits++;
    return hits;
}

int med_window_check(const struct gpt_view *v, const struct med_window_cfg *c, struct med_window *w, const char **reason)
{
    static const u8 zero[16];
    u32 count, esp_hits;
    bool winre_set = memcmp(c->winre, zero, 16) != 0;

    memset(w, 0, sizeof(*w));
    *reason = "";

    if (c->last == 0)
        return refuse(w, reason, "cfg-empty", ~0u);
    if (!v->pri_hdr_ok || !v->pri_arr_ok || !v->bak_hdr_ok || !v->bak_arr_ok)
        return refuse(w, reason, "gpt-crc", ~0u);
    if (!v->match)
        return refuse(w, reason, "gpt-mismatch", ~0u);

    if (memcmp(v->pri.disk_guid, c->disk_guid, 16))
        return refuse(w, reason, "disk-guid", ~0u);
    if (med_apple_digest(v, c->first, c->last, &count) != c->apple_digest || count != c->apple_count)
        return refuse(w, reason, "apple-digest", ~0u);

    esp_hits = guid_hits(v, c, c->esp);
    if (esp_hits == 0)
        return refuse(w, reason, "esp-missing", ~0u);
    if (guid_hits(v, c, c->win) == 0)
        return refuse(w, reason, "win-missing", ~0u);
    if (esp_hits > 1)
        return refuse(w, reason, "esp-dup", ~0u);

    /* an entry that touches the window, or has no usable range, must lie wholly inside it with an allowed type and its own GUID */
    for (u32 s = 0; s < GPT_MAX_ENTRIES; s++) {
        const struct gpt_entry *e = &v->e[s];
        if (!entry_used(e) || (e->first <= e->last && (e->first > c->last || e->last < c->first)))
            continue;
        if (!inside(e, c->first, c->last))
            return refuse(w, reason, "straddle", s);
        if (!win_type(e))
            return refuse(w, reason, "type", s);
        for (u32 o = 0; o < GPT_MAX_ENTRIES; o++)
            if (o != s && entry_used(&v->e[o]) && !memcmp(e->uniq, v->e[o].uniq, 16))
                return refuse(w, reason, "dup-guid", s);
    }
    /* the entries the maintainer's constants name are what they must be: a Windows type on the ESP's GUID is not an ESP. The MSR GUID is not asked:
     * Setup may recreate the MSR, and an MSR-less window is fine, so nothing about it is a write-safety fact. */
    if (!guid_has_type(v, c, c->esp, WIN_TYPE[0]))
        return refuse(w, reason, "esp-type", ~0u);
    if (!guid_has_type(v, c, c->win, WIN_TYPE[2]))
        return refuse(w, reason, "win-type", ~0u);
    if (!guid_has_type(v, c, c->winre, WIN_TYPE[3]))
        return refuse(w, reason, "winre-type", ~0u);
    /* the internal ESP is the one inside the window: an ESP-type entry anywhere else could be booted ahead of it */
    for (u32 s = 0; s < GPT_MAX_ENTRIES; s++)
        if (entry_used(&v->e[s]) && !inside(&v->e[s], c->first, c->last) && !memcmp(v->e[s].type, WIN_TYPE[0], 16))
            return refuse(w, reason, "esp-outside", s);
    if (!edge_is_window(v, c, c->esp, false))
        return refuse(w, reason, "esp-edge", ~0u);
    /* the end is always an entry's: the WinRE's when it is configured (Setup may add a recovery partition before it, not behind it), else the
     * last entry of the window, so the window never ends in free space */
    if (!edge_is_window(v, c, winre_set ? c->winre : NULL, true))
        return refuse(w, reason, winre_set ? "winre-edge" : "last-edge", ~0u);

    if (c->first < v->pri.first_usable || c->last > v->pri.last_usable || c->first < v->bak.first_usable || c->last > v->bak.last_usable)
        return refuse(w, reason, "usable", ~0u);

    if (c->lba_bytes != 512 && c->lba_bytes != 4096)
        return refuse(w, reason, "lba-size", ~0u);

    w->first = c->first;
    w->last = c->last;
    w->enabled = true;
    return 0;
}

#if defined(DBG_HOST) || (!defined(NVME_NO_WRITE) && defined(NVME_WRITE_GATE_ID))
bool med_guard_write(const struct med_window *w, u32 nsid, u64 slba, u32 nlb0, u32 lba_bytes, u32 mdts_bytes)
{
    return nsid == 1 && w->enabled && lba_bytes != 0 && slba >= w->first && slba <= w->last && nlb0 <= w->last - slba &&
           ((u64)nlb0 + 1) * lba_bytes <= mdts_bytes; /* 64-bit: nlb0 + 1 must not wrap at 0xFFFFFFFF */
}
#endif
