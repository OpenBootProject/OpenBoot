/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "boot_policy.h"
#include "ob_menu.h"
#include "string.h"

static const u8 OB_GUID[16] = OB_NV_GUID;

static bool zero16(const u8 *g)
{
    for (int i = 0; i < 16; i++)
        if (g[i])
            return false;
    return true;
}

static bool is_esp_kind(const struct ob_entry *e)
{
    return e->kind == OBE_WIN_ESP || e->kind == OBE_USB;
}

bool ob_menu_can_default(const struct ob_entry *e)
{
    if (!e || !e->present)
        return false;
    return e->kind == OBE_WIN_ESP || (e->kind == OBE_USB && !zero16(e->esp)) || e->kind == OBE_MACOS; /* the internal Windows is named by its kind: its ESP is found at boot */
}

int ob_menu_default(const struct ob_entry *e, u32 n, const struct ob_settings *s)
{
    if (!s->has_default)
        return -1;
    for (u32 i = 0; i < n; i++) {
        if (!ob_menu_can_default(&e[i]))
            continue;
        if (s->default_macos ? e[i].kind == OBE_MACOS
            : s->default_internal ? e[i].kind == OBE_WIN_ESP
                                  : e[i].kind != OBE_WIN_ESP && is_esp_kind(&e[i]) && !memcmp(e[i].esp, s->default_esp, 16))
            return (int)i;
    }
    return -1;
}

enum ob_start ob_menu_start(const struct ob_entry *e, u32 *target, u8 esp[16])
{
    switch (e->kind) {
    case OBE_WIN_ESP:
        *target = OPENBOOT_BOOT_TARGET_INTERNAL;
        break;
    case OBE_USB:
        /* REMOVABLE with no GUID means "any removable volume" to the firmware: an entry that cannot name its stick (an MBR stick, GUID unknown) must not
         * start, or with two sticks in "USB: A" could boot B. */
        if (zero16(e->esp))
            return OBS_NONE;
        *target = OPENBOOT_BOOT_TARGET_REMOVABLE;
        break;
    case OBE_FIRMWARE:
        *target = OPENBOOT_BOOT_TARGET_MENU;
        break;
    case OBE_MACOS:
        return OBS_MACOS;
    default:
        return OBS_NONE;
    }
    if (is_esp_kind(e))
        memcpy(esp, e->esp, 16);
    else
        memset(esp, 0, 16);
    return OBS_FIRMWARE;
}

/* one variable of ours: the value is the canonical text of v in s (empty: delete) */
static u32 one_var(const struct ob_settings *s, enum ob_var v, struct nvb_var *vars, char vbuf[][OB_NV_VALUE_MAX + 1], u32 max,
                   const char **why)
{
    u32 n;

    if (!max) {
        *why = "no room for the variable";
        return 0;
    }
    n = ob_settings_value(s, v, vbuf[0], OB_NV_VALUE_MAX + 1);
    if (n == OB_VALUE_NOFIT) {
        *why = "the value does not fit";
        return 0;
    }
    vars[0].guid = OB_GUID;
    vars[0].name = ob_var_name[v];
    vars[0].value = n ? vbuf[0] : NULL;
    return 1;
}

u32 ob_menu_action_vars(enum ob_action a, const struct ob_entry *e, const struct ob_settings *s, struct nvb_var *vars,
                        char vbuf[][OB_NV_VALUE_MAX + 1], u32 max, const char **why)
{
    struct ob_settings t = *s;

    *why = NULL;
    switch (a) {
    case OBA_MAKE_DEFAULT:
        if (!ob_menu_can_default(e)) {
            *why = e && !e->present ? "that entry is not on this machine now"
                   : e && is_esp_kind(e) && e->kind != OBE_WIN_ESP ? "this medium's partition GUID is not known, it cannot be named"
                                                                   : "only an operating system can be the default";
            return 0;
        }
        t.has_default = true;
        t.default_macos = e->kind == OBE_MACOS;
        t.default_internal = e->kind == OBE_WIN_ESP;
        memcpy(t.default_esp, t.default_macos || t.default_internal ? (const u8[16]){0} : e->esp, 16);
        t.default_loader_len = 0;
        return one_var(&t, OBV_DEFAULT, vars, vbuf, max, why);
    case OBA_TOGGLE_AUTOBOOT:
        if (!s->autoboot && !s->has_default) {
            *why = "choose a default with D first";
            return 0;
        }
        t.autoboot = !s->autoboot;
        return one_var(&t, OBV_AUTOBOOT, vars, vbuf, max, why);
    case OBA_START:
        if (!s->fail_count)
            return 0;
        if (!max) {
            *why = "no room for the variable";
            return 0;
        }
        vars[0].guid = OB_GUID;
        vars[0].name = ob_var_name[OBV_LASTFAIL];
        vars[0].value = NULL;
        return 1;
    }
    *why = "unknown action";
    return 0;
}

u32 ob_menu_timeout_vars(u8 secs, const struct ob_settings *s, struct nvb_var *vars, char vbuf[][OB_NV_VALUE_MAX + 1], u32 max,
                         const char **why)
{
    struct ob_settings t = *s;

    *why = NULL;
    t.timeout_s = secs;
    return one_var(&t, OBV_TIMEOUT, vars, vbuf, max, why);
}

struct sb {
    char *p;
    u32 n, cap;
};

static void put(struct sb *b, const char *s)
{
    for (; *s && b->n + 1 < b->cap; s++)
        b->p[b->n++] = *s;
    b->p[b->n] = 0;
}

static void put_n(struct sb *b, const char *s, u32 n)
{
    for (u32 i = 0; i < n && s[i] && b->n + 1 < b->cap; i++)
        b->p[b->n++] = s[i];
    b->p[b->n] = 0;
}

u32 ob_menu_banner(const struct ob_entry *e, u32 n, const struct ob_settings *s, char *out, u32 cap)
{
    struct sb b = {out, 0, cap};
    char g[37];
    const char *what = NULL;

    if (!cap)
        return 0;
    out[0] = 0;
    for (int v = 0; v < OBV_COUNT; v++) {
        if (s->state[v] != OBVS_BAD)
            continue;
        put(&b, ob_var_name[v]);
        put(&b, ": unreadable \"");
        put(&b, s->raw[v]);
        put(&b, "\"");
        return b.n;
    }
    if (!s->has_default || ob_menu_default(e, n, s) >= 0)
        return 0;
    if (s->default_macos) {
        put(&b, "Default macOS is not available");
        return b.n;
    }
    if (s->default_internal) {
        put(&b, "Default Windows (internal) is not available");
        return b.n;
    }
    for (u32 i = 0; i < n; i++)
        if (e[i].kind != OBE_WIN_ESP && is_esp_kind(&e[i]) && !zero16(e[i].esp) && !memcmp(e[i].esp, s->default_esp, 16))
            what = e[i].name; /* the entry exists but is not there now */
    ob_guid_to_text(s->default_esp, g);
    put(&b, "Default ");
    if (what) {
        put(&b, what);
        put(&b, " ");
    }
    put(&b, "{");
    put_n(&b, g, 8);
    put(&b, "...} is not on this disk");
    return b.n;
}

/* ---- the Apple-entry accept page ---- */

_Static_assert(OB_APPLE_ACCEPT_LEN == APPLE_ACCEPT_LEN, "the stored accept value is apple_accept_value()");

void ob_menu_accept_eval(struct ob_accept *out, const struct obslot_view *slot, const struct gpt_view *v, const struct nvme_geom *g, const u8 vgid[16],
                         const u8 *nv, u32 nv_len)
{
    struct med_window w, w2;
    const char *why = "";
    u8 sha[32];

    memset(out, 0, sizeof *out);
    out->why = "";
    if (!slot || !v || !g || !vgid) {
        out->state = OBAC_NOT_OFFERED;
        out->why = !slot ? "slot-empty" : "gpt-geometry";
        return;
    }
    if (derive_window(slot, v, g, vgid, &w, &w2, NULL, &why) == 0) {
        out->state = OBAC_NONE;
        return;
    }
    out->why = why;
    if (strcmp(why, "apple-count") && strcmp(why, "apple-entries")) {
        out->state = OBAC_NOT_OFFERED;
        return;
    }
    /* only the Apple set differs on the face of it: every other rule must pass on the live set before anything is offered */
    memset(sha, 0, sizeof sha);
    if (derive_window_live_apple(slot, v, g, vgid, &w, &w2, NULL, &why, sha) != 0) {
        out->state = OBAC_NOT_OFFERED;
        out->why = why;
        return;
    }
    memcpy(out->live_sha, sha, 32);
    memcpy(out->install_id, slot->install_id, 16);
    out->ndiff = apple_diff(slot, v, out->line, OB_ACCEPT_LINES);
    out->state = nv && apple_accept_ok(sha, slot->install_id, nv, nv_len) ? OBAC_ACCEPTED : OBAC_OFFER;
}

bool ob_menu_internal_allowed(const struct ob_accept *a)
{
    return a->state != OBAC_OFFER;
}

static void put_hex(struct sb *b, const u8 *p, u32 n, bool le)
{
    static const char hexd[] = "0123456789abcdef";

    for (u32 i = 0; i < n; i++) {
        u8 x = p[le ? n - 1 - i : i];
        char t[3] = {hexd[x >> 4], hexd[x & 15], 0};

        put(b, t);
    }
}

static void put_int(struct sb *b, int v)
{
    char t[12];
    u32 i = sizeof t - 1;
    u32 u = v < 0 ? 0 : (u32)v;

    t[i] = 0;
    do {
        t[--i] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    put(b, t + i);
}

static void put_field(struct sb *b, u8 field, const u8 *p, u8 len)
{
    char g[37];

    switch (field) {
    case APPLE_F_TYPE:
    case APPLE_F_UNIQUE:
        ob_guid_to_text(p, g);
        put(b, g);
        break;
    case APPLE_F_NAME:
        for (u32 i = 0; i + 1 < len && (p[i] || p[i + 1]) && i < 2 * 24; i += 2) {
            char t[2] = {p[i + 1] || p[i] < 0x20 || p[i] > 0x7E ? '?' : (char)p[i], 0};

            put(b, t);
        }
        break;
    default:
        put(b, "0x");
        put_hex(b, p, len, true); /* the 8 bytes are little endian */
        break;
    }
}

static const char *const field_name[] = {"", "type", "unique GUID", "first LBA", "last LBA", "attributes", "name"};

u32 ob_menu_accept_page(const struct ob_accept *a, char *out, u32 cap)
{
    struct sb b = {out, 0, cap};
    int shown = a->ndiff < OB_ACCEPT_LINES ? a->ndiff : OB_ACCEPT_LINES;

    if (!cap)
        return 0;
    out[0] = 0;
    if (a->state != OBAC_OFFER)
        return 0;
    put(&b, "Apple entries changed\n");
    for (int i = 0; i < shown; i++) {
        const struct apple_diff_line *l = &a->line[i];

        switch (l->kind) {
        case APPLE_ADDED:
            put(&b, "+ added at table index ");
            put_int(&b, (int)l->slot_index);
            put(&b, "\n");
            break;
        case APPLE_REMOVED:
            put(&b, "- removed, was Apple entry ");
            put_int(&b, (int)l->slot_index);
            put(&b, "\n");
            break;
        default:
            put(&b, "~ Apple entry ");
            put_int(&b, (int)l->slot_index);
            put(&b, " ");
            put(&b, field_name[l->field <= APPLE_F_NAME ? l->field : 0]);
            put(&b, " ");
            put_field(&b, l->field, l->old_v, l->len);
            put(&b, " -> ");
            put_field(&b, l->field, l->new_v, l->len);
            put(&b, "\n");
            break;
        }
    }
    if (a->ndiff > shown) {
        put(&b, "... and ");
        put_int(&b, a->ndiff - shown);
        put(&b, " more\n");
    }
    put(&b, "Windows stays read-only until you accept this set.\n");
    return b.n;
}

u32 ob_menu_accept_vars(const struct ob_accept *a, struct nvb_var *vars, char *val, u32 valcap, const char **why)
{
    u8 raw[OB_APPLE_ACCEPT_LEN];

    *why = NULL;
    if (a->state != OBAC_OFFER) {
        *why = "no Apple-entry change is on offer";
        return 0;
    }
    if (valcap < OB_APPLE_ACCEPT_TEXT_LEN + 1) {
        *why = "no room for the value";
        return 0;
    }
    apple_accept_value(a->install_id, a->live_sha, raw);
    ob_apple_accept_encode(raw, val);
    vars[0].guid = OB_GUID;
    vars[0].name = OB_APPLE_ACCEPT_NAME;
    vars[0].value = val;
    return 1;
}

u32 ob_menu_accept_clear_vars(struct nvb_var *vars)
{
    vars[0].guid = OB_GUID;
    vars[0].name = OB_APPLE_ACCEPT_NAME;
    vars[0].value = NULL;
    return 1;
}
