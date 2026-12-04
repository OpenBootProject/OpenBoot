/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* OpenBoot UI model: boot entries, init stages, log ring, settings, event queue, navigation.
 * No pointers in tables, no libc, no formatting library: text is copied/formatted by the helpers here. */

#include "ui.h"
#include "ob_standalone.h"
#if OB_STANDALONE
#include "fd_embed.h"
#endif

#define UI_STATIC static UI_BX

/* OB_STANDALONE: the entries that start the firmware are enabled when the boot object's FD checked out (fd_embed_ok, after fd_embed_stage). */
#if OB_STANDALONE
#define OB_FD_READY fd_embed_ok()
#else
#define OB_FD_READY 1
#endif

struct ui_model ui_m;
struct ui_status ui_st;

static struct ui_log_rec g_log[UI_LOG_CAP];
static struct ui_event g_q[64];
static u32 g_qhead, g_qcount;
static u64 g_t0;
static u32 g_dropped_seen;
static bool g_list_stale;
static u32 g_list_repaint_ms;
static bool g_hold_key_seen; /* Space was pressed on the Boot page: the boot policy then shows the menu */
static char g_why[80]; /* the policy's reason for stopping in the menu (ui_boot_note_why) */
UI_STATIC void menu_refresh(void);
UI_STATIC int menu_first(void);
static bool g_sources_stale;
static u32 g_stage_t0[UI_STAGES];
static u32 g_last_progress_ms;
static u8 g_phn; /* pointer position history (see ptr_hist_push) */
static bool g_first_nop;

#ifdef UI_HOST
extern u32 ui_host_ms;
UI_STATIC u64 now_ms(void) { return ui_host_ms; }
#else
UI_STATIC u64 now_ms(void)
{
    u64 c, f;
    asm volatile("mrs %0, cntpct_el0" : "=r"(c));
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? c / (f / 1000) : 0;
}
#endif

UI_BX u32 ui_clock_ms(void) { return (u32)(now_ms() - g_t0); }

UI_STATIC void cpy(char *dst, const char *src, int cap)
{
    int i = 0;
    for (; i < cap - 1 && src[i]; i++)
        dst[i] = src[i];
    for (; i < cap; i++)
        dst[i] = 0;
}

UI_STATIC void cat(char *dst, const char *src, int cap)
{
    int n = 0;
    while (n < cap && dst[n])
        n++;
    cpy(dst + n, src, cap - n);
}

UI_STATIC bool same(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}

UI_STATIC char *utoa(u32 v, char *o)
{
    char t[10];
    int n = 0;
    do {
        t[n++] = '0' + v % 10;
        v /= 10;
    } while (v);
    while (n)
        *o++ = t[--n];
    return o;
}

/* ------------------------------------------------------------------ init */

UI_STATIC void diag_clear(void);

UI_BX void ui_model_init(void)
{
    diag_clear();
    g_phn = 0;
    u8 *p = (u8 *)&ui_m;
    for (u32 i = 0; i < sizeof(ui_m); i++)
        p[i] = 0;
    p = (u8 *)&ui_st;
    for (u32 i = 0; i < sizeof(ui_st); i++)
        p[i] = 0;
    g_qhead = g_qcount = 0;
    ui_sys_defaults();
    g_t0 = now_ms();
    g_last_progress_ms = 0;
    g_first_nop = false;
    g_dropped_seen = 0;
    g_list_stale = false;
    g_sources_stale = false;
    g_list_repaint_ms = 0;
    g_hold_key_seen = false;
    g_why[0] = 0;
    for (int i = 0; i < UI_STAGES; i++)
        g_stage_t0[i] = 0;

    ui_m.page = ui_m.prev_page = UIP_INIT;
    ui_m.level_mask = (1 << UIL_ERROR) | (1 << UIL_WARN) | (1 << UIL_INFO);
    ui_m.log_follow = 1;
    ui_m.log_sel = -1;
    ui_m.ptr_x = UI_W / 2;
    ui_m.ptr_y = UI_H / 2;

    ui_m.set.timeout_idx = 0;
    ui_m.set.holdkey = 1;
    ui_m.set.kbl_idx = 1;
    ui_m.set.remember = 1;
    ui_m.set.log_level = UIL_INFO;
    ui_m.set.timestamps = 1;
    ui_m.set.cat = 1;
    cpy(ui_m.set.win_opts, "debug=1 earlycon=on", sizeof(ui_m.set.win_opts));

    cpy(ui_m.entries[UIB_WIN].name, "Windows (internal)", 24);
    cpy(ui_m.entries[UIB_WIN].sub, "no window in this build", 40);
    cpy(ui_m.entries[UIB_USB].name, "USB", 24);
    cpy(ui_m.entries[UIB_USB].sub, "no boot medium", 40);
    cpy(ui_m.entries[UIB_MAC].name, "macOS", 24);
    cpy(ui_m.entries[UIB_MAC].sub, "Macintosh HD \xc2\xb7 Full Security", 40);
    ui_m.entries[UIB_MAC].enabled = 1;
    cpy(ui_m.entries[UIB_FW].name, "Firmware menu", 24);
    cpy(ui_m.entries[UIB_FW].sub, "UEFI Boot Manager", 40);
    ui_m.entries[UIB_FW].enabled = OB_FD_READY;
    cpy(ui_m.entries[UIB_OPTIONS].name, "Options", 24);
    cpy(ui_m.entries[UIB_OPTIONS].sub, "Settings", 40);
    ui_m.entries[UIB_OPTIONS].enabled = 1;
    if (ui_boot_win_esp(ui_m.entries[UIB_WIN].esp)) { /* from the compiled window, not from a disk read: the NVMe is first touched at the launch */
        char g[37];

        ob_guid_to_text(ui_m.entries[UIB_WIN].esp, g);
        g[8] = 0;
        cpy(ui_m.entries[UIB_WIN].sub, "ESP ", 40);
        cpy(ui_m.entries[UIB_WIN].sub + 4, g, 36);
        ui_m.entries[UIB_WIN].enabled = OB_FD_READY;
    }

    cpy(ui_m.note, "MacBook Pro 16\xe2\x80\xb3 \xc2\xb7 Mac17,8", sizeof(ui_m.note));
#ifdef UI_BUILD_N /* device images: the bottom-right string names the image really running (ui-pNN), not a stale constant */
#define UI_STR2(x) #x
#define UI_STR(x) UI_STR2(x)
    cpy(ui_st.build, "ui-p" UI_STR(UI_BUILD_N) "   mtp+smc   " __DATE__, sizeof(ui_st.build));
#else
#ifdef OB_BUILD_TAG
    cpy(ui_st.build, "OpenBoot " OB_BUILD_TAG, sizeof(ui_st.build));
#else
    cpy(ui_st.build, "OpenBoot", sizeof(ui_st.build));
#endif
#endif
#ifndef UI_HOST
    ui_st.el2 = 1;
#endif
    cpy(ui_m.entries[UIB_MAC].btn, "Restart into macOS", 28);
    cpy(ui_m.entries[UIB_MAC].val[0], "macOS boot volume", 40);
    cpy(ui_m.entries[UIB_MAC].val[1], "reboot via iBoot", 40);
    cpy(ui_m.entries[UIB_MAC].val[2], "all cores", 40);
    cpy(ui_m.entries[UIB_MAC].val[3], "Full Security (main volume)", 40);
    cpy(ui_m.entries[UIB_WIN].btn, "Boot Windows", 28);
    cpy(ui_m.entries[UIB_WIN].val[0], "EFI\\Microsoft\\Boot\\bootmgfw.efi", 40);
    cpy(ui_m.entries[UIB_WIN].val[1], "UEFI + ACPI", 40);
    cpy(ui_m.entries[UIB_WIN].val[2], "reported after EL2 parking", 40);
    cpy(ui_m.entries[UIB_WIN].val[3], "Permissive \xc2\xb7 m1n1boot volume", 40);
    cpy(ui_m.entries[UIB_USB].btn, "Boot from USB", 28);
    cpy(ui_m.entries[UIB_USB].val[0], "the medium's boot file", 40);
    cpy(ui_m.entries[UIB_USB].val[1], "UEFI + ACPI", 40);
    cpy(ui_m.entries[UIB_USB].val[2], "reported after EL2 parking", 40);
    cpy(ui_m.entries[UIB_USB].val[3], "Permissive \xc2\xb7 m1n1boot volume", 40);
    cpy(ui_m.entries[UIB_FW].btn, "Open Firmware menu", 28);
    cpy(ui_m.entries[UIB_FW].val[0], "Boot Manager Menu (the FD)", 40);
    cpy(ui_m.entries[UIB_FW].val[1], "UEFI \xc2\xb7 menu target", 40);
    cpy(ui_m.entries[UIB_FW].val[2], "reported after EL2 parking", 40);
    cpy(ui_m.entries[UIB_FW].val[3], "starts nothing by itself", 40);
    cpy(ui_m.entries[UIB_OPTIONS].btn, "Open Settings", 28);
    cpy(ui_m.stages[0].name, "Platform entry", 32);
    cpy(ui_m.stages[1].name, "Framebuffer mapped", 32);
    cpy(ui_m.stages[2].name, "Memory & exceptions", 32);
    cpy(ui_m.stages[3].name, "Power domains", 32);
    cpy(ui_m.stages[4].name, "Secondary CPUs parked", 32);
    cpy(ui_m.stages[5].name, "USB debug link", 32);
    cpy(ui_m.stages[6].name, "Input devices", 32);
    cpy(ui_m.stages[7].name, "Boot entries", 32);
    menu_refresh();
    ui_m.sel = (u8)menu_first();
}

/* ------------------------------------------------------------------ log ring */

/* Next sanitised character of s into out (1..3 bytes). Valid UTF-8 sequences are kept, control and invalid
 * bytes become '?'. Returns the byte count, 0 at the end of the string. */
UI_STATIC int san_next(const char **ps, char *out)
{
    const u8 *s = (const u8 *)*ps;
    u32 c = s[0];
    if (c == 0)
        return 0;
    if (c < 0x80) {
        *ps += 1;
        out[0] = (c < 0x20 || c == 0x7f) ? '?' : (char)c;
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80 && c >= 0xC2) {
        *ps += 2;
        out[0] = (char)c;
        out[1] = (char)s[1];
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (c != 0xE0 || s[1] >= 0xA0) &&
        (c != 0xED || s[1] < 0xA0)) {
        *ps += 3;
        out[0] = (char)c;
        out[1] = (char)s[1];
        out[2] = (char)s[2];
        return 3;
    }
    *ps += 1;
    out[0] = '?';
    return 1;
}

UI_BX void ui_log(enum ui_level lv, const char *src, const char *msg)
{
    struct ui_log_rec *r;
    if (ui_m.log_count < UI_LOG_CAP) {
        r = &g_log[(ui_m.log_head + ui_m.log_count) % UI_LOG_CAP];
        ui_m.log_count++;
    } else {
        r = &g_log[ui_m.log_head];
        ui_m.log_head = (ui_m.log_head + 1) % UI_LOG_CAP;
        ui_m.log_dropped++;
    }
    r->t_ms = ui_clock_ms();
    r->level = (u8)lv;
    r->pad = 0;
    for (int i = 0; i < 8; i++)
        r->src[i] = 0;
    for (int i = 0; i < 7 && src[i]; i++) {
        u8 c = (u8)src[i];
        r->src[i] = (c < 0x20 || c >= 0x7f) ? '?' : (char)c;
    }
    for (int i = 0; i < UI_LOG_MSG; i++)
        r->msg[i] = 0;

    const char *p = msg;
    char ch[3];
    u32 total = 0;
    for (int n; (n = san_next(&p, ch)) && total < 100000;)
        total += n;
    p = msg;
    u32 len = 0;
    bool cut = total > UI_LOG_MSG - 1;
    for (int n; (n = san_next(&p, ch));) {
        if (cut && len + n > UI_LOG_MSG - 1 - 3)
            break;
        for (int i = 0; i < n; i++)
            r->msg[len++] = ch[i];
    }
    if (cut) {
        r->msg[len++] = (char)0xE2;
        r->msg[len++] = (char)0x80;
        r->msg[len++] = (char)0xA6;
    }
    bool fresh = true;
    for (u32 i = 0; i + 1 < ui_m.log_count && fresh; i++) {
        const struct ui_log_rec *q = &g_log[(ui_m.log_head + i) % UI_LOG_CAP];
        int same = 1;
        for (int b = 0; b < 8; b++)
            if (q->src[b] != r->src[b])
                same = 0;
        fresh = !same;
    }
    if (fresh)
        g_sources_stale = true;
    ui_dirty_log_tail();
    ui_logs_on_append();
}

UI_STATIC char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

UI_STATIC bool ci_contains(const char *hay, const char *needle)
{
    if (!needle[0])
        return true;
    for (; *hay; hay++) {
        int i = 0;
        while (needle[i] && hay[i] && lower(hay[i]) == lower(needle[i]))
            i++;
        if (!needle[i])
            return true;
    }
    return false;
}

UI_BX bool ui_src_hidden(const char *src)
{
    for (int i = 0; i < ui_m.nhidden; i++) {
        int same = 1;
        for (int b = 0; b < 8; b++)
            if (ui_m.src_hidden[i][b] != src[b])
                same = 0;
        if (same)
            return true;
    }
    return false;
}

UI_STATIC bool rec_visible(const struct ui_log_rec *r)
{
    if (!(ui_m.level_mask & (1u << r->level)))
        return false;
    if (ui_m.nhidden && ui_src_hidden(r->src))
        return false;
    return ci_contains(r->msg, ui_m.search) || ci_contains(r->src, ui_m.search);
}

UI_BX const struct ui_log_rec *ui_log_get(u32 i)
{
    return i < ui_m.log_count ? &g_log[(ui_m.log_head + i) % UI_LOG_CAP] : 0;
}

UI_BX u32 ui_log_visible(u16 *idx, u32 cap)
{
    u32 n = 0;
    for (u32 i = 0; i < ui_m.log_count && n < cap; i++)
        if (rec_visible(&g_log[(ui_m.log_head + i) % UI_LOG_CAP]))
            idx[n++] = (u16)i;
    return n;
}

UI_BX u32 ui_log_visible_count(void)
{
    u32 n = 0;
    for (u32 i = 0; i < ui_m.log_count; i++)
        if (rec_visible(&g_log[(ui_m.log_head + i) % UI_LOG_CAP]))
            n++;
    return n;
}

UI_BX u32 ui_log_level_count(int level)
{
    u32 n = 0;
    for (u32 i = 0; i < ui_m.log_count; i++)
        if (g_log[(ui_m.log_head + i) % UI_LOG_CAP].level == level)
            n++;
    return n;
}

UI_BX int ui_log_sources(char names[][8], u32 *counts, int max)
{
    int ns = 0;
    for (u32 i = 0; i < ui_m.log_count; i++) {
        const struct ui_log_rec *r = &g_log[(ui_m.log_head + i) % UI_LOG_CAP];
        int j = 0;
        for (; j < ns; j++) {
            int same = 1;
            for (int b = 0; b < 8; b++)
                if (names[j][b] != r->src[b])
                    same = 0;
            if (same)
                break;
        }
        if (j == ns) {
            if (ns == max)
                continue;
            for (int b = 0; b < 8; b++)
                names[ns][b] = r->src[b];
            counts[ns++] = 0;
        }
        counts[j]++;
    }
    return ns;
}

/* ------------------------------------------------------------------ events */

UI_STATIC int list_row_y(int row) { return 388 + row * 432 / 10; }

UI_STATIC void dirty_row(int row)
{
    int y = list_row_y(row);
    ui_dirty((struct ui_rect){UI_LIST_X0, (s16)(y - 24), UI_LIST_X1, (s16)(y + 24)});
}

/* includes the panel shadow margin: repainting the panel redraws its shadow too */
UI_STATIC void dirty_list(void)
{
    ui_dirty((struct ui_rect){UI_LIST_X0 - 32, UI_LIST_Y0 - 32, UI_LIST_X1 + 32, UI_LIST_Y1 + 60});
}

UI_STATIC void dirty_log_counters(void)
{
    ui_dirty((struct ui_rect){160, 170, 1100, 230});   /* "N lines ..." subtitle (starts right after the title) */
    ui_dirty((struct ui_rect){3180, 380, 3360, 720});  /* level counters */
    ui_dirty((struct ui_rect){3180, 800, 3360, 1470}); /* source counters */
    ui_dirty((struct ui_rect){2694, 388, 2720, 2052}); /* scrollbar */
}

/* the whole Logs sidebar: checkboxes, level dots and names, source rows, the two buttons (a click changes them, not just the counters) */
UI_STATIC void dirty_log_sidebar(void) { ui_dirty((struct ui_rect){2736, 300, 3440, 1980}); }

/* Follow mode keeps the newest records in view (see the comment inside). */
UI_BX void ui_logs_tick(u32 now)
{
    if ((g_list_stale || g_sources_stale) && ui_m.page == UIP_LOGS && now - g_list_repaint_ms >= 250) {
        if (g_list_stale)
            dirty_list();
        if (g_sources_stale)
            ui_dirty((struct ui_rect){2768, 740, 3400, 1480}); /* the sidebar source list gained a row */
        g_list_stale = g_sources_stale = false;
        g_list_repaint_ms = now;
    }
}

/* ---- the diagnostics band (ui.h): the text, the periodic repeat into the log ---- */

static char g_diag[UI_DIAG_LINES][UI_DIAG_LEN];
static u32 g_diag_t, g_diag_repeats;
#define UI_DIAG_REPEAT_MS 5000
#define UI_DIAG_REPEATS   12

UI_STATIC void diag_clear(void)
{
    for (u32 i = 0; i < UI_DIAG_LINES; i++)
        for (u32 j = 0; j < UI_DIAG_LEN; j++)
            g_diag[i][j] = 0;
    g_diag_t = g_diag_repeats = 0;
}

UI_STATIC bool diag_any(void)
{
    for (u32 i = 0; i < UI_DIAG_LINES; i++)
        if (g_diag[i][0])
            return true;
    return false;
}

UI_STATIC void diag_dirty(void)
{
    ui_dirty((struct ui_rect){0, 1880, UI_W, 2128});
}

UI_BX const char *ui_diag_line(u32 slot)
{
    return slot < UI_DIAG_LINES ? g_diag[slot] : "";
}

UI_BX void ui_diag_set(u32 slot, const char *text)
{
    if (slot >= UI_DIAG_LINES)
        return;
    cpy(g_diag[slot], text, UI_DIAG_LEN);
    if (g_diag[slot][0])
        ui_log(UIL_ERROR, "diag", g_diag[slot]);
    g_diag_t = ui_clock_ms();
    g_diag_repeats = 0;
    diag_dirty();
}

UI_BX void ui_diag_tick(u32 now_ms)
{
    if (!diag_any() || g_diag_repeats >= UI_DIAG_REPEATS || now_ms - g_diag_t < UI_DIAG_REPEAT_MS)
        return;
    g_diag_t = now_ms;
    g_diag_repeats++;
    for (u32 i = 0; i < UI_DIAG_LINES; i++)
        if (g_diag[i][0])
            ui_log(UIL_ERROR, "diag", g_diag[i]);
    diag_dirty(); /* the band is repainted over whatever the page drew under it */
}

UI_BX void ui_logs_on_append(void)
{
    if (ui_m.log_dropped != g_dropped_seen) {
        /* The full ring shifted every index: row-wise dirtying would leave old text on screen. Keep the user's
         * window on the same records and repaint the list (throttled in ui_logs_tick). */
        g_dropped_seen = ui_m.log_dropped;
        if (ui_m.page == UIP_LOGS) {
            if (!ui_m.log_follow) {
                if (ui_m.log_top > 0)
                    ui_m.log_top--;
                if (ui_m.log_sel > 0)
                    ui_m.log_sel--;
            }
            g_list_stale = true;
            dirty_log_counters();
        }
        return;
    }
    if (ui_m.page != UIP_LOGS || ui_m.paused)
        return;
    u32 vc = ui_log_visible_count();
    if (!vc)
        return;
    const struct ui_log_rec *last = &g_log[(ui_m.log_head + ui_m.log_count - 1) % UI_LOG_CAP];
    if (!rec_visible(last))
        return;
    dirty_log_counters();
    if (!ui_m.log_follow)
        return;
    /* Follow = the last UI_LOG_ROWS records. While the list still fits, rows fill from the top and only the new row
     * is repainted; once it is longer every append shifts all rows, so the list is repainted at most 10 times a
     * second (ui_logs_tick) instead of per append. */
    if (vc <= UI_LOG_ROWS) {
        ui_m.log_top = 0;
        dirty_row((int)(vc - 1));
    } else {
        ui_m.log_top = (s32)(vc - UI_LOG_ROWS);
        g_list_stale = true;
    }
}

UI_STATIC void logs_clamp(u32 vc)
{
    s32 max_top = vc > UI_LOG_ROWS ? (s32)vc - UI_LOG_ROWS : 0;
    if (ui_m.log_top > max_top)
        ui_m.log_top = max_top;
    if (ui_m.log_top < 0)
        ui_m.log_top = 0;
    if (ui_m.log_sel >= (s32)vc)
        ui_m.log_sel = (s16)(vc ? vc - 1 : -1);
}

UI_STATIC void logs_follow_top(u32 vc)
{
    ui_m.log_top = vc > UI_LOG_ROWS ? (s32)(vc - UI_LOG_ROWS) : 0;
}

UI_STATIC void logs_refilter(void)
{
    u32 vc = ui_log_visible_count();
    if (ui_m.log_follow)
        logs_follow_top(vc);
    logs_clamp(vc);
    dirty_list();
    dirty_log_counters();
    ui_dirty((struct ui_rect){2200, 160, 2736, 236}); /* search box */
}

UI_STATIC void key_logs(const struct ui_event *e)
{
    u8 k = e->key;
    u32 vc = ui_log_visible_count();
    if (ui_m.search_active) {
        if (k == UIK_ESC) {
            ui_m.search[0] = 0;
            ui_m.search_active = 0;
            logs_refilter();
        } else if (k == UIK_ENTER) {
            ui_m.search_active = 0;
            ui_dirty((struct ui_rect){2200, 160, 2736, 236});
        } else if (k == UIK_CHAR) {
            u32 n = 0;
            while (ui_m.search[n])
                n++;
            u8 c = (u8)e->mods;
            if (c == 8 && n)
                ui_m.search[n - 1] = 0;
            else if (c >= 32 && c < 127 && n < sizeof(ui_m.search) - 1) {
                ui_m.search[n] = (char)c;
                ui_m.search[n + 1] = 0;
            }
            logs_refilter();
        }
        return;
    }
    switch (k) {
        case UIK_UP:
        case UIK_DOWN: {
            int d = k == UIK_UP ? -1 : 1;
            if (ui_m.log_follow) {
                ui_m.log_follow = 0;
                ui_m.log_sel = (s16)(vc ? vc - 1 : -1);
            }
            if (!vc)
                break;
            s32 sel = ui_m.log_sel < 0 ? (s32)vc - 1 : ui_m.log_sel;
            sel += d;
            sel = sel < 0 ? 0 : (sel >= (s32)vc ? (s32)vc - 1 : sel);
            ui_m.log_sel = (s16)sel;
            if (sel < ui_m.log_top)
                ui_m.log_top = sel;
            if (sel >= ui_m.log_top + UI_LOG_ROWS)
                ui_m.log_top = sel - UI_LOG_ROWS + 1;
            dirty_list();
            break;
        }
        case UIK_PGUP:
        case UIK_PGDN:
            ui_m.log_follow = 0;
            ui_m.log_top += k == UIK_PGUP ? -UI_LOG_ROWS : UI_LOG_ROWS;
            logs_clamp(vc);
            if (ui_m.log_sel >= 0 && (ui_m.log_sel < ui_m.log_top || ui_m.log_sel >= ui_m.log_top + UI_LOG_ROWS))
                ui_m.log_sel = (s16)ui_m.log_top;
            dirty_list();
            dirty_log_counters();
            break;
        case UIK_END:
            ui_m.log_follow = 1;
            ui_m.log_sel = -1;
            logs_follow_top(vc);
            dirty_list();
            dirty_log_counters();
            break;
        case UIK_CHAR: {
            u8 c = (u8)e->mods;
            if (c == '/') {
                ui_m.search_active = 1;
                ui_dirty((struct ui_rect){2200, 160, 2736, 236});
            } else if (c == 'l' || c == 'L') {
                /* cycle the minimum level: error -> warn -> info -> debug (all) -> error */
                u8 m = ui_m.level_mask;
                ui_m.level_mask = m == 0x8 ? 0xC : m == 0xC ? 0xE : m == 0xE ? 0xF : 0x8;
                logs_refilter();
            } else if (c == ' ') {
                ui_m.paused = !ui_m.paused;
            }
            break;
        }
    }
}

static const s16 set_row_y[UI_SET_ROWS] = UI_SET_ROW_Y;

UI_STATIC void dirty_set_row(int r)
{
    ui_dirty((struct ui_rect){636, set_row_y[r], 3388, (s16)(set_row_y[r] + UI_SET_ROW_H)});
}

UI_STATIC void dirty_set_footer(void) { ui_dirty((struct ui_rect){640, 1950, 3400, 2060}); }

UI_STATIC void apply_log_level(void)
{
    ui_m.level_mask = (u8)(0xF & ~((1u << ui_m.set.log_level) - 1));
}

UI_STATIC void set_focus(int r)
{
    if (r < 0 || r >= UI_SET_ROWS || r == ui_m.set.focus)
        return;
    dirty_set_row(ui_m.set.focus);
    ui_m.set.focus = (u8)r;
    dirty_set_row(r);
}

/* ---- the boot menu and OpenBoot's NVRAM settings (ob_menu.c is the pure side) ------------------------------------------------ */

/* Defaults: nothing takes over. uefi_launch.c defines the real ones. */
__attribute__((weak)) UI_BX const struct ob_settings *ui_boot_settings(void) { return NULL; }
__attribute__((weak)) UI_BX bool ui_boot_win_esp(u8 esp[16]) { (void)esp; return false; }
__attribute__((weak)) UI_BX int ui_settings_write(const struct nvb_var *vars, u32 n, char *why, u32 cap)
{
    (void)vars; (void)n; (void)why; (void)cap;
    return UIW_REFUSED;
}

__attribute__((weak)) UI_BX const struct ob_accept *ui_boot_accept(void) { return NULL; }

static const struct ob_settings g_no_settings; /* a store with none of our variables: the zero value of every field */

UI_STATIC const struct ob_settings *menu_settings(void)
{
    const struct ob_settings *s = ui_boot_settings();

    return s ? s : &g_no_settings;
}

UI_STATIC u32 menu_entries(struct ob_entry *oe)
{
    for (int i = 0; i < UI_ENTRIES; i++) {
        oe[i].kind = (u8)i;
        oe[i].present = ui_m.entries[i].enabled != 0;
        for (int b = 0; b < 16; b++)
            oe[i].esp[b] = ui_m.entries[i].esp[b];
        cpy(oe[i].name, ui_m.entries[i].name, sizeof(oe[i].name));
    }
    return UI_ENTRIES;
}

/* the entry a fresh menu selects: the one the stored default names, else the first that boots firmware (never macOS: Enter on it restarts the machine) */
UI_STATIC int menu_first(void)
{
    if (ui_m.default_idx >= 0)
        return ui_m.default_idx;
    for (int i = 0; i < UI_ENTRIES; i++)
        if (ui_m.entries[i].enabled && i != UIB_MAC && i != UIB_OPTIONS)
            return i;
    return UIB_OPTIONS;
}

/* The Settings timeout row (0 off, 5 s, 10 s, 30 s) nearest to a stored number of seconds; a tie goes to the shorter one. */
UI_STATIC u8 timeout_row_for(u8 secs)
{
    static const u8 v[4] = {0, 5, 10, 30};
    u8 best = 0;

    for (u8 i = 1; i < 4; i++) {
        u8 d = secs > v[i] ? secs - v[i] : v[i] - secs;
        u8 b = secs > v[best] ? secs - v[best] : v[best] - secs;

        if (d < b)
            best = i;
    }
    return best;
}

/* The default marker, the autoboot state and the banner from the settings and the entries as they are now. */
UI_STATIC void menu_refresh(void)
{
    struct ob_entry oe[UI_ENTRIES];
    const struct ob_settings *s = menu_settings();
    char banner[sizeof ui_m.banner];
    int d;
    bool dirty = false;

    if (!ui_m.set.timeout_dirty) {
        u8 idx = timeout_row_for(s->timeout_s);

        if (idx != ui_m.set.timeout_idx) {
            ui_m.set.timeout_idx = idx;
            if (ui_m.page == UIP_SETTINGS)
                dirty_set_row(1);
        }
    }
    menu_entries(oe);
    d = ob_menu_default(oe, UI_ENTRIES, s);
    if (!ob_menu_banner(oe, UI_ENTRIES, s, banner, sizeof banner))
        cpy(banner, g_why, sizeof banner); /* nothing wrong with the settings: the reason the policy stopped here, if any */
    for (int i = 0; i < UI_ENTRIES; i++) {
        const char *want = i == d ? "default" : "";

        if (!same(want, ui_m.entries[i].badge)) {
            cpy(ui_m.entries[i].badge, want, sizeof ui_m.entries[i].badge);
            dirty = true;
        }
    }
    if (d != ui_m.default_idx || s->autoboot != ui_m.autoboot_set)
        dirty = true;
    ui_m.default_idx = (s8)d;
    ui_m.autoboot_set = s->autoboot;
    if (!same(banner, ui_m.banner)) {
        cpy(ui_m.banner, banner, sizeof ui_m.banner);
        ui_dirty((struct ui_rect){608, 984, 2848, 1056});
    }
    if (dirty && ui_m.page == UIP_BOOT)
        ui_dirty_selection();
}

UI_BX void ui_boot_note_why(const char *line)
{
    cpy(g_why, line, sizeof g_why);
    menu_refresh();
}

/* The page "Apple entries changed" (ob_menu_accept_page) as log lines, after the launch of the internal system was refused with an accept on offer. */
UI_BX void ui_boot_show_accept(void)
{
    const struct ob_accept *a = ui_boot_accept();
    char page[512], line[UI_LOG_MSG];
    u32 n = 0, o = 0;

    if (!a || !ob_menu_accept_page(a, page, sizeof page))
        return;
    for (; page[n]; n++) {
        if (page[n] == '\n' || o + 1 >= sizeof line) {
            line[o] = 0;
            if (o)
                ui_log(UIL_WARN, "apple", line);
            o = 0;
            if (page[n] != '\n')
                line[o++] = page[n];
        } else {
            line[o++] = page[n];
        }
    }
    ui_log(UIL_WARN, "apple", "press C on the Boot page to accept this set; the next start applies it");
}

UI_STATIC void default_hint(void)
{
    ui_log(UIL_INFO, "settings", "the default entry is chosen on the Boot page: select it and press D");
}

/* One NVRAM write of the menu: says so first (painted before the blocking write), then what came of it. True when the settings now hold the vars. */
UI_STATIC bool menu_commit(const char *what, const struct nvb_var *vars, u32 n)
{
    char msg[UI_LOG_MSG], why[80];
    int rc;

    why[0] = 0;
    cpy(msg, "Saving ", sizeof msg);
    cat(msg, what, sizeof msg);
    cat(msg, " to NVRAM, do not power off", sizeof msg);
    ui_log(UIL_WARN, "nvram", msg);
    ui_flush_all();
    rc = ui_settings_write(vars, n, why, sizeof why);
    cpy(msg, what, sizeof msg);
    switch (rc) {
        case UIW_OK:
            cat(msg, " written and verified", sizeof msg);
            ui_log(UIL_INFO, "nvram", msg);
            break;
        case UIW_NOOP:
            cat(msg, " is already stored", sizeof msg);
            ui_log(UIL_INFO, "nvram", msg);
            break;
        default:
            cat(msg, rc == UIW_FAILED ? " NOT saved, NVRAM is locked until the next reset: " : " not saved: ", sizeof msg);
            cat(msg, why, sizeof msg);
            ui_log(UIL_ERROR, "nvram", msg);
            break;
    }
    menu_refresh();
    return rc == UIW_OK || rc == UIW_NOOP;
}

/* C: the physical confirmation of the Apple-entries page: stores ob-apple-accept (this install, exactly this live set). Nothing else writes it from here. */
UI_STATIC void menu_accept_apple(void)
{
    const struct ob_accept *a = ui_boot_accept();
    struct nvb_var vars[NVB_VARS_MAX];
    char val[OB_APPLE_ACCEPT_TEXT_LEN + 1];
    const char *why;
    u32 n;

    if (!a) {
        ui_log(UIL_WARN, "apple", "no Apple-entry change is on offer");
        return;
    }
    n = ob_menu_accept_vars(a, vars, val, sizeof val, &why);
    if (!n) {
        ui_log(UIL_WARN, "apple", why ? why : "nothing to write");
        return;
    }
    if (menu_commit("Apple entries accepted", vars, n))
        ui_log(UIL_INFO, "apple", "accepted: start again after the next restart, the window then follows the live set");
}

/* D (make the selected entry the default) and A (autoboot on / off): the only writes of the Boot page */
UI_STATIC void menu_action(enum ob_action a)
{
    struct ob_entry oe[UI_ENTRIES];
    struct nvb_var vars[NVB_VARS_MAX];
    char vbuf[NVB_VARS_MAX][OB_NV_VALUE_MAX + 1], what[64];
    const char *why;
    const struct ob_settings *s = menu_settings();
    u32 n;

    menu_entries(oe);
    n = ob_menu_action_vars(a, &oe[ui_m.sel], s, vars, vbuf, NVB_VARS_MAX, &why);
    if (!n) {
        ui_log(UIL_WARN, "boot", why ? why : "nothing to write");
        return;
    }
    if (a == OBA_MAKE_DEFAULT) {
        cpy(what, "default ", sizeof what);
        cat(what, ui_m.entries[ui_m.sel].name, sizeof what);
    } else {
        cpy(what, s->autoboot ? "autoboot off" : "autoboot on", sizeof what);
    }
    menu_commit(what, vars, n);
}

/* Starting an entry that boots firmware clears the failure counter first (one write); refused or failed, the start goes on and the log says so. */
UI_STATIC void menu_start_clears_lastfail(void)
{
    struct nvb_var vars[NVB_VARS_MAX];
    char vbuf[NVB_VARS_MAX][OB_NV_VALUE_MAX + 1];
    const char *why;
    u32 n = ob_menu_action_vars(OBA_START, NULL, menu_settings(), vars, vbuf, NVB_VARS_MAX, &why);

    if (n)
        menu_commit("failure counter cleared", vars, n);
}

static u8 g_pre[8]; /* row values before the action being handled */

UI_STATIC u8 row_value(int r)
{
    const struct ui_settings *s = &ui_m.set;
    switch (r) {
        case 1: return s->timeout_idx;
        case 2: return s->remember;
        case 3: return s->holdkey;
        case 4: return s->usb_mode;
        case 5: return s->log_level;
        case 6: return s->timestamps;
    }
    return 0;
}

UI_STATIC void snap_pre(void)
{
    for (int r = 0; r < 8; r++)
        g_pre[r] = row_value(r);
}

/* "unsaved" counts the FIELDS that differ from their value at the last save/reset, not the number of actions */
UI_STATIC void changed(int row, bool live)
{
    struct ui_settings *st = &ui_m.set;
    if (!live && row == 1)
        st->timeout_dirty = 1;
    if (!live && row >= 0 && row < 8) {
        u8 bit = (u8)(1u << row);
        if (!(st->chg_mask & bit)) {
            if (row_value(row) != g_pre[row]) {
                st->chg_mask |= bit;
                st->orig[row] = g_pre[row];
                st->unsaved++;
            }
        } else if (row_value(row) == st->orig[row]) {
            st->chg_mask &= (u8)~bit;
            if (st->unsaved)
                st->unsaved--;
        }
        dirty_set_footer();
    }
    dirty_set_row(row);
}

static const u8 kbl_pct[4] = {0, 30, 60, 100};

UI_STATIC void kbl_set(int idx)
{
    if (idx < 0 || idx > 3)
        return;
    ui_m.set.kbl_idx = (u8)idx;
    ui_kbl_apply(kbl_pct[idx]);
    ui_dirty((struct ui_rect){636, 520, 3388, 700});
}

UI_STATIC void settings_change(int row, int dir)
{
    struct ui_settings *st = &ui_m.set;
    snap_pre();
    switch (row) {
        case 3: st->holdkey = !st->holdkey; changed(3, false); break;
        case 0: default_hint(); break;
        case 1: {
            int v = st->timeout_idx + dir;
            st->timeout_idx = (u8)(v < 0 ? 0 : v > 3 ? 3 : v);
            changed(1, false);
            break;
        }
        case 2: st->remember = !st->remember; changed(2, false); break;
        case 4: {
            int v = st->usb_mode + dir;
            st->usb_mode = (u8)(v < 0 ? 0 : v > 2 ? 2 : v);
            changed(4, false);
            break;
        }
        case 5: {
            int idx = 3 - st->log_level + dir;
            idx = idx < 0 ? 0 : idx > 3 ? 3 : idx;
            st->log_level = (u8)(3 - idx);
            apply_log_level();
            changed(5, true);
            break;
        }
        case 6: st->timestamps = !st->timestamps; changed(6, true); break;
        default: break;
    }
}

UI_STATIC void settings_reset(void)
{
    struct ui_settings *st = &ui_m.set;
    st->timeout_idx = 0;
    st->timeout_dirty = 1; /* an explicit reset of the timeout row: Save then deletes the stored value */
    st->holdkey = 1;
    st->remember = 1;
    st->usb_mode = 0;
    st->log_level = UIL_INFO;
    st->timestamps = 1;
    st->unsaved = 0;
    st->chg_mask = 0;
    apply_log_level();
    ui_dirty_all();
}

UI_STATIC void settings_save(void)
{
    static const u8 secs[4] = {0, 5, 10, 30};
    struct nvb_var vars[NVB_VARS_MAX];
    char vbuf[NVB_VARS_MAX][OB_NV_VALUE_MAX + 1];
    const char *why;
    u32 n;

    if (!ui_m.set.timeout_dirty) { /* the row shows what is stored (or the nearest choice): nothing was asked for, nothing is written */
        ui_log(UIL_INFO, "settings", "timeout unchanged, nothing written");
        ui_m.set.unsaved = 0;
        ui_m.set.chg_mask = 0;
        dirty_set_footer();
        return;
    }
    n = ob_menu_timeout_vars(secs[ui_m.set.timeout_idx & 3], menu_settings(), vars, vbuf, NVB_VARS_MAX, &why);
    if (!n) {
        ui_log(UIL_WARN, "settings", why);
        return;
    }
    if (menu_commit("timeout", vars, n)) {
        ui_m.set.timeout_dirty = 0;
        ui_m.set.unsaved = 0;
        ui_m.set.chg_mask = 0;
        dirty_set_footer();
    }
}

UI_STATIC void settings_activate(int ctl)
{
    struct ui_settings *st = &ui_m.set;
    snap_pre();
    if (ctl >= UICTL_KBL0 && ctl < UICTL_KBL0 + 4) {
        if (st->cat == 3)
            kbl_set(ctl - UICTL_KBL0); /* live: no save, no reboot */
        return;
    }
    bool is_control = ctl >= UICTL_ROW0 || (ctl >= UICTL_TIMEOUT0 && ctl <= UICTL_TEXT);
    if (is_control && st->cat != 1)
        return; /* controls of the Boot category are not on screen in the other categories */
    if (ctl >= UICTL_CAT0 && ctl < UICTL_CAT0 + 6) {
        st->cat = (u8)ctl;
        ui_dirty_all();
    } else if (ctl >= UICTL_ROW0 && ctl < UICTL_ROW0 + UI_SET_ROWS) {
        set_focus(ctl - UICTL_ROW0);
    } else if (ctl >= UICTL_TIMEOUT0 && ctl < UICTL_TIMEOUT0 + 4) {
        set_focus(1);
        st->timeout_idx = (u8)(ctl - UICTL_TIMEOUT0);
        changed(1, false);
    } else if (ctl >= UICTL_USB0 && ctl < UICTL_USB0 + 3) {
        set_focus(4);
        st->usb_mode = (u8)(ctl - UICTL_USB0);
        changed(4, false);
    } else if (ctl >= UICTL_LOG0 && ctl < UICTL_LOG0 + 4) {
        set_focus(5);
        st->log_level = (u8)(3 - (ctl - UICTL_LOG0));
        apply_log_level();
        changed(5, true);
    } else if (ctl == UICTL_REMEMBER) {
        set_focus(2);
        settings_change(2, 0);
    } else if (ctl == UICTL_TS) {
        set_focus(6);
        settings_change(6, 0);
    } else if (ctl == UICTL_HOLD) {
        set_focus(3);
        settings_change(3, 0);
    } else if (ctl == UICTL_DROPDOWN) {
        set_focus(0);
        default_hint();
    } else if (ctl == UICTL_TEXT) {
        set_focus(7);
    } else if (ctl == UICTL_SAVE) {
        settings_save();
    } else if (ctl == UICTL_RESET) {
        settings_reset();
    }
}

UI_STATIC void key_settings(const struct ui_event *e)
{
    int f = ui_m.set.focus;
    if (ui_m.set.cat == 3 && (e->key == UIK_LEFT || e->key == UIK_RIGHT)) {
        int v = ui_m.set.kbl_idx + (e->key == UIK_LEFT ? -1 : 1);
        kbl_set(v < 0 ? 0 : v > 3 ? 3 : v);
        return;
    }
    if (ui_m.set.cat != 1 && e->key != UIK_CHAR)
        return;
    switch (e->key) {
        case UIK_UP:
        case UIK_DOWN: {
            set_focus(f + (e->key == UIK_UP ? -1 : 1));
            break;
        }
        case UIK_LEFT: settings_change(f, -1); break;
        case UIK_RIGHT: settings_change(f, 1); break;
        case UIK_ENTER:
            if (f == 7)
                ui_log(UIL_INFO, "settings", "text editing not available yet");
            else
                settings_change(f, 1);
            break;
        case UIK_CHAR:
            if ((u8)e->mods == 's' || (u8)e->mods == 'S')
                settings_save();
            break;
    }
}

UI_STATIC void evcpy(struct ui_event *d, const struct ui_event *s)
{
    d->type = s->type;
    d->key = s->key;
    d->mods = s->mods;
    d->dx = s->dx;
    d->dy = s->dy;
    d->buttons = s->buttons;
    d->wheel = s->wheel;
}

UI_BX int ui_event_push(const struct ui_event *e)
{
    int dropped = 0;
    if (g_qcount == 64) {
        g_qhead = (g_qhead + 1) % 64;
        g_qcount--;
        dropped = 1;
    }
    evcpy(&g_q[(g_qhead + g_qcount) % 64], e);
    g_qcount++;
    return dropped;
}

UI_BX u32 ui_event_pending(void) { return g_qcount; }

UI_STATIC void set_page(u8 page)
{
    if (page == ui_m.page)
        return;
    ui_m.prev_page = ui_m.page;
    ui_m.page = page;
    if (page == UIP_SETTINGS)
        menu_refresh(); /* the timeout row shows what NVRAM holds now */
    if (page == UIP_LOGS && ui_m.log_follow)
        logs_follow_top(ui_log_visible_count()); /* records arrived while another page was shown */
    ui_dirty_all();
}

UI_STATIC void move_sel(int dir)
{
    int s = ui_m.sel;
    for (;;) {
        s += dir;
        if (s < 0 || s >= UI_ENTRIES)
            return; /* no wrap */
        if (ui_m.entries[s].enabled)
            break;
    }
    ui_m.sel = (u8)s;
    ui_dirty_selection();
}

UI_STATIC void dirty_countdown(void) { ui_dirty((struct ui_rect){2100, 1255, 2800, 1335}); }

/* Default: nothing takes over. The EFI/Windows code overrides this (strong definition) to start its loader. */
__attribute__((weak)) UI_BX int ui_boot_hook(int idx)
{
    (void)idx;
    return -1;
}

UI_BX void ui_entry_name(int idx, const char *name)
{
    if (idx < 0 || idx >= UI_ENTRIES || !name)
        return;
    cpy(ui_m.entries[idx].name, name, sizeof(ui_m.entries[idx].name));
    menu_refresh();
    if (ui_m.page == UIP_BOOT)
        ui_dirty_selection();
}

UI_BX void ui_entry_esp(int idx, const u8 esp[16])
{
    if (idx < 0 || idx >= UI_ENTRIES || !esp)
        return;
    for (int b = 0; b < 16; b++)
        ui_m.entries[idx].esp[b] = esp[b];
    menu_refresh();
    if (ui_m.page == UIP_BOOT)
        ui_dirty_selection();
}

UI_BX void ui_entry_set(int idx, int enabled, const char *sub)
{
    if (idx < 0 || idx >= UI_ENTRIES)
        return;
    ui_m.entries[idx].enabled = enabled ? 1 : 0;
    if (sub)
        cpy(ui_m.entries[idx].sub, sub, sizeof(ui_m.entries[idx].sub));
    if (!enabled && ui_m.sel == idx)
        ui_m.sel = (u8)menu_first(); /* never leave the highlight on a disabled entry */
    menu_refresh();
    if (ui_m.page == UIP_BOOT)
        ui_dirty_selection();
}

UI_STATIC void boot_entry(int idx)
{
    if (idx == UIB_OPTIONS) {
        set_page(UIP_SETTINGS);
        return;
    }
    if (idx < 0 || idx >= UI_ENTRIES || !ui_m.entries[idx].enabled) {
        ui_log(UIL_WARN, "boot", "this entry is not available");
        return;
    }
    if (idx != UIB_MAC)
        menu_start_clears_lastfail();
    if (ui_boot_hook(idx) != 0)
        ui_log(UIL_WARN, "boot", "this entry cannot be started here");
}

/* The one timer: uefi_launch.c's autoboot launch time, shown here ("Starting <entry> in N s"); this file starts nothing by itself. */
__attribute__((weak)) UI_BX bool ui_boot_countdown(u32 *left_ms, u32 *total_ms)
{
    (void)left_ms; (void)total_ms;
    return false;
}

UI_BX void ui_countdown_tick(u32 now)
{
    u32 left_ms = 0, total_ms = 0;
    u8 total = 0, left = 0;

    (void)now;
    if (ui_boot_countdown(&left_ms, &total_ms)) {
        total = (u8)((total_ms + 999) / 1000);
        left = (u8)((left_ms + 999) / 1000);
    }
    if (total == ui_m.autoboot_total && left == ui_m.autoboot_left)
        return;
    ui_m.autoboot_total = total;
    ui_m.autoboot_left = left;
    if (ui_m.page == UIP_BOOT)
        dirty_countdown();
}

UI_BX void ui_usb_media_detached(void)
{
    static const u8 none[16];

    ui_entry_name(UIB_USB, "USB");
    ui_entry_esp(UIB_USB, none); /* a medium that comes back is a different one until it says its GUID */
    ui_entry_set(UIB_USB, 0, "no boot medium");
}

UI_BX bool ui_hold_key_seen(void)
{
    return g_hold_key_seen;
}

UI_STATIC void key_boot(u8 k, const struct ui_event *e)
{
    switch (k) {
        case UIK_SPACE:
            if (ui_m.autoboot_total) {
                ui_m.autoboot_total = 0;
                ui_m.autoboot_left = 0;
                dirty_countdown();
                ui_log(UIL_INFO, "boot", "Space: menu");
            }
            break;
        case UIK_CHAR:
            if ((u8)e->mods == 'o' || (u8)e->mods == 'O')
                set_page(UIP_SETTINGS);
            else if ((u8)e->mods == 'd' || (u8)e->mods == 'D')
                menu_action(OBA_MAKE_DEFAULT);
            else if ((u8)e->mods == 'a' || (u8)e->mods == 'A')
                menu_action(OBA_TOGGLE_AUTOBOOT);
            else if ((u8)e->mods == 'c' || (u8)e->mods == 'C')
                menu_accept_apple();
            break;
        case UIK_LEFT:
            move_sel(-1);
            break;
        case UIK_RIGHT:
            move_sel(1);
            break;
        case UIK_ENTER:
            boot_entry(ui_m.sel);
            break;
    }
}

UI_STATIC void key_global(u8 k)
{
    switch (k) {
        case UIK_F1: set_page(UIP_BOOT); break;
        case UIK_F2: set_page(UIP_LOGS); break;
        case UIK_F3: set_page(UIP_SYSTEM); break;
        case UIK_F4: set_page(UIP_SETTINGS); break;
        case UIK_TAB:
            set_page(ui_m.page == UIP_INIT || ui_m.page == UIP_BOOT ? UIP_LOGS :
                     ui_m.page == UIP_LOGS ? UIP_SYSTEM :
                     ui_m.page == UIP_SYSTEM ? UIP_SETTINGS : UIP_BOOT);
            break;
        case UIK_ESC:
            if (ui_m.page != UIP_BOOT && ui_m.page != UIP_INIT)
                set_page(ui_m.prev_page == ui_m.page ? UIP_BOOT : ui_m.prev_page);
            break;
    }
}

/* The finger flattens while it presses, so the pointer drifts in the instant of a click: a press hits where the pointer was
 * ~100 ms earlier. */
static struct { s16 x, y; u32 t; } g_ph[8];

UI_STATIC void ptr_hist_push(void)
{
    g_ph[g_phn & 7].x = ui_m.ptr_x;
    g_ph[g_phn & 7].y = ui_m.ptr_y;
    g_ph[g_phn & 7].t = ui_clock_ms();
    g_phn++;
}

UI_STATIC void ptr_press_pos(int *x, int *y)
{
    u32 now = ui_clock_ms();
    *x = ui_m.ptr_x;
    *y = ui_m.ptr_y;
    u32 best = 0;
    bool found = false;
    for (int i = 0; i < 8 && i < g_phn; i++) {
        s32 age = (s32)(now - g_ph[i].t);
        if (age >= 100 && age < 20000 && (!found || (u32)age < best)) { /* the newest entry that is at least 100 ms old */
            best = (u32)age;
            found = true;
            *x = g_ph[i].x;
            *y = g_ph[i].y;
        }
    }
}

UI_STATIC void logs_click(int h)
{
    u32 vc = ui_log_visible_count();
    if (h == 1) { /* Follow toggle */
        if (ui_m.log_follow) {
            ui_m.log_follow = 0;
        } else {
            ui_m.log_follow = 1;
            ui_m.log_sel = -1;
            logs_follow_top(vc);
        }
        ui_dirty((struct ui_rect){1960, 150, 2200, 250});
        dirty_list();
        dirty_log_counters();
    } else if (h >= 10 && h < 14) { /* level checkboxes: Error, Warning, Info, Debug */
        static const u8 lvs[4] = {UIL_ERROR, UIL_WARN, UIL_INFO, UIL_DEBUG};
        ui_m.level_mask ^= (u8)(1u << lvs[h - 10]);
        logs_refilter();
        dirty_log_counters();
        dirty_log_sidebar();
    } else if (h >= 20 && h < 30) { /* source checkboxes */
        char names[10][8];
        u32 counts[10];
        int ns = ui_log_sources(names, counts, 10);
        if (h - 20 < ns) {
            const char *n = names[h - 20];
            int at = -1;
            for (int i = 0; i < ui_m.nhidden; i++) {
                int same = 1;
                for (int b = 0; b < 8; b++)
                    if (ui_m.src_hidden[i][b] != n[b])
                        same = 0;
                if (same)
                    at = i;
            }
            if (at >= 0) {
                for (int i = at; i + 1 < ui_m.nhidden; i++)
                    for (int b = 0; b < 8; b++)
                        ui_m.src_hidden[i][b] = ui_m.src_hidden[i + 1][b];
                ui_m.nhidden--;
            } else if (ui_m.nhidden < 8) {
                for (int b = 0; b < 8; b++)
                    ui_m.src_hidden[ui_m.nhidden][b] = n[b];
                ui_m.nhidden++;
            }
            logs_refilter();
            dirty_log_counters();
            dirty_log_sidebar();
        }
    } else if (h == 40) { /* Clear buffer */
        ui_m.log_count = 0;
        ui_m.log_head = 0;
        ui_m.log_dropped = 0;
        ui_m.log_top = 0;
        ui_m.log_sel = -1;
        ui_log(UIL_INFO, "logs", "buffer cleared");
        logs_refilter();
        dirty_list();
        dirty_log_counters();
        dirty_log_sidebar();
    } else if (h == 41) { /* Pause / Resume */
        ui_m.paused = !ui_m.paused;
        dirty_log_counters();
        dirty_log_sidebar();
    } else if (h >= 100 && h < 100 + UI_LOG_ROWS) { /* a log row: select it and stop following */
        s32 k = ui_m.log_top + (h - 100);
        if (k < (s32)vc) {
            ui_m.log_follow = 0;
            ui_m.log_sel = (s16)k;
            dirty_list();
            dirty_log_counters();
        }
    }
}

UI_STATIC void pointer_click(int x, int y)
{
    int tab = ui_m.page == UIP_INIT ? -1 : ui_chrome_tab_hit(x, y);
    if (tab >= 0) {
        key_global((u8)(UIK_F1 + tab)); /* the tab strip works like F1..F4 */
        return;
    }
    if (ui_m.page == UIP_SETTINGS) {
        settings_activate(ui_settings_hit(x, y));
    } else if (ui_m.page == UIP_BOOT) {
        int h = ui_boot_hit(x, y);
        if (h >= 0 && h < UI_ENTRIES) {
            if (ui_m.entries[h].enabled && ui_m.sel != h) { /* a click only selects: starting needs the arrow or the button */
                ui_m.sel = (u8)h;
                ui_dirty_selection();
            }
        } else if (h >= 10 && h < 10 + UI_ENTRIES) {
            boot_entry(h - 10);
        } else if (h == 20) {
            boot_entry(ui_m.sel);
        }
    } else if (ui_m.page == UIP_LOGS) {
        if (ui_logs_search_hit(x, y)) {
            if (!ui_m.search_active) {
                ui_m.search_active = 1;
                ui_dirty((struct ui_rect){2200, 160, 2736, 236});
            }
        } else {
            logs_click(ui_logs_hit(x, y));
        }
    }
}

UI_BX void ui_step(void)
{
    while (g_qcount) {
        struct ui_event e;
        evcpy(&e, &g_q[g_qhead]);
        g_qhead = (g_qhead + 1) % 64;
        g_qcount--;
        if (e.type == UIE_KEY) {
            u8 before = ui_m.page;
            if (e.key == UIK_SPACE)
                g_hold_key_seen = true; /* the menu key counts on every page, Init included: the wait is over once the policy sees it */
            if (ui_m.page == UIP_LOGS && ui_m.search_active) {
                key_logs(&e); /* the search box owns Esc / Enter / typing */
                continue;
            }
            if (ui_m.page == UIP_SETTINGS && e.key == UIK_TAB) {
                ui_m.set.cat = (u8)((ui_m.set.cat + 1) % 6); /* Tab cycles the category here, not the page */
                ui_dirty_all();
                continue;
            }
            key_global(e.key);
            if (ui_m.page == before && ui_m.page == UIP_BOOT)
                key_boot(e.key, &e);
            else if (ui_m.page == before && ui_m.page == UIP_LOGS)
                key_logs(&e);
            else if (ui_m.page == before && ui_m.page == UIP_SETTINGS)
                key_settings(&e);
            else if (ui_m.page == before && ui_m.page == UIP_SYSTEM && e.key == UIK_CHAR &&
                     ((u8)e.mods == 'r' || (u8)e.mods == 'R')) {
                ui_status_force_refresh();
                ui_dirty_all();
            }
        } else if (e.type == UIE_PTR) {
            int x = ui_m.ptr_x + e.dx, y = ui_m.ptr_y + e.dy;
            if (ui_m.ptr_active)
                ui_dirty((struct ui_rect){(s16)(ui_m.ptr_x - 12), (s16)(ui_m.ptr_y - 12), (s16)(ui_m.ptr_x + 40), (s16)(ui_m.ptr_y + 64)});
            ui_m.ptr_x = (s16)(x < 0 ? 0 : (x > UI_W - 1 ? UI_W - 1 : x));
            ui_m.ptr_y = (s16)(y < 0 ? 0 : (y > UI_H - 1 ? UI_H - 1 : y));
            bool pressed = (e.buttons & 1) && !(ui_m.ptr_buttons & 1);
            ui_m.ptr_buttons = e.buttons;
            ui_m.ptr_active = 1;
            ui_dirty((struct ui_rect){(s16)(ui_m.ptr_x - 12), (s16)(ui_m.ptr_y - 12), (s16)(ui_m.ptr_x + 40), (s16)(ui_m.ptr_y + 64)});
            if (pressed) {
                int px, py;
                ptr_press_pos(&px, &py);
                pointer_click(px, py);
            }
            if (e.dx || e.dy)
                ptr_hist_push();
        }
    }
}

/* ------------------------------------------------------------------ stages / status */

UI_BX u32 ui_last_progress_ms(void) { return g_last_progress_ms; }

UI_BX void ui_stage_detail(int id, const char *detail)
{
    if (id >= 0 && id < UI_STAGES)
        cpy(ui_m.stages[id].detail, detail, sizeof(ui_m.stages[id].detail));
}

UI_BX void ui_stage(int id, int state)
{
    if (id < 0 || id >= UI_STAGES)
        return;
    struct ui_stage *st = &ui_m.stages[id];
    if (st->state == state)
        return;
    u32 now = ui_clock_ms();
    g_last_progress_ms = now;
    if (state == 1)
        g_stage_t0[id] = now;
    if (state == 2 && st->state == 1) {
        u32 ms = now - g_stage_t0[id];
        char *o = utoa(ms > 999999 ? 999999 : ms, st->dt);
        *o++ = ' ';
        *o++ = 'm';
        *o++ = 's';
        *o = 0;
    }
    st->state = (u8)state;
    ui_dirty_stage(id);
    ui_fallback_stage(id, state);
    /* Stage milestones duplicate the checkpoint lines, so they are DEBUG (hidden by default, 'L' shows them);
     * otherwise they push the real events out of the "Latest events" panel. Failures stay ERROR. */
    if (state >= 2)
        ui_log(state == 3 ? UIL_ERROR : UIL_DEBUG, "boot", st->name);
}

/* One log line per old checkpoint id: source tag, level, text. Unknown ids log nothing; so do 70..199, the progress ids of the USB host controller's
 * bring-up (openboot_xhci.c): a bare "USB1 checkpoint N" says nothing on the screen, and the link's real events are logged by usb_ev.c. */
UI_STATIC void checkpoint_log(int id)
{
    const char *src = "boot", *t = 0;
    enum ui_level lv = UIL_INFO;
    switch (id) {
        case 0: src = "sptm"; t = "SPTM chain complete \xc2\xb7 framebuffer mapped"; break;
        case 1: src = "usb"; t = "DWC3 detected (GSNPSID ok)"; break;
        case 2: src = "pmgr"; t = "PMGR common mapped"; break;
        case 3: src = "pmgr"; t = "PMGR ATC mapped"; break;
        case 4: src = "atc"; t = "ATC PHY mapped"; break;
        case 5: src = "atc"; t = "Pipehandler mapped"; break;
        case 6: src = "usb"; t = "DWC3 MMIO mapped"; break;
        case 7: src = "dart"; t = "DART SID1 ready"; break;
        case 10: src = "pmgr"; t = "FAB0 PIOGW active"; break;
        case 11: src = "pmgr"; t = "FAB3 SOC active"; break;
        case 12: src = "pmgr"; t = "ATC0 COMMON active"; break;
        case 13: src = "pmgr"; t = "ATC0 PHYMXWRAP active"; break;
        case 14: src = "pmgr"; t = "ATC0 DP0 active"; break;
        case 15: src = "pmgr"; t = "ATC0 DP1 active"; break;
        case 16: src = "pmgr"; t = "ATC0 DP2 active"; break;
        case 17: src = "pmgr"; t = "ATC0 DP3 active"; break;
        case 18: src = "pmgr"; t = "ATC0 USB AON active"; break;
        case 19: src = "pmgr"; t = "ATC0 USB active"; break;
        case 20: src = "dart"; t = "DART page tables active"; break;
        case 21: src = "dart"; t = "35 DMA pages mapped"; break;
        case 27: src = "usb"; t = "KIS debug channel up, waiting for host"; break;
        case 32: src = "usb"; t = "DWC3 core reset complete"; break;
        case 33: src = "usb"; t = "DWC3 scratchpad active"; break;
        case 34: src = "usb"; t = "DWC3 event buffer active"; break;
        case 35: src = "usb"; t = "DWC3 EP0 ready"; break;
        case 36: src = "usb"; t = "DWC3 CDC endpoints ready"; break;
        case 37: src = "usb"; t = "DWC3 DCTL RUN active"; break;
        case 38: src = "usb"; t = "DWC3 init failed"; lv = UIL_ERROR; break;
        case 39: src = "usb"; t = "DWC3 init entered"; break;
        case 48: src = "hpm"; t = "HPM power state ACTIVE"; break;
        case 49: src = "hpm"; t = "HPM debug USB enabled"; break;
        case 50: src = "hpm"; t = "HPM power-up failed"; lv = UIL_ERROR; break;
        case 51: src = "hpm"; t = "HPM debug USB failed"; lv = UIL_ERROR; break;
        case 52: src = "hpm"; t = "HPM register write failed"; lv = UIL_ERROR; break;
        case 53: src = "hpm"; t = "HPM reply length timeout"; lv = UIL_ERROR; break;
        case 54: src = "hpm"; t = "HPM reply data timeout"; lv = UIL_ERROR; break;
        case 55: src = "hpm"; t = "HPM final status failed"; lv = UIL_ERROR; break;
        case 56: src = "hpm"; t = "HPM empty reply"; lv = UIL_ERROR; break;
        case 58: src = "debug"; t = "reply sent"; lv = UIL_DEBUG; break;
        case 59: src = "usb"; t = "first byte received"; lv = UIL_DEBUG; break;
        case 60: src = "usb"; t = "bulk OUT arm failed"; lv = UIL_ERROR; break;
        case 61: src = "usb"; t = "bulk OUT armed"; lv = UIL_DEBUG; break;
        default: return;
    }
    ui_log(lv, src, t);
}

/* Legacy checkpoint ids -> Init stages. */
UI_BX void ui_stage_from_checkpoint(int id)
{
    checkpoint_log(id);
    switch (id) {
        case 0:
            ui_stage_detail(0, "SPTM chain complete");
            ui_stage(0, 2);
            ui_stage_detail(1, "1885 pages mapped");
            ui_stage(1, 2);
            ui_stage_detail(2, "n/a in this image");
            ui_stage(2, 2);
            ui_st.valid |= (1u << UIS_SPTM) | (1u << UIS_DISPLAY);
            ui_st.sptm_online = 1;
            ui_st.fb_w = UI_W;
            ui_st.fb_h = UI_H;
            break;
        case 2: case 3: case 4: case 5: case 6: case 10: case 11: case 12: case 13: case 14: case 15: case 16:
        case 17: case 18:
            ui_stage_detail(3, "PMGR \xc2\xb7 ATC0 \xc2\xb7 USB");
            ui_stage(3, 1);
            break;
        case 19:
            ui_stage(3, 1);
            ui_stage(3, 2);
            break;
        case 7: case 20:
            ui_stage_detail(4, "SID1 \xc2\xb7 SPTM cooperative DMA");
            ui_stage(4, 1);
            break;
        case 21:
            ui_stage(4, 1);
            ui_stage(4, 2);
            break;
        case 48: case 49: case 1:
            ui_stage_detail(5, "DWC3 \xc2\xb7 HPM DVEn 0x646");
            ui_stage(5, 1);
            break;
        case 27: /* the debug channel is up: the hardware is ready. A host is optional (standalone use). */
            ui_stage_detail(5, "listening \xc2\xb7 no host needed");
            ui_stage(5, 2);
            ui_stage_detail(6, "debug host optional");
            ui_stage(6, 2);
            ui_stage(7, 2);
            ui_st.valid |= (1u << UIS_USB) | (1u << UIS_INPUT);
            ui_st.usb_state = 0; /* listening, nobody attached yet */
            ui_st.input_mask = 0;
            ui_boot_ready();
            break;
        case 38: case 50: case 51: case 52: case 53: case 54: case 55: case 56:
            ui_stage(5, 3);
            break;
        case 57: /* NOP received: the host is talking to us */
            if (!g_first_nop) {
                g_first_nop = true; /* host attached: only the status changes, the Boot page is already up */
                ui_log(UIL_INFO, "usb", "host attached \xc2\xb7 first request received");
                ui_st.valid |= (1u << UIS_USB) | (1u << UIS_INPUT);
                ui_st.usb_state = 1;
                ui_st.input_mask = 1;
                if (ui_m.page == UIP_BOOT)
                    ui_dirty((struct ui_rect){1200, 1480, 3000, 1680}); /* the status rail */
            }
            break;
        default:
            break;
    }
}

UI_BX void ui_boot_ready(void)
{
    if (ui_m.page == UIP_INIT) {
        set_page(UIP_BOOT);
    }
}

UI_BX char *ui_status_text(int field, char *out, int cap)
{
    char t[24];
    char *o = t;
    if (field < 0 || field >= UIS_FIELDS || !(ui_st.valid & (1u << field))) {
        cpy(out, "n/a", cap);
        return out;
    }
    switch (field) {
        case UIS_SPTM:
            o = t;
            cpy(t, ui_st.el2 ? "OpenBoot" : ui_st.sptm_online ? "Online" : "Offline", sizeof(t));
            break;
        case UIS_CPUS:
            o = utoa(ui_st.cpus_online, t);
            *o++ = ' ';
            *o++ = '/';
            *o++ = ' ';
            o = utoa(ui_st.cpus_total, o);
            *o = 0;
            break;
        case UIS_USB:
            cpy(t, ui_st.usb_state ? "Connected" : ui_st.el2 ? "Listening" : "Down", sizeof(t));
            break;
        case UIS_INPUT:
            cpy(t, ui_st.input_mask > 1 ? "Host + local" :
                       (ui_st.input_mask & 1) || !ui_st.el2 ? "Host only" : "Local startup",
                sizeof(t));
            break;
        case UIS_DISPLAY:
            o = utoa(ui_st.fb_w, t);
            *o++ = (char)0xC3;
            *o++ = (char)0x97; /* U+00D7 */
            o = utoa(ui_st.fb_h, o);
            *o = 0;
            break;
    }
    cpy(out, t, cap);
    return out;
}
