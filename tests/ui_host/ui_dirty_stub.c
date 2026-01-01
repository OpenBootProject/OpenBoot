// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Test-only dirty hooks (views define the real ones from on). Counters let tests observe them. */
#include "ui.h"
int uih_dirty_sel_calls, uih_dirty_log_calls, uih_dirty_stage_calls, uih_flush_all_calls;
void ui_flush_all(void) { uih_flush_all_calls++; }
void ui_dirty_selection(void) { uih_dirty_sel_calls++; }
void ui_dirty_log_tail(void) { uih_dirty_log_calls++; }
void ui_dirty_stage(int id) { (void)id; uih_dirty_stage_calls++; }
void ui_fallback_stage(int id, int state) { (void)id; (void)state; }
void ui_dirty_sys_card(int c) { (void)c; }
void ui_d_time(char *out, u32 ms, int decimals) { (void)ms; (void)decimals; out[0] = '0'; out[1] = 0; }
u32 ui_budget_us = 4000;
int ui_settings_hit(int x, int y) { (void)x; (void)y; return -1; }
int ui_chrome_tab_hit(int x, int y) { (void)x; (void)y; return -1; }
int ui_boot_hit(int x, int y) { (void)x; (void)y; return -1; }
int ui_logs_search_hit(int x, int y) { (void)x; (void)y; return 0; }
int ui_logs_hit(int x, int y) { (void)x; (void)y; return -1; }
int ui_settings_ctl_rect(int ctl, s16 *r) { (void)ctl; r[0] = r[1] = r[2] = r[3] = 0; return -1; }
void ui_dirty_sys_row(int c, int r) { (void)c; (void)r; }
u64 ui_exc_get(u32 sel) { (void)sel; return 0; }
u32 ui_mtp_info(u32 sel) { (void)sel; return 1; }
void ui_kbl_apply(u32 percent) { (void)percent; }
