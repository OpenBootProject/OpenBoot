/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* OpenBoot on-device UI: shared constants and types. */
#ifndef OPENBOOT_UI_H
#define OPENBOOT_UI_H

#include "ob_menu.h"

/* MAIR index used for the framebuffer PTEs. SPTM MAIR_EL1 = 0x0c0d00f001a040ff, attr bytes
 * idx0 0xff WB, idx1 0x40 Normal-NC, idx2 0xa0 WT, idx3 0x01 (Apple FEAT_XS-style Device-nGnRnE),
 * idx4 0xf0 tagged WB, idx5 0x00 Device-nGnRnE, idx6 0x0d / idx7 0x0c (Device-GRE variants; may be
 * Apple "posted" types, which changes dsb completion semantics).
 * The first experiment decides whether this stays 3; -DUI_E1_ATTRIDX=<n> overrides it for the experiment. */
#ifdef UI_E1_ATTRIDX
#define UI_FB_ATTRIDX UI_E1_ATTRIDX
#elif !defined(UI_HOST)
/* E1 result on the real M5: Normal-NC (idx1) and Device-GRE (idx6) fill the FB ~17x faster than
 * Device-nGnRnE (3 ms vs 52 ms for 31 MB), accepted by SPTM. The UI uses idx1; legacy builds keep idx3. */
#define UI_FB_ATTRIDX 1
#elif !defined(UI_FB_ATTRIDX)
#define UI_FB_ATTRIDX 3
#endif

/* Normal-memory indexes need inner-shareable (SH=3, bits 9:8); Device indexes ignore SH. */
#if UI_FB_ATTRIDX < 0 || UI_FB_ATTRIDX > 7
#error UI_FB_ATTRIDX must be a MAIR index 0..7
#endif

#define UI_ATTRIDX_IS_NORMAL(i) ((i) == 0 || (i) == 1 || (i) == 2 || (i) == 4)

/* All UI code must live in .boot_exec (only bx is executable at launch). Host harness: plain functions. */
#ifdef UI_HOST
#define UI_BX
#else
#define UI_BX __attribute__((section(".boot_exec.ui")))
#endif


/* Everything declared below is hidden: UI code reaches itself PC-relative (no GOT, no pointers in data). */
#pragma GCC visibility push(hidden)

/* ---- graphics core (ui_gfx.c) --------------------------------------------------------------- */
#include "types.h"

#define UI_W 3456
#define UI_H 2234
#define UI_TILE_W 256
#define UI_TILE_H 32

struct ui_rect { s16 x0, y0, x1, y1; };  /* half-open, screen px */

enum ui_font_id;  /* defined in ui_assets.h */

void ui_gfx_init(volatile u32 *fb, u32 w, u32 h, u32 stride_px, u32 depth);  /* depth = boot_args video.depth */
void ui_dirty(struct ui_rect r);
void ui_dirty_all(void);
u64 ui_ticks(void);                      /* CNTPCT_EL0 (host harness: one tick per FB word stored) */
u32 ui_flush(u64 budget_ticks);          /* paint + store dirty tiles until the budget; returns work left */
void ui_paint_current(void);
bool ui_clip_inside(int x0, int y0, int x1, int y1); /* is the tile entirely inside the rect? */
bool ui_clip_hits(int x0, int y0, int x1, int y1);   /* does a screen rect touch the tile being painted? (cheap reject) */             /* current page painter, defined by the views (ui_view_chrome.c) */

/* drawing: absolute screen coordinates, clipped to the tile being painted; call only from painters */
void ui_fill(struct ui_rect r, u32 rgb);
void ui_fill_a(struct ui_rect r, u32 rgb, u8 alpha);
void ui_rrect(struct ui_rect r, u8 radius, u32 rgb, u8 alpha);
void ui_rrect_ring(struct ui_rect r, u8 radius, u8 width, u32 rgb, u8 alpha);
void ui_vgrad_rrect(struct ui_rect r, u8 radius, u32 top, u32 bottom);
void ui_shadow(struct ui_rect r, u8 radius, u8 spread, u8 alpha);
void ui_sheen(struct ui_rect r, u8 radius, u8 alpha);  /* top-light fade clipped to the rounded rect */
void ui_blit_a8(int x, int y, const u8 *a8, u16 w, u16 h, u32 rgb, u8 alpha);
int ui_text(int x, int y_baseline, int font, u32 rgb, const char *s, u16 max_w);
int ui_text_width(int font, const char *s);

/* ---- model (ui_model.c) -------------------------------------------------------------------- */

enum ui_page { UIP_INIT, UIP_BOOT, UIP_LOGS, UIP_SYSTEM, UIP_SETTINGS };
enum ui_level { UIL_DEBUG, UIL_INFO, UIL_WARN, UIL_ERROR };
enum { UIE_KEY = 1, UIE_PTR, UIE_WHEEL };
enum { UIK_LEFT = 1, UIK_RIGHT, UIK_UP, UIK_DOWN, UIK_ENTER, UIK_ESC, UIK_TAB, UIK_SPACE, UIK_F1, UIK_F2, UIK_F3,
       UIK_F4, UIK_PGUP, UIK_PGDN, UIK_END, UIK_CHAR /* key field = ASCII code in .mods low byte */ };
/* the Boot page's entries: the slot of an entry is its kind (ob_menu.h) */
enum { UIB_WIN = OBE_WIN_ESP, UIB_USB = OBE_USB, UIB_MAC = OBE_MACOS, UIB_FW = OBE_FIRMWARE, UIB_OPTIONS = OBE_OPTIONS, UI_ENTRIES = OBE_KINDS };

struct ui_event { u8 type; u8 key; u16 mods; s16 dx, dy; u8 buttons; s8 wheel; };

#define UI_LOG_CAP 400
#define UI_LOG_MSG 146
struct ui_log_rec { u32 t_ms; u8 level; u8 pad; char src[8]; char msg[UI_LOG_MSG]; }; /* 160 bytes */

#define UI_STAGES 8
struct ui_stage { char name[32]; char detail[40]; char dt[12]; u8 state; }; /* 0 wait 1 run 2 ok 3 fail */

struct ui_entry {
    char name[24], sub[40];
    u8 enabled;
    char badge[12], btn[28], last[48];
    char val[4][40]; /* Loader / Handoff / Cores / Security values */
    u8 esp[16];      /* WIN and USB: the ESP's partition GUID in GPT byte order, all zero when not known */
};

struct ui_settings {
    u8 timeout_idx;    /* 0 off (default) 1 5s 2 10s 3 30s; follows the stored ob-timeout (nearest) until the maintainer picks one */
    u8 timeout_dirty;  /* the row was picked and not yet saved: only then does Save write ob-timeout */
    u8 remember;
    u8 holdkey;        /* disabled: needs a keyboard driver */
    u8 usb_mode;       /* 0 debug 1 host 2 os (stored only) */
    u8 log_level;      /* minimum level shown, live */
    u8 timestamps;
    u8 unsaved;        /* number of fields that differ from their value at the last save/reset (not number of actions) */
    u8 chg_mask;       /* bit per row changed since then */
    u8 orig[8];        /* value of each changed row before its first change */
    u8 kbl_idx;        /* keyboard backlight: 0 off, 1 30 %, 2 60 %, 3 100 % (live) */
    u8 cat, focus;     /* Settings category, focused row */
    char win_opts[48];
};

struct ui_model {
    u8 page, prev_page, sel;
    u8 level_mask;     /* bit per enum ui_level: shown */
    u8 log_follow;
    u8 autoboot_left, autoboot_total; /* seconds; total 0 = auto-boot off */
    s8 default_idx;                   /* the entry the stored default names (marked "default"), -1 none */
    u8 autoboot_set;                  /* ob-autoboot as stored: the page says "Autoboot on" / "off" */
    char banner[80];                  /* under the entry row: why the stored default starts nothing (ob_menu_banner) */
    char note[72];                    /* subtitle under "Choose an operating system" */
    s32 log_top;       /* first visible filtered record of the window */
    s16 log_sel;       /* highlighted filtered row, -1 none */
    u8 search_active, paused;
    u8 nhidden;                 /* log sources switched off in the Logs sidebar */
    char src_hidden[8][8];
    char search[32];
    s16 ptr_x, ptr_y;
    u8 ptr_buttons, ptr_active;
    u32 log_head, log_count, log_dropped;
    struct ui_settings set;
    struct ui_entry entries[UI_ENTRIES];
    struct ui_stage stages[UI_STAGES];
};
extern struct ui_model ui_m;

enum { UIS_SPTM, UIS_CPUS, UIS_USB, UIS_INPUT, UIS_DISPLAY, UIS_FIELDS };
struct ui_status {
    u32 valid;                  /* bit per UIS_* */
    u8 sptm_online, el2, cpus_online, cpus_total, usb_state, input_mask;
    u16 fb_w, fb_h;
    u8 fb_bpp;
    char tile_sub[UIS_FIELDS][28];  /* second line of the status tiles (empty = none) */
    char build[56];                 /* bottom-right build string */
    u32 exc_count, exc_esr;         /* last record of the global exception handler (0 = none) */
    u64 exc_elr, exc_far;
};
extern struct ui_status ui_st;

/* System page content: values only (labels are static in the view). "n/a" unless a real source filled them. */
#define UI_SYS_CARDS 9
#define UI_SYS_ROWS 6
enum { SYSC_MACHINE, SYSC_CPU, SYSC_SECURE, SYSC_MEMORY, SYSC_DISPLAY, SYSC_USB, SYSC_INPUT, SYSC_STORAGE, SYSC_BUILD };
enum { SC_FG, SC_GREEN, SC_AMBER, SC_MUTED, SC_DIM };          /* value / dot colours */
enum { SP_GREEN, SP_AMBER, SP_DIM };                           /* state pill colours */
struct ui_sys {
    char val[UI_SYS_CARDS][UI_SYS_ROWS][40];
    u8 rowcol[UI_SYS_CARDS][UI_SYS_ROWS];
    char state[UI_SYS_CARDS][16];                              /* pill text, empty = no pill */
    u8 state_col[UI_SYS_CARDS];
    u8 cpu_state[18];                                          /* 0 unknown, 1 online */
    u8 mem_frac[4];                                            /* percent, 0xff = unknown */
};
extern struct ui_sys ui_sys;
void ui_sys_defaults(void);
void ui_status_force_refresh(void);
void ui_dirty_sys_card(int card);
void ui_dirty_sys_row(int card, int row);                                    /* everything "n/a" */

void ui_model_init(void);
void ui_log(enum ui_level lv, const char *src, const char *msg);
u32 ui_log_visible_count(void);
u32 ui_log_visible(u16 *idx, u32 cap);              /* filtered ring indexes (oldest first), returns the count */
u32 ui_log_level_count(int level);                  /* records of one level in the ring, ignoring filters */
void ui_logs_tick(u32 now_ms);                      /* 1 Hz repaint of a list that shifted under a full ring */
/* The diagnostics band: UI_DIAG_LINES lines of UI_DIAG_LEN-1 characters, pinned over the bottom of every page (above the key hints) while any is set, for the failures a
 * screen without a host must explain by itself (debug core, MTP coprocessor). ui_diag_set(slot, "") clears a line. Each text is also logged once as an ERROR (the Logs page keeps
 * it) and logged again every 5 s, 12 times, so it stays among the newest records while other output goes on. */
#define UI_DIAG_LINES 4
#define UI_DIAG_LEN 200
void ui_diag_set(u32 slot, const char *text);
const char *ui_diag_line(u32 slot);                  /* "" when not set */
void ui_diag_tick(u32 now_ms);
void ui_paint_diag(void);
void ui_logs_on_append(void);                       /* follow/paging + dirty rects after a new record */
#define UI_LOG_ROWS 39
#define UI_LIST_X0 56
#define UI_LIST_X1 2736
#define UI_LIST_Y0 280
#define UI_LIST_Y1 2080
const struct ui_log_rec *ui_log_get(u32 i);          /* i = 0 oldest .. log_count-1 */
int ui_event_push(const struct ui_event *e);         /* returns 1 if the oldest event was dropped */
u32 ui_event_pending(void);
void ui_step(void);
void ui_stage(int id, int state);
void ui_countdown_tick(u32 now_ms);                  /* copies the autoboot launch timer (ui_boot_countdown) into autoboot_left/total */
bool ui_boot_countdown(u32 *left_ms, u32 *total_ms);  /* weak default false; uefi_launch.c: true while the stored default will start, with ms left and ms in all */
void ui_boot_note_why(const char *line);              /* why the boot policy stopped in the menu (BOOT_WHY_*): the banner when the settings are fine */
/* Integration for the EFI / Windows side: enable an entry once a loader exists and take over its launch. */
void ui_usb_media_detached(void);                            /* no boot medium any more: the USB entry goes dark */
bool ui_hold_key_seen(void);                                 /* Space was pressed on any page: the boot policy then shows the menu */
void ui_entry_set(int idx, int enabled, const char *sub);   /* sub = new subtitle or NULL to keep it */
void ui_entry_name(int idx, const char *name);
void ui_entry_esp(int idx, const u8 esp[16]);                /* the entry's ESP partition GUID (GPT order, all zero = not known); decides whether D can name it */
int ui_boot_hook(int idx);                                   /* weak default returns -1 (not handled); return 0 = handled */
/* The menu's links to the device (weak here, strong in uefi_launch.c; the host tests define their own): */
const struct ob_settings *ui_boot_settings(void);            /* OpenBoot's NVRAM settings as of now; NULL = none */
const struct ob_accept *ui_boot_accept(void);                /* the Apple-entry accept state of the last window decision (ob_menu.h); NULL = none */
void ui_boot_show_accept(void);                              /* the launch of the internal system was refused: put the Apple-entries page into the log when an accept is on offer */
bool ui_boot_win_esp(u8 esp[16]);                            /* true: the build serves a window (esp is all zero: the ESP is found in the slot-derived window at the start); false = no internal entry */
enum { UIW_OK, UIW_NOOP, UIW_REFUSED, UIW_FAILED };          /* written / already so / refused, nothing written / failed, NVRAM latched until reset */
int ui_settings_write(const struct nvb_var *vars, u32 n, char *why, u32 cap); /* why: one line when the result is not OK / NOOP */
void ui_boot_ready(void);                            /* Init finished -> Boot page */
char *ui_status_text(int field, char *out, int cap); /* "n/a" unless the field is valid */
u32 ui_clock_ms(void);
u32 ui_last_progress_ms(void);

/* views (ui_view_*.c) */
void ui_paint_chrome(void);
void ui_paint_init(void);
void ui_paint_boot(void);
void ui_paint_logs(void);
void ui_paint_system(void);
void ui_paint_settings(void);
int ui_settings_ctl_rect(int ctl, s16 *rect);           /* Settings control geometry (paint + hit-test share it) */
int ui_chrome_tab_hit(int x, int y);                    /* tab index 0..3 under a point, -1 none */
int ui_boot_hit(int x, int y);                          /* tile 0..4, 10+i = arrow of the selected tile i, 20 = detail button, -1 none */
int ui_logs_search_hit(int x, int y);
int ui_logs_hit(int x, int y);                          /* Logs controls: 1 follow, 10+i level, 20+i source, 40 clear, 41 pause, 100+row list row, -1 none */
int ui_log_sources(char names[][8], u32 *counts, int max); /* distinct sources in first-seen order */
bool ui_src_hidden(const char *src);
int ui_settings_hit(int x, int y);                      /* control id under a point, -1 none */
enum { UICTL_CAT0 = 0, UICTL_TIMEOUT0 = 10, UICTL_USB0 = 20, UICTL_LOG0 = 30, UICTL_REMEMBER = 40, UICTL_HOLD = 41,
       UICTL_TS = 42, UICTL_DROPDOWN = 43, UICTL_TEXT = 44, UICTL_SAVE = 50, UICTL_RESET = 51, UICTL_KBL0 = 70, UICTL_ROW0 = 100 };
#define UI_SET_ROW_Y {540, 676, 812, 948, 1180, 1316, 1452, 1588}
#define UI_SET_ROW_H 136
#define UI_SET_ROWS 8
char *ui_d_u32(char *o, u32 v);  /* append decimal, returns end (no NUL) */
void ui_paint_cursor(void);
void ui_d_time(char *out, u32 ms, int decimals);  /* "MM:SS.t" (1) or "MM:SS.mmm" (3) */

/* ---- boot integration (ui_fallback.c, ui_boot.c) ----------------------------------------------- */
extern u32 ui_budget_us, ui_enable;   /* per-loop FB write budget (default 4000 us), master enable */
extern bool ui_ok, ui_fallback_active;
/* The M5 Max board (K116c): the machine name on the screen; set once in main.c before ui_boot_start. */
extern bool ui_board_max;
int ui_selftest(void);                                          /* 0 = atlas CRC ok and a test glyph renders */
int ui_selftest_crc(const u8 *data, u32 len, u32 expect);       /* CRC32 check only (tests corrupt a copy) */
struct boot_args;
void ui_boot_start(struct boot_args *ba, u64 fb_va);             /* device entry: geometry check + start */
enum ui_dbg_state { UI_DBG_OFF = 0, UI_DBG_STARTING, UI_DBG_STARTED, UI_DBG_FAILED, UI_DBG_INLINE };
void ui_debug_ready(const char *build, u32 cpus_online, u32 cpus_total, enum ui_dbg_state st); /* ends in ui_boot_ready() */
void ui_el2_smp_update(u32 cpus_online, u32 cpus_total);
void ui_boot_start_raw(volatile u32 *fb, u32 w, u32 h, u32 stride_px, u32 depth);
u64 ui_bench(int kind);                                          /* µs for a full repaint (0), one tile (1) or a selection change (2) */
void ui_tick(void);                                             /* proxy-loop hook: input, clock, budgeted flush */
u32 ui_heartbeat(void);                                        /* completed UI loop ticks, independent of the hardware timer */
void ui_fallback_stage(int id, int state);                      /* plain-rect stage cells, no atlas/views */
void ui_stage_detail(int id, const char *detail);
void ui_stage_from_checkpoint(int old_id);
void ui_checkpoint(int old_id);                                 /* mapping + flush (unbounded before the proxy loop) */                      /* legacy checkpoint ids -> stages + log lines */
void ui_status_refresh(void);
u64 ui_exc_get(u32 sel);                                         /* global exception record: 0 count 1 ESR 2 ELR 3 FAR 4 SPSR */
void ui_exc_poll(void);                                          /* log + status when the handler caught something new */
void ui_host_contact(void);                                      /* any valid host request: the host is attached */
void ui_flush_all(void);                                         /* unbounded flush: before spinning on a failure */
u32 ui_dirty_pending(void);
u64 ui_mtp_step(u32 step, u64 a1, u64 a2, u64 a3);                /* steps 1-10 probes, 11-15 DART via SPTM */
u64 ui_mtp_rd(u32 slot, u32 off, u32 size);
u64 ui_mtp_wr(u32 slot, u32 off, u32 size, u64 val);
u64 ui_mtp_probe(u32 step);
void ui_kbl_apply(u32 percent);                                  /* keyboard backlight brightness 0..100 (driver: PMGR + PWM; host tests: stub) */
u32 ui_mtp_handover(void);                                       /* before `sideload image` hands the machine over: the MTP RTKit coprocessor's shutdown handshake and its DART stream off; SL_MTP_* (sideload_rec.h) */
void ui_mtp_inherit(u32 sl_mtp, bool pool_kept, u32 st_abi, u32 st_off, u32 st_size); /* this image was sideloaded: the previous image left the MTP coprocessor in this SL_MTP_* state, its DART pool kept in the DBG region or not; for SL_MTP_LIVE the state block's ABI, offset and size from the record */
u32 ui_mtp_state_len(void);                                      /* SL_MTP_LIVE: the bytes of the state block ui_mtp_handover saved */
bool ui_mtp_pool_kept(void);                                     /* the MTP coprocessor was started and its DART pool lies in the DBG region (DBG_MTP_OFF): the next image can map it again (sideload_rec.h pool_off) */
u32 ui_mtp_info(u32 sel);                                        /* 0 driver state (1 = off/hold, 6 = running, 7 = failed), 1 keyboard ready, 2 trackpad report count */
bool ui_mtp_settled(const char **what);                                 /* the MTP driver, the trackpad firmware load, the AFE pulse and the keyboard backlight reached an end state (sideload_gate.h); *what names it */
void ui_mtp_set_touch_5a(void);                                  /* M5 Max (K116c): the trackpad sends report 0x5a, not 0x75 (obhid_touch5a.h); called before ui_boot_start */
void ui_mtp_tick(u32 now_ms);                                    /* built-in keyboard driver state machine, called from ui_tick */
u64 ui_mtp_pool(u32 op, u64 off, u64 val);                          /* proxy 0x2025: pool write/read/clean for the host */
u64 ui_mtp_tx(u32 iface, u64 flags_len, u64 b0, u64 b1);        /* proxy 0x2024: send one DockChannel message */
u64 ui_mtp_ctl(u32 cmd);                                         /* proxy 0x2023: 0 state, 1 start, 2 hold */                                     /* P5 S1-S3 read-only MTP probes */
void ui_gfx_raw_fill(struct ui_rect r, u32 rgb);                /* direct FB store, no tile */
int ui_gfx_selftest(void);                                      /* renders 'M' into the RAM tile */

/* dirty hooks defined by the views (stubbed in tests/ui_host/ui_dirty_stub.c until then) */
void ui_dirty_selection(void);
void ui_dirty_log_tail(void);
void ui_dirty_stage(int id);  /* one Init stage row + progress line */

#pragma GCC visibility pop

#endif
