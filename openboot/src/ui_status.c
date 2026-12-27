/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* System page data: fills ui_sys from sources that really exist at runtime; everything else stays "n/a".
 * Never reads MMIO. Refreshes at 1 Hz and dirties only cards whose text changed. */

#include "ui.h"

#define UI_STATIC static UI_BX

struct ui_sys ui_sys;
static u32 g_hash[UI_SYS_CARDS];
static u32 g_slot = 0xffffffffu;
static u32 g_uptime_hash;

UI_STATIC void cpy(char *d, const char *s, int cap)
{
    int i = 0;
    for (; i < cap - 1 && s[i]; i++)
        d[i] = s[i];
    for (; i < cap; i++)
        d[i] = 0;
}

UI_STATIC void set(int card, int row, const char *text, int col)
{
    cpy(ui_sys.val[card][row], text, 40);
    ui_sys.rowcol[card][row] = (u8)col;
}

UI_STATIC char *u32s(char *o, u32 v)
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

UI_STATIC char *cat(char *o, const char *s)
{
    while (*s)
        *o++ = *s++;
    return o;
}

UI_STATIC char *hex64(char *o, u64 v)
{
    *o++ = '0';
    *o++ = 'x';
    for (int sft = 60; sft >= 0; sft -= 4)
        *o++ = "0123456789abcdef"[(v >> sft) & 15];
    return o;
}

UI_STATIC char *hex32s(char *o, u32 v)
{
    *o++ = '0';
    *o++ = 'x';
    for (int sft = 28; sft >= 0; sft -= 4)
        *o++ = "0123456789abcdef"[(v >> sft) & 15];
    return o;
}

/* ESR_EL1.EC names (ARM ARM D17): only the classes we can plausibly see at EL1 under SPTM. */
UI_STATIC const char *ec_name(u32 ec)
{
    switch (ec) {
        case 0x00: return "unknown reason";
        case 0x15: return "SVC (aarch64)";
        case 0x20: return "instruction abort (lower EL)";
        case 0x21: return "instruction abort (same EL)";
        case 0x22: return "PC alignment fault";
        case 0x24: return "data abort (lower EL)";
        case 0x25: return "data abort (same EL)";
        case 0x26: return "SP alignment fault";
        case 0x2f: return "SError";
        case 0x3c: return "BRK";
    }
    return 0;
}

static u32 g_exc_seen;

UI_BX void ui_exc_poll(void)
{
    u32 n = (u32)ui_exc_get(0);
    if (n == g_exc_seen)
        return;
    g_exc_seen = n;
    if (!n)
        return;
    u32 esr = (u32)ui_exc_get(1), ec = esr >> 26;
    u64 elr = ui_exc_get(2), far = ui_exc_get(3);
    ui_st.exc_count = n;
    ui_st.exc_esr = esr;
    ui_st.exc_elr = elr;
    ui_st.exc_far = far;
    char m[150], *o = m;
    const char *name = ec_name(ec);
    *o++ = '#';
    o = u32s(o, n);
    *o++ = ' ';
    if (name) {
        o = cat(o, name);
    } else {
        o = cat(o, "EC 0x");
        *o++ = "0123456789abcdef"[(ec >> 4) & 15];
        *o++ = "0123456789abcdef"[ec & 15];
    }
    o = cat(o, " ESR=");
    o = hex32s(o, esr);
    o = cat(o, " ELR=");
    o = hex64(o, elr);
    o = cat(o, " FAR=");
    o = hex64(o, far);
    *o = 0;
    ui_log(UIL_ERROR, "fault", m);
    ui_dirty((struct ui_rect){2300, 30, 3420, 92}); /* the Fault dot in the top bar */
    if (ui_m.page == UIP_SYSTEM)
        ui_dirty_sys_card(SYSC_SECURE);
}

UI_BX void ui_sys_defaults(void)
{
    u8 *p = (u8 *)&ui_sys;
    for (u32 i = 0; i < sizeof(ui_sys); i++)
        p[i] = 0;
    for (int c = 0; c < UI_SYS_CARDS; c++)
        for (int r = 0; r < UI_SYS_ROWS; r++)
            set(c, r, "n/a", SC_MUTED);
    for (int i = 0; i < 4; i++)
        ui_sys.mem_frac[i] = 0xff;
    for (int c = 0; c < UI_SYS_CARDS; c++)
        g_hash[c] = 0;
    g_slot = 0xffffffffu;
    g_uptime_hash = 0;
    g_exc_seen = 0;
}

UI_STATIC const char *attr_name(void)
{
    switch (UI_FB_ATTRIDX) {
        case 0: return "Normal WB (idx 0)";
        case 1: return "Normal-NC (idx 1)";
        case 2: return "Normal WT (idx 2)";
        case 3: return "Device-nGnRnE (idx 3)";
        case 4: return "Normal tagged WB (idx 4)";
        case 5: return "Device-nGnRnE (idx 5)";
        case 6: return "Device-GRE (idx 6)";
        default: return "Device-GRE (idx 7)";
    }
}

UI_STATIC u32 card_hash(int c)
{
    u32 h = 5381;
    for (int r = 0; r < UI_SYS_ROWS; r++) {
        if (c == SYSC_BUILD && r == 5)
            continue; /* uptime changes every second: tracked separately, row-only repaint */
        for (int i = 0; i < 40 && ui_sys.val[c][r][i]; i++)
            h = h * 33 + (u8)ui_sys.val[c][r][i];
        h = h * 33 + ui_sys.rowcol[c][r];
    }
    for (int i = 0; i < 16 && ui_sys.state[c][i]; i++)
        h = h * 33 + (u8)ui_sys.state[c][i];
    h = h * 33 + ui_sys.state_col[c];
    if (c == SYSC_CPU)
        for (int i = 0; i < 18; i++)
            h = h * 33 + ui_sys.cpu_state[i];
    return h;
}

UI_BX void ui_status_force_refresh(void) { g_slot = 0xffffffffu; ui_status_refresh(); }

UI_BX void ui_status_refresh(void)
{
    u32 now = ui_clock_ms();
    if (now / 1000 == g_slot)
        return;
    g_slot = now / 1000;
    char t[40], *o;

    /* Machine: this image is built for one board, so these are build-time facts, not probes. */
    set(SYSC_MACHINE, 0, "MacBook Pro 16\xe2\x80\xb3 (Mac17,8)", SC_FG);
    set(SYSC_MACHINE, 1, "J716s", SC_FG);
    set(SYSC_MACHINE, 2, ui_board_max ? "Apple M5 Max \xc2\xb7 T6050" : "Apple M5 Pro \xc2\xb7 T6050", SC_FG);
    set(SYSC_MACHINE, 3, "m1n1boot (APFS)", SC_FG);
    set(SYSC_MACHINE, 4, "Permissive", SC_FG);
    set(SYSC_MACHINE, 5, "n/a", SC_MUTED);

    /* CPU: CPU0 is the one running this code; the rest only when something reported them. */
    ui_sys.cpu_state[0] = 1;
    bool cv = (ui_st.valid >> UIS_CPUS) & 1;
    for (int i = 1; i < 18; i++)
        ui_sys.cpu_state[i] = cv && i < ui_st.cpus_online;
    if (cv) {
        o = u32s(t, ui_st.cpus_online);
        o = cat(o, " / ");
        o = u32s(o, ui_st.cpus_total);
        o = cat(o, " online");
        *o = 0;
        cpy(ui_sys.state[SYSC_CPU], t, 16);
        ui_sys.state_col[SYSC_CPU] = SP_GREEN;
    } else {
        cpy(ui_sys.state[SYSC_CPU], "CPU0 only", 16);
        ui_sys.state_col[SYSC_CPU] = SP_AMBER;
    }

    /* Secure monitor / native exception level */
    bool sv = (ui_st.valid >> UIS_SPTM) & 1 && ui_st.sptm_online;
    bool rv = (ui_st.valid >> UIS_SPTM) & 1 && ui_st.el2;
    set(SYSC_SECURE, 0,
        sv ? "resident \xc2\xb7 owns EL2" : rv ? "OpenBoot \xc2\xb7 EL2" : "n/a",
        sv || rv ? SC_FG : SC_MUTED);
    set(SYSC_SECURE, 1, "n/a", SC_MUTED);
    set(SYSC_SECURE, 2, "n/a", SC_MUTED);
    if (ui_st.exc_count) {
        char e[40], *q = e;
        *q++ = '#';
        q = u32s(q, ui_st.exc_count);
        q = cat(q, " EC 0x");
        u32 ec = ui_st.exc_esr >> 26;
        *q++ = "0123456789abcdef"[(ec >> 4) & 15];
        *q++ = "0123456789abcdef"[ec & 15];
        q = cat(q, " ELR ");
        q = hex64(q, ui_st.exc_elr);
        *q = 0;
        set(SYSC_SECURE, 3, e, SC_AMBER);
    } else {
        set(SYSC_SECURE, 3, "none", SC_GREEN);
    }
    set(SYSC_SECURE, 4, "none", SC_GREEN); /* a panic would have rebooted us */
    set(SYSC_SECURE, 5, "n/a", SC_MUTED);
    cpy(ui_sys.state[SYSC_SECURE], sv ? "Resident" : rv ? "OpenBoot" : "n/a", 16);
    ui_sys.state_col[SYSC_SECURE] = sv || rv ? SP_GREEN : SP_DIM;

    /* Memory map: no source yet */
    for (int r = 0; r < 5; r++)
        set(SYSC_MEMORY, r, "n/a", SC_MUTED);

    /* Display */
    bool dv = (ui_st.valid >> UIS_DISPLAY) & 1;
    if (dv) {
        o = u32s(t, ui_st.fb_w);
        o = cat(o, " \xc3\x97 ");
        o = u32s(o, ui_st.fb_h);
        o = cat(o, " \xc2\xb7 ");
        o = u32s(o, ui_st.fb_bpp);
        o = cat(o, " bpp");
        *o = 0;
        set(SYSC_DISPLAY, 0, t, SC_FG);
        o = u32s(t, ui_st.fb_w * 4u);
        o = cat(o, " B");
        *o = 0;
        set(SYSC_DISPLAY, 1, t, SC_FG);
        u32 pages = (ui_st.fb_w * 4u * ui_st.fb_h + 0x3fff) >> 14;
        o = u32s(t, pages > 2000 ? 2000 : pages);
        o = cat(o, " / 2000");
        *o = 0;
        set(SYSC_DISPLAY, 2, t, SC_FG);
        set(SYSC_DISPLAY, 3, attr_name(), SC_FG);
        cpy(ui_sys.state[SYSC_DISPLAY], "FB mapped", 16);
        ui_sys.state_col[SYSC_DISPLAY] = SP_GREEN;
    } else {
        for (int r = 0; r < 4; r++)
            set(SYSC_DISPLAY, r, "n/a", SC_MUTED);
        cpy(ui_sys.state[SYSC_DISPLAY], "n/a", 16);
        ui_sys.state_col[SYSC_DISPLAY] = SP_DIM;
    }
    set(SYSC_DISPLAY, 4, "n/a", SC_MUTED);
    o = u32s(t, ui_budget_us / 1000);
    if (ui_budget_us % 1000) {
        *o++ = '.';
        *o++ = (char)('0' + (ui_budget_us % 1000) / 100);
    }
    o = cat(o, " ms / loop");
    *o = 0;
    char b[40];
    cpy(b, "\xe2\x89\xa4 ", 40);
    cpy(b + 4, t, 36);
    set(SYSC_DISPLAY, 5, b, SC_FG);

    /* USB */
    bool uv = (ui_st.valid >> UIS_USB) & 1 && ui_st.usb_state;
    set(SYSC_USB, 0, "DWC3", SC_FG);
    set(SYSC_USB, 1, ui_st.el2 ? "KIS 05ac:1881 \xc2\xb7 lldb" : "Device (vendor-class EP0)", SC_FG);
    set(SYSC_USB, 2, "ATC0 \xc2\xb7 usb-drd0", SC_FG);
    set(SYSC_USB, 3, "n/a", SC_MUTED);
    set(SYSC_USB, 4, "n/a", SC_MUTED);
    set(SYSC_USB, 5, uv ? "host attached" : "waiting for host", uv ? SC_FG : SC_AMBER);
    cpy(ui_sys.state[SYSC_USB], uv ? "Connected" : "Waiting", 16);
    ui_sys.state_col[SYSC_USB] = uv ? SP_GREEN : SP_AMBER;

    /* Input */
    bool host = (ui_st.valid >> UIS_INPUT) & 1 && (ui_st.input_mask & 1);
    set(SYSC_INPUT, 0, host ? "active" : "waiting", host ? SC_GREEN : SC_AMBER);
    {
        u32 ms = ui_mtp_info(0), kbd = ui_mtp_info(1), touch = ui_mtp_info(2);
        const char *k = "no driver", *tp = "no driver";
        int kc = SC_AMBER, tc = SC_AMBER;
        if (ms >= 2 && ms <= 5) {
            k = tp = "starting";
        } else if (ms == 6) {
            k = kbd ? "ready" : "starting";
            kc = kbd ? SC_GREEN : SC_AMBER;
            tp = touch ? "active" : "no reports (needs firmware)";
            tc = touch ? SC_GREEN : SC_AMBER;
        } else if (ms == 7) {
            k = tp = "driver failed";
        }
        set(SYSC_INPUT, 1, k, kc);
        set(SYSC_INPUT, 2, tp, tc);
        set(SYSC_INPUT, 3, "no driver", SC_AMBER);
        if (kbd)
            ui_st.input_mask |= 2; /* local keyboard: the top bar and Boot page show "Host + local" */
        if (touch)
            ui_st.input_mask |= 4;
    }
    set(SYSC_INPUT, 4, "needs keyboard", SC_DIM);
    cpy(ui_sys.state[SYSC_INPUT], ui_st.input_mask > 1 ? "OK" : "Limited", 16);
    ui_sys.state_col[SYSC_INPUT] = ui_st.input_mask > 1 ? SP_GREEN : SP_AMBER;

    /* Storage */
    set(SYSC_STORAGE, 0, "not initialised", SC_MUTED);
    set(SYSC_STORAGE, 1, "n/a", SC_MUTED);
    set(SYSC_STORAGE, 2, "n/a", SC_MUTED);
    set(SYSC_STORAGE, 3, "n/a", SC_MUTED);
    u32 n = 0;
    for (int i = 0; i < UI_ENTRIES; i++)
        n += ui_m.entries[i].enabled && i != UIB_OPTIONS && i != UIB_FW; /* operating systems and media */
    o = u32s(t, n);
    *o = 0;
    set(SYSC_STORAGE, 4, t, SC_FG);

    /* Build */
    int i = 0;
    while (ui_st.build[i] && ui_st.build[i] != ' ' && i < 39) {
        t[i] = ui_st.build[i];
        i++;
    }
    t[i] = 0;
    set(SYSC_BUILD, 0, i ? t : "n/a", i ? SC_FG : SC_MUTED);
    set(SYSC_BUILD, 1, "n/a", SC_MUTED);
    set(SYSC_BUILD, 2, "n/a", SC_MUTED);
    set(SYSC_BUILD, 3, "n/a", SC_MUTED);
    set(SYSC_BUILD, 4, ui_st.el2 ? "OpenBoot image \xc2\xb7 EL2" : "BootKC \xc2\xb7 EL1", SC_FG);
    ui_d_time(t, now, 1);
    set(SYSC_BUILD, 5, t, SC_FG);

    u32 uh = 5381;
    for (int i = 0; i < 40 && ui_sys.val[SYSC_BUILD][5][i]; i++)
        uh = uh * 33 + (u8)ui_sys.val[SYSC_BUILD][5][i];
    if (uh != g_uptime_hash) {
        g_uptime_hash = uh;
        if (ui_m.page == UIP_SYSTEM)
            ui_dirty_sys_row(SYSC_BUILD, 5);
    }
    for (int c = 0; c < UI_SYS_CARDS; c++) {
        u32 h = card_hash(c);
        if (h != g_hash[c]) {
            g_hash[c] = h;
            if (ui_m.page == UIP_SYSTEM)
                ui_dirty_sys_card(c);
        }
    }
}
