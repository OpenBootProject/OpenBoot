// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host harness: fake framebuffer + scripted painter around the real ui_gfx.c (UI_HOST build). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ob_menu.h"
#include "ui.h"
#include "ui_assets.h"

bool sptm_boot;
bool ui_board_max __attribute__((weak)); /* ui_fallback.c has the real one; not every library here links it */
void el2_diag_mark(u32 stage, u64 arg, u64 aux) { (void)stage; (void)arg; (void)aux; }
void openboot_usb_start(void) {}
void openboot_usb_tick(u32 now_ms) { (void)now_ms; }
u64 openboot_usb_info(u32 selector) { (void)selector; return 0; }

#define FBW 3456
#define FBH 2234
static u32 fbmem[FBW * FBH];
static u64 writes, ticks, store_rows;
static bool freeze_ticks;

struct uih_cmd { int op; int a[9]; char s[128]; };
enum { OP_FILL = 1, OP_FILLA, OP_RRECT, OP_RING, OP_VGRAD, OP_TEXT, OP_SHADOW };
static struct uih_cmd script[256];
static int nscript;

u64 ui_ticks(void) { return ticks; }
#ifdef UI_GOLDEN
int uih_dirty_sel_calls, uih_dirty_log_calls, uih_dirty_stage_calls;
#endif
void ui_host_count_store(u32 words) { writes += words; if (!freeze_ticks) ticks += words; store_rows++; }

static struct ui_rect R(const int *a) { return (struct ui_rect){a[0], a[1], a[2], a[3]}; }

#ifndef UI_GOLDEN
void ui_paint_current(void)
{
    for (int i = 0; i < nscript; i++) {
        const struct uih_cmd *c = &script[i];
        switch (c->op) {
            case OP_FILL: ui_fill(R(c->a), c->a[4]); break;
            case OP_FILLA: ui_fill_a(R(c->a), c->a[4], c->a[5]); break;
            case OP_RRECT: ui_rrect(R(c->a), c->a[4], c->a[5], c->a[6]); break;
            case OP_RING: ui_rrect_ring(R(c->a), c->a[4], c->a[5], c->a[6], c->a[7]); break;
            case OP_VGRAD: ui_vgrad_rrect(R(c->a), c->a[4], c->a[5], c->a[6]); break;
            case OP_TEXT: ui_text(c->a[0], c->a[1], c->a[2], c->a[3], c->s, c->a[4]); break;
            case OP_SHADOW: ui_shadow(R(c->a), c->a[4], c->a[5], c->a[6]); break;
        }
    }
}
#endif

#ifdef UI_GOLDEN
extern u32 ui_budget_us, ui_enable;
void uih_exc_set(u64 count, u64 esr, u64 elr, u64 far, u64 spsr);
void uih_mtp_set(u32 st, u32 kbd, u32 touch);
#endif
void uih_nv_reset(void);
static u32 lt_on, lt_left_ms, lt_total_ms; /* the fake launch timer (ui_boot_countdown below) */

void uih_reset(void)
{
    lt_on = 0;
    uih_nv_reset();
#ifdef UI_GOLDEN
    ui_budget_us = 4000; /* tests (test_proto) change these globals; every test starts from the defaults */
    ui_enable = 1;
    uih_exc_set(0, 0, 0, 0, 0); /* no exception recorded */
    uih_mtp_set(1, 0, 0);
#endif
    for (size_t i = 0; i < (size_t)FBW * FBH; i++)
        fbmem[i] = 0xDEADBEEF;
    writes = ticks = store_rows = 0;
    nscript = 0;
    ui_gfx_init(fbmem, FBW, FBH, FBW, 32);
}
u32 *uih_fb(void) { return fbmem; }
u64 uih_writes(void) { return writes; }
u64 uih_store_rows(void) { return store_rows; }
void uih_clear_counts(void) { writes = ticks = store_rows = 0; }
void uih_freeze_ticks(int freeze) { freeze_ticks = freeze != 0; }
void uih_cmd(const struct uih_cmd *c) { if (nscript < 256) script[nscript++] = *c; }
void uih_clear_script(void) { nscript = 0; }
void uih_dirty(int x0, int y0, int x1, int y1) { ui_dirty((struct ui_rect){x0, y0, x1, y1}); }
void uih_dirty_all(void) { ui_dirty_all(); }
u32 uih_flush(u64 budget) { return ui_flush(budget); }
int uih_text_width(int font, const char *s) { return ui_text_width(font, s); }
int uih_font_ascent(int font) { return ui_fonts[font].ascent; }

/* ---- model accessors for ctypes tests ---- */
#ifndef UI_GOLDEN
extern int uih_dirty_sel_calls, uih_dirty_log_calls, uih_dirty_stage_calls;
#endif
u32 ui_host_ms;
void uih_model_reset(void) { ui_model_init(); uih_dirty_sel_calls = uih_dirty_log_calls = uih_dirty_stage_calls = 0; }
int uih_push_key(int key) { struct ui_event e = {UIE_KEY, (u8)key, 0, 0, 0, 0, 0}; return ui_event_push(&e); }
int uih_push_char(int ch) { struct ui_event e = {UIE_KEY, UIK_CHAR, (u16)ch, 0, 0, 0, 0}; return ui_event_push(&e); }
int uih_push_ptr(int dx, int dy, int btn) { struct ui_event e = {UIE_PTR, 0, 0, (s16)dx, (s16)dy, (u8)btn, 0}; return ui_event_push(&e); }
void uih_step(void) { ui_step(); }
void uih_diag_set(unsigned slot, const char *text) { ui_diag_set(slot, text); }
int uih_diag_get(unsigned slot, char *out) { const char *l = ui_diag_line(slot); unsigned n = 0; while (l[n]) { out[n] = l[n]; n++; } out[n] = 0; return (int)n; }
void uih_diag_tick(u32 ms) { ui_diag_tick(ms); }
void uih_log(int lv, const char *src, const char *msg) { ui_log((enum ui_level)lv, src, msg); }
int uih_log_get(unsigned i, char *src, char *msg) {
    const struct ui_log_rec *r = ui_log_get(i);
    if (!r) return -1;
    memcpy(src, r->src, 8); memcpy(msg, r->msg, UI_LOG_MSG);
    return r->level;
}
u32 uih_get(int what) {
    switch (what) {
        case 0: return ui_m.page;
        case 1: return ui_m.sel;
        case 2: return ui_m.set.timeout_idx;
        case 3: return (u32)ui_m.ptr_x;
        case 4: return (u32)ui_m.ptr_y;
        case 5: return ui_m.log_count;
        case 6: return ui_m.log_dropped;
        case 7: return ui_log_visible_count();
        case 8: return ui_event_pending();
        case 9: return uih_dirty_sel_calls;
        case 10: return uih_dirty_log_calls;
        case 11: return ui_m.entries[UIB_WIN].enabled;
        case 12: return ui_m.prev_page;
        case 13: return (u32)(s32)ui_m.default_idx;
        case 14: return ui_m.autoboot_set;
    }
    return 0;
}

/* ---- the menu's NVRAM links: settings the test sets, a writer that records its vars and answers what the test says ---- */
static struct ob_settings nv_set;
static bool nv_set_on, nv_win_on;
static u8 nv_win_esp[16];
static int nv_rc = UIW_OK, nv_calls;
static char nv_names[NVB_VARS_MAX][24], nv_values[NVB_VARS_MAX][OB_NV_VALUE_MAX + 1];
static u32 nv_n;

/* the Apple-entries accept state of the last window decision: a test sets it (uih_acc_set), the writer records the value written for ob-apple-accept in full */
static struct ob_accept nv_acc;
static bool nv_acc_on;
static char nv_acc_val[OB_APPLE_ACCEPT_TEXT_LEN + 2];
const struct ob_accept *ui_boot_accept(void) { return nv_acc_on ? &nv_acc : NULL; }
void uih_acc_set(int state)
{
    memset(&nv_acc, 0, sizeof nv_acc);
    nv_acc_on = state >= 0;
    nv_acc.state = (u8)(state < 0 ? 0 : state);
    nv_acc.why = "apple-entries";
    for (int i = 0; i < 16; i++)
        nv_acc.install_id[i] = (u8)(0x10 + i);
    for (int i = 0; i < 32; i++)
        nv_acc.live_sha[i] = (u8)(0x80 + i);
    nv_acc.ndiff = 1;
    nv_acc.line[0] = (struct apple_diff_line){.slot_index = 2, .kind = APPLE_CHANGED, .field = APPLE_F_LAST, .len = 8};
    nv_acc.line[0].old_v[0] = 0x23;
    nv_acc.line[0].new_v[0] = 0x13;
}
void uih_acc_val(char *out) { memcpy(out, nv_acc_val, sizeof nv_acc_val); }
void uih_show_accept(void) { ui_boot_show_accept(); }

const struct ob_settings *ui_boot_settings(void) { return nv_set_on ? &nv_set : NULL; }
bool ui_boot_win_esp(u8 esp[16])
{
    if (nv_win_on)
        memcpy(esp, nv_win_esp, 16);
    return nv_win_on;
}
int ui_settings_write(const struct nvb_var *vars, u32 n, char *why, u32 cap)
{
    nv_calls++;
    nv_n = n;
    for (u32 i = 0; i < n; i++) {
        if (!strcmp(vars[i].name, OB_APPLE_ACCEPT_NAME)) {
            memset(nv_acc_val, 0, sizeof nv_acc_val);
            strncpy(nv_acc_val, vars[i].value ? vars[i].value : "(delete)", sizeof nv_acc_val - 1);
        }
        strncpy(nv_names[i], vars[i].name, sizeof nv_names[i] - 1);
        strncpy(nv_values[i], vars[i].value ? vars[i].value : "(delete)", sizeof nv_values[i] - 1);
    }
    if (nv_rc != UIW_OK) {
        strncpy(why, "fake writer says no", cap - 1);
        return nv_rc;
    }
    for (u32 i = 0; i < n; i++) { /* what the writer's bank would read back as */
        const char *v = vars[i].value;

        if (!strcmp(vars[i].name, "ob-default")) {
            nv_set.has_default = v != NULL;
            nv_set.default_macos = v && !strcmp(v, "macos");
            if (v && !nv_set.default_macos)
                ob_guid_from_text(v + 4, 36, nv_set.default_esp);
        } else if (!strcmp(vars[i].name, "ob-autoboot")) {
            nv_set.autoboot = v && v[0] == '1';
        } else if (!strcmp(vars[i].name, "ob-timeout")) {
            nv_set.timeout_s = v ? (u8)atoi(v) : 0;
        } else if (!strcmp(vars[i].name, "ob-lastfail")) {
            nv_set.fail_count = nv_set.fail_code = 0;
        }
    }
    return UIW_OK;
}
/* has_default: 0 none, 1 esp (esp_text), 2 macos. A NULL esp_text with has_default 1 is the window's ESP. */
void uih_nv_cfg(int has_default, int autoboot, const char *esp_text, int fail_count)
{
    memset(&nv_set, 0, sizeof nv_set);
    nv_set_on = true;
    nv_set.has_default = has_default != 0;
    nv_set.default_macos = has_default == 2;
    if (has_default == 1)
        ob_guid_from_text(esp_text, 36, nv_set.default_esp);
    nv_set.autoboot = autoboot != 0;
    nv_set.fail_code = fail_count ? 4 : 0;
    nv_set.fail_count = (u8)fail_count;
}
void uih_nv_off(void) { nv_set_on = false; }
/* the stored ob-timeout, as NVRAM holds it before the model looks (a refresh follows, as any entry change gives) */
void uih_nv_timeout(int secs) { nv_set.timeout_s = (u8)secs; ui_entry_set(0, ui_m.entries[0].enabled, NULL); }
void uih_nv_win(const char *esp_text)
{
    nv_win_on = esp_text != NULL;
    if (esp_text)
        ob_guid_from_text(esp_text, 36, nv_win_esp);
}
void uih_nv_rc(int rc) { nv_rc = rc; nv_calls = 0; nv_n = 0; }
int uih_nv_calls(void) { return nv_calls; }
u32 uih_nv_nvars(void) { return nv_n; }
void uih_nv_var(u32 i, char *name, char *value) { memcpy(name, nv_names[i], 24); memcpy(value, nv_values[i], OB_NV_VALUE_MAX + 1); }
void uih_nv_reset(void) { nv_acc_on = false; memset(nv_acc_val, 0, sizeof nv_acc_val); nv_set_on = nv_win_on = false; nv_rc = UIW_OK; nv_calls = 0; nv_n = 0; }
void uih_entry_badge(int idx, char *out) { memcpy(out, ui_m.entries[idx].badge, 12); }
void uih_banner(char *out) { memcpy(out, ui_m.banner, sizeof ui_m.banner); }
void uih_entry_name(int idx, char *out) { memcpy(out, ui_m.entries[idx].name, 24); }
void uih_entry_esp(int idx, const char *esp_text) { u8 g[16]; ob_guid_from_text(esp_text, 36, g); ui_entry_esp(idx, g); }
int uih_hold_key_seen(void) { return ui_hold_key_seen(); }
void uih_status_set(u32 valid, int cpus_on, int cpus_tot) { ui_st.valid = valid; ui_st.cpus_online = cpus_on; ui_st.cpus_total = cpus_tot; }
void uih_status_text(int field, char *out) { ui_status_text(field, out, 64); }
void uih_boot_ready(void) { ui_boot_ready(); }

#ifdef UI_GOLDEN
/* ---- fallback / selftest / tick ---- */
extern bool ui_ok, ui_fallback_active;
static u8 corrupt_copy[2 * 1024 * 1024];
extern const u8 ui_a8[];
int uih_selftest_real(void) { return ui_selftest(); }
int uih_selftest_corrupt(void)
{
    u32 n = ui_assets_len;
    memcpy(corrupt_copy, ui_a8, n);
    corrupt_copy[n / 2] ^= 0x40;
    return ui_selftest_crc(corrupt_copy, n, ui_assets_crc);
}
void uih_boot_start(void) { ui_model_init(); ui_boot_start_raw(fbmem, FBW, FBH, FBW, 32); }
void uih_set_ms(u32 ms) { ui_host_ms = ms; }
void uih_tick(void) { ui_tick(); }
u32 uih_ui_state(int what)
{
    switch (what) {
        case 0: return ui_ok;
        case 1: return ui_fallback_active;
        case 2: return ui_m.page;
        case 3: return ui_m.stages[5].state;
    }
    return 0;
}
u32 uih_heartbeat(void) { return ui_heartbeat(); }
u32 uih_budget(void) { return ui_budget_us; }
u32 uih_enable(void) { return ui_enable; }
u32 uih_logs_get(int what)
{
    switch (what) {
        case 0: return (u32)ui_m.log_top;
        case 1: return ui_m.log_follow;
        case 2: return (u32)(s32)ui_m.log_sel;
        case 3: return ui_log_visible_count();
        case 4: return ui_log_level_count(UIL_ERROR);
        case 5: return ui_log_level_count(UIL_WARN);
        case 6: return ui_log_level_count(UIL_INFO);
        case 7: return ui_log_level_count(UIL_DEBUG);
        case 8: return ui_m.search_active;
    }
    return 0;
}
void uih_push_char_key(int ch) { struct ui_event e = {UIE_KEY, UIK_CHAR, (u16)ch, 0, 0, 0, 0}; ui_event_push(&e); }
void uih_sys_val(int c, int r, char *out) { memcpy(out, ui_sys.val[c][r], 40); }
void uih_sys_state(int c, char *out) { memcpy(out, ui_sys.state[c], 16); }
void uih_refresh_force(void) { ui_status_force_refresh(); }
void uih_set_cpus(int on, int total) { ui_st.valid |= 1u << UIS_CPUS; ui_st.cpus_online = (u8)on; ui_st.cpus_total = (u8)total; }
static u32 uih_kbl_last = 9999;
void ui_kbl_apply(u32 percent) { uih_kbl_last = percent; }
u32 uih_set_get(int what)
{
    switch (what) {
        case 0: return ui_m.set.focus;
        case 1: return ui_m.set.timeout_idx;
        case 2: return ui_m.set.unsaved;
        case 3: return ui_m.set.log_level;
        case 4: return ui_m.level_mask;
        case 5: return ui_m.set.usb_mode;
        case 6: return ui_m.set.remember;
        case 7: return ui_m.set.cat;
        case 8: return ui_m.set.timestamps;
        case 9: return ui_m.ptr_active;
        case 13: return ui_m.set.holdkey;
        case 14: return ui_m.search_active;
        case 19: return ui_m.set.kbl_idx;
        case 20: return uih_kbl_last;
        case 15: return ui_m.log_follow;
        case 16: return ui_m.paused;
        case 17: return (u32)(s32)ui_m.log_sel;
        case 18: return ui_m.nhidden;
    }
    return 0;
}
int uih_ctl_center(int ctl, int *xy) { s16 r[4]; if (ui_settings_ctl_rect(ctl, r) < 0) return -1; xy[0] = (r[0] + r[2]) / 2; xy[1] = (r[1] + r[3]) / 2; return 0; }
void uih_click(int x, int y)
{
    struct ui_event e = {UIE_PTR, 0, 0, 0, 0, 0, 0};
    e.dx = (s16)(x - ui_m.ptr_x);
    e.dy = (s16)(y - ui_m.ptr_y);
    ui_event_push(&e);
    e.dx = e.dy = 0;
    e.buttons = 1;
    ui_event_push(&e);
    e.buttons = 0;
    ui_event_push(&e);
    ui_step();
}
void uih_stage_name_dt(int i, char *name, char *dt) { memcpy(name, ui_m.stages[i].name, 32); memcpy(dt, ui_m.stages[i].dt, sizeof(ui_m.stages[i].dt)); }
u32 uih_fb_hash(void)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < (u32)FBW * FBH; i++)
        h = (h ^ fbmem[i]) * 16777619u;
    return h;
}
void uih_dirty_all_flush(void) { ui_dirty_all(); while (ui_flush(~0ULL)) ; }
void uih_tick_flush(void) { ui_tick(); while (ui_dirty_pending()) { if (!ui_flush(~0ULL)) break; } }
void uih_contact(void) { ui_host_contact(); }
void uih_set_ms_noop(void) {}
void uih_set_ts(int on) { ui_m.set.timestamps = (u8)on; }
void uih_set_timeout(int idx) { ui_m.set.timeout_idx = (u8)idx; ui_m.set.timeout_dirty = 1; } /* the maintainer picks a row value */
/* the autoboot launch timer of uefi_launch.c: while on, the stored default will start; the policy stops it once Space was seen */
bool ui_boot_countdown(u32 *left_ms, u32 *total_ms)
{
    if (!lt_on || ui_hold_key_seen())
        return false;
    *left_ms = lt_left_ms;
    *total_ms = lt_total_ms;
    return true;
}
void uih_launch_timer(int on, u32 left_ms, u32 total_ms) { lt_on = (u32)on; lt_left_ms = left_ms; lt_total_ms = total_ms; }
void uih_note_why(const char *line) { ui_boot_note_why(line); }
u32 uih_boot_get(int what)
{
    switch (what) {
        case 0: return ui_m.autoboot_left;
        case 1: return ui_m.autoboot_total;
        case 2: return ui_m.page;
        case 3: return ui_m.log_count;
    }
    return 0;
}
int uih_hook_ret = -1, uih_hook_last = -1;
int ui_boot_hook(int idx) { uih_hook_last = idx; return uih_hook_ret; }
void uih_entry_set(int idx, int enabled, const char *sub) { ui_entry_set(idx, enabled, sub); }
void uih_hook_cfg(int ret) { uih_hook_ret = ret; uih_hook_last = -1; }
int uih_hook_get(void) { return uih_hook_last; }
int uih_entry_enabled(int idx) { return ui_m.entries[idx].enabled; }
/* fake global-exception record (device: openboot_exception_last via ui_exc.c) */
static u64 fake_exc[5];
u64 ui_exc_get(u32 sel) { return sel < 5 ? fake_exc[sel] : 0; }
void ui_mtp_tick(u32 now_ms) { (void)now_ms; }
static u32 fake_mtp[3] = {1, 0, 0}; /* driver state (1 = HOLD), keyboard ready, trackpad reports */
u32 ui_mtp_info(u32 sel) { return sel < 3 ? fake_mtp[sel] : 0; }
void uih_mtp_set(u32 st, u32 kbd, u32 touch) { fake_mtp[0] = st; fake_mtp[1] = kbd; fake_mtp[2] = touch; }
void uih_exc_set(u64 count, u64 esr, u64 elr, u64 far, u64 spsr) { fake_exc[0] = count; fake_exc[1] = esr; fake_exc[2] = elr; fake_exc[3] = far; fake_exc[4] = spsr; }
void uih_stage_cp(int id) { ui_stage_from_checkpoint(id); }
void uih_debug_ready(const char *build, u32 online, u32 total, u32 st) { ui_debug_ready(build, online, total, (enum ui_dbg_state)st); }
int uih_stage_state(int i) { return ui_m.stages[i].state; }
#endif
